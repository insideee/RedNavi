// SPDX-License-Identifier: BSD-3-Clause
// Direct RX 7600 RADV selftest for Path 2 (in-process metal2vulkan-runtime).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#include "rn_m2v_rt_loader.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static NSData *extract_air(id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "missing fn %s\n", name.UTF8String); return nil; }
    id bd = ((id (*)(id, SEL))objc_msgSend)(fn, @selector(bitcodeData));
    if (!bd) { fprintf(stderr, "missing bitcodeData for %s\n", name.UTF8String); return nil; }
    if ([bd isKindOfClass:[NSData class]]) return (NSData *)bd;
    const void *p0 = NULL; size_t len = 0;
    dispatch_data_t m = dispatch_data_create_map((dispatch_data_t)bd, &p0, &len);
    NSData *d = [NSData dataWithBytes:p0 length:len];
    (void)m;
    return d;
}

int main(void) {
    @autoreleasepool {
        char err[512] = {0};
        const rn_m2v_rt_api *api = NULL;
        rn_m2v_rt_device *dev = NULL;
        double t0 = now_ms();
        if (rn_m2v_rt_init(&api, &dev, err, sizeof(err)) != 0) {
            fprintf(stderr, "FAIL rn_m2v_rt_init: %s\n", err);
            return 1;
        }
        printf("[init] device='%s' opened in %.2f ms\n", api->device_name(dev), now_ms() - t0);

        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void k_add(device const uint *a [[buffer(0)]],\n"
             "                  device uint *b [[buffer(1)]],\n"
             "                  constant uint &k [[buffer(2)]],\n"
             "                  uint id [[thread_position_in_grid]]) {\n"
             "    b[id] = a[id] * 3u + k;\n"
             "}\n"
             "kernel void k_tex(texture2d<float, access::sample> src [[texture(0)]],\n"
             "                  texture2d<float, access::write> dst [[texture(1)]],\n"
             "                  uint2 gid [[thread_position_in_grid]]) {\n"
             "    constexpr sampler s(coord::normalized, filter::nearest, address::clamp_to_edge);\n"
             "    float2 uv = (float2(gid) + 0.5f) / float2(dst.get_width(), dst.get_height());\n"
             "    float4 c = src.sample(s, uv);\n"
             "    dst.write(float4(c.b, c.g, c.r, 1.0f), gid);\n"
             "}\n"
             "kernel void k_srgb_write(texture2d<float, access::write> dst [[texture(0)]],\n"
             "                         uint2 gid [[thread_position_in_grid]]) {\n"
             "    dst.write(float4(0.2f, 0.2f, 0.2f, 1.0f), gid);\n"
             "}\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs_quad(uint vid [[vertex_id]]) {\n"
             "    float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "    VOut o;\n"
             "    o.pos = float4(p[vid], 0.0f, 1.0f);\n"
             "    o.uv = p[vid] * 0.5f + 0.5f;\n"
             "    return o;\n"
             "}\n"
             "fragment float4 fs_quad(VOut in [[stage_in]],\n"
             "                        texture2d<float> t [[texture(0)]],\n"
             "                        sampler s [[sampler(0)]]) {\n"
             "    float4 c = t.sample(s, in.uv);\n"
             "    return float4(c.r * 0.5f, c.g, c.b, 1.0f);\n"
             "}\n";

        id<MTLDevice> mdev = MTLCreateSystemDefaultDevice();
        NSError *merr = nil;
        id<MTLLibrary> mlib = [mdev newLibraryWithSource:msl options:nil error:&merr];
        if (!mlib) {
            fprintf(stderr, "FAIL newLibraryWithSource: %s\n", merr.localizedDescription.UTF8String);
            return 1;
        }
        NSData *bc_add = extract_air(mlib, @"k_add");
        NSData *bc_tex = extract_air(mlib, @"k_tex");
        NSData *bc_srgb = extract_air(mlib, @"k_srgb_write");
        NSData *bc_vs = extract_air(mlib, @"vs_quad");
        NSData *bc_fs = extract_air(mlib, @"fs_quad");
        if (!bc_add || !bc_tex || !bc_srgb || !bc_vs || !bc_fs) return 1;

        int pass = 0, total = 5;

        // 1. Compute Buffer BDA + non-uniform 1000 threads
        {
            uint64_t comp_us = 0;
            rn_m2v_rt_compute_pso *pso = api->compute_pso_create(
                dev, bc_add.bytes, bc_add.length, "k_add", NULL, 0, NULL, 0, &comp_us, err, sizeof(err));
            if (!pso) { fprintf(stderr, "FAIL[1] pso: %s\n", err); return 1; }
            const uint32_t N = 1000;
            uint32_t initA[1000];
            for (uint32_t i = 0; i < N; i++) initA[i] = i + 7;
            rn_m2v_rt_buffer *ba = api->buffer_create(dev, sizeof(initA), 0, initA, sizeof(initA), err, sizeof(err));
            rn_m2v_rt_buffer *bb = api->buffer_create(dev, sizeof(initA), 0, NULL, 0, err, sizeof(err));
            rn_m2v_rt_cb *cb = api->cb_create(dev, err, sizeof(err));
            rn_m2v_rt_comp_enc *enc = api->comp_begin(cb, err, sizeof(err));
            uint32_t k = 11;
            api->comp_set_pso(enc, pso, err, sizeof(err));
            api->comp_set_buffer(enc, ba, 0, 0, err, sizeof(err));
            api->comp_set_buffer(enc, bb, 0, 1, err, sizeof(err));
            api->comp_set_bytes(enc, &k, sizeof(k), 2, err, sizeof(err));
            uint32_t th[3] = {N, 1, 1}, tg[3] = {64, 1, 1};
            api->comp_dispatch_threads(enc, th, tg, err, sizeof(err));
            api->comp_end(enc);
            if (api->cb_commit_and_wait(cb, err, sizeof(err)) != 0) {
                fprintf(stderr, "FAIL[1] submit: %s\n", err);
                return 1;
            }
            const uint32_t *out = (const uint32_t *)api->buffer_contents(bb);
            int bad = 0;
            for (uint32_t i = 0; i < N; i++) {
                uint32_t want = (i + 7) * 3 + 11;
                if (out[i] != want) { bad++; if (bad <= 3) fprintf(stderr, "  [1] i=%u got=%u want=%u\n", i, out[i], want); }
            }
            printf("[%s] 1. Compute BDA non-uniform 1000 (compile %.2f ms, bad=%d)\n", bad ? "FAIL" : "PASS", comp_us / 1000.0, bad);
            if (!bad) pass++;
            api->cb_destroy(cb); api->buffer_destroy(ba); api->buffer_destroy(bb); api->compute_pso_destroy(pso);
        }

        // 2. Set 1 Sampled + Constexpr Sampler -> Storage Image 64x64
        {
            uint64_t comp_us = 0;
            rn_m2v_rt_compute_pso *pso = api->compute_pso_create(
                dev, bc_tex.bytes, bc_tex.length, "k_tex", NULL, 0, NULL, 0, &comp_us, err, sizeof(err));
            if (!pso) { fprintf(stderr, "FAIL[2] pso: %s\n", err); return 1; }
            rn_m2v_rt_tex_desc td = {0};
            td.texture_type = 2; // 2D
            td.pixel_format = 70; // RGBA8Unorm
            td.width = 64; td.height = 64; td.depth = 1; td.mipmap_levels = 1; td.sample_count = 1; td.array_length = 1;
            td.usage = 1; // ShaderRead
            td.storage_mode = 0;
            rn_m2v_rt_texture *tsrc = api->texture_create(dev, &td, err, sizeof(err));
            td.usage = 2; // ShaderWrite
            rn_m2v_rt_texture *tdst = api->texture_create(dev, &td, err, sizeof(err));
            uint8_t px[64 * 64 * 4];
            for (int i = 0; i < 64 * 64; i++) {
                px[i*4+0] = 40; px[i*4+1] = 120; px[i*4+2] = 200; px[i*4+3] = 255;
            }
            api->texture_replace_region(tsrc, 0, 0, 0, 64, 64, 1, 0, 0, px, sizeof(px), 64*4, 0, err, sizeof(err));
            rn_m2v_rt_cb *cb = api->cb_create(dev, err, sizeof(err));
            rn_m2v_rt_comp_enc *enc = api->comp_begin(cb, err, sizeof(err));
            api->comp_set_pso(enc, pso, err, sizeof(err));
            api->comp_set_texture(enc, tsrc, 0, err, sizeof(err));
            api->comp_set_texture(enc, tdst, 1, err, sizeof(err));
            uint32_t th[3] = {64, 64, 1}, tg[3] = {8, 8, 1};
            api->comp_dispatch_threads(enc, th, tg, err, sizeof(err));
            api->comp_end(enc);
            if (api->cb_commit_and_wait(cb, err, sizeof(err)) != 0) {
                fprintf(stderr, "FAIL[2] submit: %s\n", err); return 1;
            }
            uint8_t out[64 * 64 * 4] = {0};
            api->texture_get_bytes(tdst, out, sizeof(out), 64*4, 0, 0, 0, 0, 64, 64, 1, 0, 0, err, sizeof(err));
            int bad = 0;
            for (int i = 0; i < 64 * 64; i++) {
                if (out[i*4+0] != 200 || out[i*4+1] != 120 || out[i*4+2] != 40 || out[i*4+3] != 255) bad++;
            }
            printf("[%s] 2. Set 1 Sampled + Constexpr Sampler -> Storage 64x64 (compile %.2f ms, px0=%u,%u,%u,%u, bad=%d)\n",
                   bad ? "FAIL" : "PASS", comp_us / 1000.0, out[0], out[1], out[2], out[3], bad);
            if (!bad) pass++;
            api->cb_destroy(cb); api->texture_destroy(tsrc); api->texture_destroy(tdst); api->compute_pso_destroy(pso);
        }

        // 3. sRGB Compute Write (BGRA8Unorm_sRGB = 81): linear 0.2 -> sRGB byte 124
        {
            uint64_t comp_us = 0;
            rn_m2v_rt_compute_pso *pso = api->compute_pso_create(
                dev, bc_srgb.bytes, bc_srgb.length, "k_srgb_write", NULL, 0, NULL, 0, &comp_us, err, sizeof(err));
            if (!pso) { fprintf(stderr, "FAIL[3] pso: %s\n", err); return 1; }
            rn_m2v_rt_tex_desc td = {0};
            td.texture_type = 2; // 2D
            td.pixel_format = 81; // BGRA8Unorm_sRGB
            td.width = 16; td.height = 16; td.depth = 1; td.mipmap_levels = 1; td.sample_count = 1; td.array_length = 1;
            td.usage = 2 | 1; // ShaderWrite | ShaderRead
            td.storage_mode = 0;
            rn_m2v_rt_texture *tdst = api->texture_create(dev, &td, err, sizeof(err));
            if (!tdst) { fprintf(stderr, "FAIL[3] tex: %s\n", err); return 1; }
            rn_m2v_rt_cb *cb = api->cb_create(dev, err, sizeof(err));
            rn_m2v_rt_comp_enc *enc = api->comp_begin(cb, err, sizeof(err));
            api->comp_set_pso(enc, pso, err, sizeof(err));
            api->comp_set_texture(enc, tdst, 0, err, sizeof(err));
            uint32_t th[3] = {16, 16, 1}, tg[3] = {8, 8, 1};
            api->comp_dispatch_threads(enc, th, tg, err, sizeof(err));
            api->comp_end(enc);
            if (api->cb_commit_and_wait(cb, err, sizeof(err)) != 0) {
                fprintf(stderr, "FAIL[3] submit: %s\n", err); return 1;
            }
            uint8_t out[16 * 16 * 4] = {0};
            api->texture_get_bytes(tdst, out, sizeof(out), 16*4, 0, 0, 0, 0, 16, 16, 1, 0, 0, err, sizeof(err));
            int ok = (abs((int)out[0] - 124) <= 1 && abs((int)out[1] - 124) <= 1 && abs((int)out[2] - 124) <= 1 && out[3] == 255);
            printf("[%s] 3. sRGB Compute Write BGRA8Unorm_sRGB (compile %.2f ms, px0=%u,%u,%u,%u want ~124,124,124,255)\n",
                   ok ? "PASS" : "FAIL", comp_us / 1000.0, out[0], out[1], out[2], out[3]);
            if (ok) pass++;
            api->cb_destroy(cb); api->texture_destroy(tdst); api->compute_pso_destroy(pso);
        }

        // 4. Render VS+FS Set 1 Texture + Explicit Sampler 64x64
        {
            rn_m2v_rt_render_desc rd = {0};
            rd.ncolor = 1;
            rd.colors[0].pixel_format = 80; // BGRA8Unorm
            rd.colors[0].write_mask = 0xF;  // All
            rd.sample_count = 1;
            uint64_t comp_us = 0;
            rn_m2v_rt_render_pso *rpso = api->render_pso_create(
                dev, bc_vs.bytes, bc_vs.length, "vs_quad", NULL, 0,
                bc_fs.bytes, bc_fs.length, "fs_quad", NULL, 0, &rd, &comp_us, err, sizeof(err));
            if (!rpso) { fprintf(stderr, "FAIL[4] rpso: %s\n", err); return 1; }
            rn_m2v_rt_tex_desc td = {0};
            td.texture_type = 2; td.pixel_format = 80; td.width = 64; td.height = 64;
            td.depth = 1; td.mipmap_levels = 1; td.sample_count = 1; td.array_length = 1;
            td.usage = 1; td.storage_mode = 0;
            rn_m2v_rt_texture *tsrc = api->texture_create(dev, &td, err, sizeof(err));
            td.usage = 4 | 1; // RenderTarget | ShaderRead
            rn_m2v_rt_texture *tdst = api->texture_create(dev, &td, err, sizeof(err));
            uint8_t px[64 * 64 * 4];
            for (int i = 0; i < 64 * 64; i++) {
                px[i*4+0] = 60; px[i*4+1] = 180; px[i*4+2] = 200; px[i*4+3] = 255; // BGRA -> B=60 G=180 R=200
            }
            api->texture_replace_region(tsrc, 0, 0, 0, 64, 64, 1, 0, 0, px, sizeof(px), 64*4, 0, err, sizeof(err));
            rn_m2v_rt_sampler_desc sd = {0};
            sd.normalized = 1; sd.max_aniso = 1; sd.lod_max = 1000.0f;
            rn_m2v_rt_sampler *samp = api->sampler_create(dev, &sd, err, sizeof(err));
            rn_m2v_rt_pass_desc pd = {0};
            pd.ncolor = 1;
            pd.colors[0].texture = tdst;
            pd.colors[0].load_action = 2;  // Clear
            pd.colors[0].store_action = 1; // Store
            pd.colors[0].clear_rgba[3] = 1.0;
            rn_m2v_rt_cb *cb = api->cb_create(dev, err, sizeof(err));
            rn_m2v_rt_rend_enc *enc = api->rend_begin(cb, &pd, err, sizeof(err));
            api->rend_set_pso(enc, rpso, err, sizeof(err));
            api->rend_set_texture(enc, 1, tsrc, 0, err, sizeof(err));
            api->rend_set_sampler(enc, 1, samp, 0, err, sizeof(err));
            api->rend_draw(enc, 3, 0, 3, 1, 0, err, sizeof(err)); // Triangle = 3
            api->rend_end(enc);
            if (api->cb_commit_and_wait(cb, err, sizeof(err)) != 0) {
                fprintf(stderr, "FAIL[4] submit: %s\n", err); return 1;
            }
            uint8_t out[64 * 64 * 4] = {0};
            api->texture_get_bytes(tdst, out, sizeof(out), 64*4, 0, 0, 0, 0, 64, 64, 1, 0, 0, err, sizeof(err));
            // BGRA: B=60, G=180, R=100, A=255
            int ok = (abs((int)out[0] - 60) <= 1 && abs((int)out[1] - 180) <= 1 && abs((int)out[2] - 100) <= 1 && out[3] == 255);
            printf("[%s] 4. Render VS+FS Set 1 Tex+Sampler 64x64 (compile %.2f ms, BGRA=%u,%u,%u,%u want 60,180,100,255)\n",
                   ok ? "PASS" : "FAIL", comp_us / 1000.0, out[0], out[1], out[2], out[3]);
            if (ok) pass++;
            api->cb_destroy(cb); api->sampler_destroy(samp); api->texture_destroy(tsrc); api->texture_destroy(tdst); api->render_pso_destroy(rpso);
        }

        // 5. Managed buffer did_modify_range + compute + blit synchronize_resource
        {
            uint64_t comp_us = 0;
            rn_m2v_rt_compute_pso *pso = api->compute_pso_create(
                dev, bc_add.bytes, bc_add.length, "k_add", NULL, 0, NULL, 0, &comp_us, err, sizeof(err));
            const uint32_t N = 256;
            rn_m2v_rt_buffer *ba = api->buffer_create(dev, N * 4, 1, NULL, 0, err, sizeof(err)); // Managed
            rn_m2v_rt_buffer *bb = api->buffer_create(dev, N * 4, 1, NULL, 0, err, sizeof(err)); // Managed
            uint32_t *pa = (uint32_t *)api->buffer_contents(ba);
            for (uint32_t i = 0; i < N; i++) pa[i] = i + 1;
            api->buffer_did_modify_range(ba, 0, N * 4, err, sizeof(err));

            rn_m2v_rt_cb *cb = api->cb_create(dev, err, sizeof(err));
            rn_m2v_rt_comp_enc *cenc = api->comp_begin(cb, err, sizeof(err));
            uint32_t k = 5;
            api->comp_set_pso(cenc, pso, err, sizeof(err));
            api->comp_set_buffer(cenc, ba, 0, 0, err, sizeof(err));
            api->comp_set_buffer(cenc, bb, 0, 1, err, sizeof(err));
            api->comp_set_bytes(cenc, &k, sizeof(k), 2, err, sizeof(err));
            uint32_t th[3] = {N, 1, 1}, tg[3] = {64, 1, 1};
            api->comp_dispatch_threads(cenc, th, tg, err, sizeof(err));
            api->comp_end(cenc);
            rn_m2v_rt_blit_enc *benc = api->blit_begin(cb, err, sizeof(err));
            api->blit_sync_buf(benc, bb, err, sizeof(err));
            api->blit_end(benc);
            if (api->cb_commit_and_wait(cb, err, sizeof(err)) != 0) {
                fprintf(stderr, "FAIL[5] submit: %s\n", err); return 1;
            }
            const uint32_t *pb = (const uint32_t *)api->buffer_contents(bb);
            int bad = 0;
            for (uint32_t i = 0; i < N; i++) {
                if (pb[i] != (i + 1) * 3 + 5) bad++;
            }
            printf("[%s] 5. Managed buffer did_modify + batched compute+sync blit (bad=%d)\n", bad ? "FAIL" : "PASS", bad);
            if (!bad) pass++;
            api->cb_destroy(cb); api->buffer_destroy(ba); api->buffer_destroy(bb); api->compute_pso_destroy(pso);
        }

        printf("TOTAL: %d/%d PASS in %.2f ms\n", pass, total, now_ms() - t0);
        return (pass == total) ? 0 : 1;
    }
}

