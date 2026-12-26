// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// End-to-end hardware verification of Caminho 1:
//   Metal MSL -> Apple MTLCompilerService AIR bitcode -> librn_air2spirv_v2.dylib (metal2vulkan 0.2.0,
//   zero libLLVM.dylib / zero libSPIRV-Tools.dylib) -> RedNavi rn_vk Set 1 bindless heap -> RX 7600 GPU.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "../RedNaviMTL/rn_vk.h"
#include "../RedNaviMTL/rn_vk_v2.h"

static NSData *compile_msl_to_air(id<MTLDevice> dev, NSString *src, NSString *fnName) {
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    if (!lib) {
        fprintf(stderr, "newLibraryWithSource failed: %s\n", err.localizedDescription.UTF8String);
        return nil;
    }
    id<MTLFunction> fn = [lib newFunctionWithName:fnName];
    if (!fn) {
        fprintf(stderr, "newFunctionWithName(%s) failed\n", fnName.UTF8String);
        return nil;
    }
    SEL sel = NSSelectorFromString(@"bitcodeData");
    if (![fn respondsToSelector:sel]) {
        fprintf(stderr, "function %s does not respond to bitcodeData\n", fnName.UTF8String);
        return nil;
    }
    id bc = ((id (*)(id, SEL))objc_msgSend)(fn, sel);
    if (![bc isKindOfClass:[NSData class]]) {
        fprintf(stderr, "bitcodeData for %s is not NSData\n", fnName.UTF8String);
        return nil;
    }
    return (NSData *)bc;
}

#include <stdarg.h>
void rn_log(const char *fmt, ...) {
    if (!getenv("RN_V2_VERBOSE")) return;
    va_list ap; va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *v2_dylib = argc > 1 ? argv[1]
            : "/Users/nside/.t3/scratch/2026-12-24-so-we-running-a-ryzentosh-6590209c/rn-air2spirv-v2/target/release/librn_air2spirv_v2.dylib";

        setenv("RN_AIR_V2", "1", 1);
        id<MTLDevice> mtlDev = MTLCreateSystemDefaultDevice();
        if (!mtlDev) { fprintf(stderr, "FAIL: no Metal device\n"); return 1; }
        printf("Metal device: %s\n", mtlDev.name.UTF8String);

        char err[512] = {0};
        rn_vk *vk = rn_vk_open("/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk", err, sizeof(err));
        if (!vk) { fprintf(stderr, "FAIL: rn_vk_open: %s\n", err); return 1; }
        rn_vk_v2 *v2 = rn_vk_v2_create(vk, v2_dylib, err, sizeof(err));
        if (!v2) { fprintf(stderr, "FAIL: rn_vk_v2_create: %s\n", err); return 1; }
        printf("PASS: rn_vk_v2 initialized (Set 1 identity bindless heap + metal2vulkan 0.2.0, ZERO libLLVM/spirv-val)\n");

        // -----------------------------------------------------------------
        // TEST 1: Compute Buffer Kernel (non-uniform grid 1000, tpt 64)
        // -----------------------------------------------------------------
        NSString *msl1 =
            @"#include <metal_stdlib>\n"
            @"using namespace metal;\n"
            @"kernel void vec_fma(device const float *a [[buffer(0)]],\n"
            @"                    device const float *b [[buffer(1)]],\n"
            @"                    device float *out [[buffer(2)]],\n"
            @"                    constant float &scale [[buffer(3)]],\n"
            @"                    uint gid [[thread_position_in_grid]]) {\n"
            @"    out[gid] = a[gid] * scale + b[gid];\n"
            @"}\n";
        NSData *air1 = compile_msl_to_air(mtlDev, msl1, @"vec_fma");
        if (!air1) return 1;
        uint64_t t1_us = 0;
        rn_vk_v2_compute *c1 = rn_vk_v2_compute_create(v2, air1.bytes, air1.length, "vec_fma", NULL, 0, &t1_us, err, sizeof(err));
        if (!c1) { fprintf(stderr, "FAIL: Test 1 compile: %s\n", err); return 1; }

        const uint32_t N = 1000;
        rn_vk_buffer *ba = rn_vk_buffer_create(vk, N * sizeof(float));
        rn_vk_buffer *bb = rn_vk_buffer_create(vk, N * sizeof(float));
        rn_vk_buffer *bo = rn_vk_buffer_create(vk, N * sizeof(float));
        rn_vk_buffer *bs = rn_vk_buffer_create(vk, 16);
        float *pa = rn_vk_buffer_contents(ba), *pb = rn_vk_buffer_contents(bb), *po = rn_vk_buffer_contents(bo);
        float *ps = rn_vk_buffer_contents(bs);
        *ps = 2.5f;
        for (uint32_t i = 0; i < N; i++) { pa[i] = (float)i * 0.5f; pb[i] = (float)(N - i); po[i] = -1.0f; }

        rn_vk_v2_bindings b1 = {0};
        b1.buffers[0] = ba; b1.buffers[1] = bb; b1.buffers[2] = bo; b1.buffers[3] = bs;
        uint32_t th1[3] = {N, 1, 1}, tpt1[3] = {64, 1, 1};
        if (rn_vk_v2_compute_dispatch_threads(v2, c1, &b1, th1, tpt1, err, sizeof(err)) != 0) {
            fprintf(stderr, "FAIL: Test 1 dispatch: %s\n", err); return 1;
        }
        int bad1 = 0;
        for (uint32_t i = 0; i < N; i++) {
            float want = pa[i] * 2.5f + pb[i];
            if (fabsf(po[i] - want) > 1e-4f) {
                if (bad1 < 5) fprintf(stderr, "  Test 1 mismatch [%u]: got %f want %f\n", i, po[i], want);
                bad1++;
            }
        }
        printf("TEST 1 (Compute Buffer BDA + non-uniform 1000 threads): compile=%.2f ms, mismatches=%d/%u -> %s\n",
               t1_us / 1000.0, bad1, N, bad1 == 0 ? "PASS" : "FAIL");
        if (bad1) return 1;

        // -----------------------------------------------------------------
        // TEST 2: Compute Texture Sample (constexpr sampler) -> Storage Image Write (Set 1!)
        // -----------------------------------------------------------------
        NSString *msl2 =
            @"#include <metal_stdlib>\n"
            @"using namespace metal;\n"
            @"kernel void tex_swizzle(texture2d<float, access::sample> src [[texture(0)]],\n"
            @"                        texture2d<float, access::write> dst [[texture(1)]],\n"
            @"                        uint2 gid [[thread_position_in_grid]]) {\n"
            @"    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);\n"
            @"    float2 uv = (float2(gid) + 0.5) / float2(dst.get_width(), dst.get_height());\n"
            @"    float4 c = src.sample(s, uv);\n"
            @"    dst.write(float4(c.b, c.g, c.r, 1.0), gid);\n"
            @"}\n";
        NSData *air2 = compile_msl_to_air(mtlDev, msl2, @"tex_swizzle");
        if (!air2) return 1;
        uint64_t t2_us = 0;
        rn_vk_v2_compute *c2 = rn_vk_v2_compute_create(v2, air2.bytes, air2.length, "tex_swizzle", NULL, 0, &t2_us, err, sizeof(err));
        if (!c2) { fprintf(stderr, "FAIL: Test 2 compile: %s\n", err); return 1; }

        const uint32_t W = 64, H = 64;
        rn_vk_image *imgSrc = rn_vk_image_create(vk, RN_VK_RGBA8, W, H);
        rn_vk_image *imgMid = rn_vk_image_create(vk, RN_VK_RGBA8, W, H);
        uint8_t *srcPx = rn_vk_image_staging(imgSrc);
        for (uint32_t y = 0; y < H; y++) {
            for (uint32_t x = 0; x < W; x++) {
                uint8_t *p = srcPx + (y * W + x) * 4;
                p[0] = (uint8_t)(x * 4);       // R
                p[1] = (uint8_t)(y * 4);       // G
                p[2] = (uint8_t)(255 - x * 4); // B
                p[3] = 255;                    // A
            }
        }
        rn_vk_image_ensure_uploaded(vk, imgSrc);
        rn_vk_image_ensure_uploaded(vk, imgMid);
        uint64_t idSrc = rn_vk_v2_register_image(v2, imgSrc, 70 /* RGBA8Unorm */);
        uint64_t idMid = rn_vk_v2_register_image(v2, imgMid, 70 /* RGBA8Unorm */);

        rn_vk_v2_bindings b2 = {0};
        b2.textures[0] = imgSrc; b2.texture_ids[0] = idSrc;
        b2.textures[1] = imgMid; b2.texture_ids[1] = idMid;
        uint32_t th2[3] = {W, H, 1}, tpt2[3] = {8, 8, 1};
        if (rn_vk_v2_compute_dispatch_threads(v2, c2, &b2, th2, tpt2, err, sizeof(err)) != 0) {
            fprintf(stderr, "FAIL: Test 2 dispatch: %s\n", err); return 1;
        }
        rn_vk_image_readback_to_host(vk, imgMid);
        uint8_t *midPx = rn_vk_image_staging(imgMid);
        int bad2 = 0;
        for (uint32_t y = 0; y < H; y++) {
            for (uint32_t x = 0; x < W; x++) {
                uint8_t *p = midPx + (y * W + x) * 4;
                uint8_t wr = (uint8_t)(255 - x * 4), wg = (uint8_t)(y * 4), wb = (uint8_t)(x * 4), wa = 255;
                if (abs((int)p[0] - (int)wr) > 1 || abs((int)p[1] - (int)wg) > 1 || abs((int)p[2] - (int)wb) > 1 || p[3] != wa) {
                    if (bad2 < 5) fprintf(stderr, "  Test 2 mismatch (%u,%u): got (%u,%u,%u,%u) want (%u,%u,%u,%u)\n", x, y, p[0], p[1], p[2], p[3], wr, wg, wb, wa);
                    bad2++;
                }
            }
        }
        printf("TEST 2 (Set 1 Sampled + Constexpr Sampler -> Storage Image %ux%u): compile=%.2f ms, mismatches=%d/%u -> %s\n",
               W, H, t2_us / 1000.0, bad2, W * H, bad2 == 0 ? "PASS" : "FAIL");
        if (bad2) return 1;

        // -----------------------------------------------------------------
        // TEST 3: Render Pipeline (Vertex + Fragment sampling imgMid via explicit Set 1 Sampler -> imgDst)
        // -----------------------------------------------------------------
        NSString *msl3 =
            @"#include <metal_stdlib>\n"
            @"using namespace metal;\n"
            @"struct VOut { float4 pos [[position]]; float2 uv; };\n"
            @"vertex VOut vs_quad(uint vid [[vertex_id]]) {\n"
            @"    const float2 pos[6] = { {-1,-1}, {1,-1}, {-1,1}, {-1,1}, {1,-1}, {1,1} };\n"
            @"    const float2 uv[6]  = { {0,1}, {1,1}, {0,0}, {0,0}, {1,1}, {1,0} };\n"
            @"    VOut o; o.pos = float4(pos[vid], 0.0, 1.0); o.uv = uv[vid]; return o;\n"
            @"}\n"
            @"fragment float4 fs_quad(VOut in [[stage_in]],\n"
            @"                        texture2d<float> tex [[texture(0)]],\n"
            @"                        sampler samp [[sampler(0)]]) {\n"
            @"    float4 c = tex.sample(samp, in.uv);\n"
            @"    return float4(c.b, c.g, c.r, 1.0);\n"
            @"}\n";
        NSData *air3v = compile_msl_to_air(mtlDev, msl3, @"vs_quad");
        NSData *air3f = compile_msl_to_air(mtlDev, msl3, @"fs_quad");
        if (!air3v || !air3f) return 1;
        rn_air_v2_render_desc rd = {0};
        rd.ncolor = 1;
        rd.color_formats[0] = 70; // RGBA8Unorm
        rd.sample_count = 1;
        uint64_t t3_us = 0;
        rn_vk_v2_render *r3 = rn_vk_v2_render_create(v2, air3v.bytes, air3v.length, "vs_quad",
                                                     air3f.bytes, air3f.length, "fs_quad",
                                                     &rd, 3 /* triangles */, &t3_us, err, sizeof(err));
        if (!r3) { fprintf(stderr, "FAIL: Test 3 compile: %s\n", err); return 1; }

        rn_vk_image *imgDst = rn_vk_image_create(vk, RN_VK_RGBA8, W, H);
        rn_vk_image_ensure_uploaded(vk, imgDst);
        rn_vk_sampler_desc sd = {.min_filter = 0, .mag_filter = 0, .mip_filter = 0, .address = {1, 1, 1}};
        uint64_t idSamp = rn_vk_v2_register_sampler(v2, &sd);

        rn_vk_v2_bindings vsb = {0}, fsb = {0};
        fsb.textures[0] = imgMid; fsb.texture_ids[0] = idMid;
        fsb.sampler_ids[0] = idSamp;
        float clear[4] = {0, 0, 0, 1};
        if (rn_vk_v2_render_draw(v2, r3, imgDst, clear, &vsb, &fsb, 6, 1, err, sizeof(err)) != 0) {
            fprintf(stderr, "FAIL: Test 3 draw: %s\n", err); return 1;
        }
        rn_vk_image_readback_to_host(vk, imgDst);
        uint8_t *dstPx = rn_vk_image_staging(imgDst);
        int bad3 = 0;
        // Swizzling R<->B twice restores original imgSrc!
        for (uint32_t y = 0; y < H; y++) {
            for (uint32_t x = 0; x < W; x++) {
                uint8_t *p = dstPx + (y * W + x) * 4;
                uint8_t wr = (uint8_t)(x * 4), wg = (uint8_t)(y * 4), wb = (uint8_t)(255 - x * 4), wa = 255;
                if (abs((int)p[0] - (int)wr) > 1 || abs((int)p[1] - (int)wg) > 1 || abs((int)p[2] - (int)wb) > 1 || p[3] != wa) {
                    if (bad3 < 5) fprintf(stderr, "  Test 3 mismatch (%u,%u): got (%u,%u,%u,%u) want (%u,%u,%u,%u)\n", x, y, p[0], p[1], p[2], p[3], wr, wg, wb, wa);
                    bad3++;
                }
            }
        }
        printf("TEST 3 (Render VS+FS Set 1 Texture + Explicit Sampler %ux%u): compile=%.2f ms, mismatches=%d/%u -> %s\n",
               W, H, t3_us / 1000.0, bad3, W * H, bad3 == 0 ? "PASS" : "FAIL");
        if (bad3) return 1;

        rn_vk_v2_render_destroy(v2, r3);
        rn_vk_v2_compute_destroy(v2, c2);
        rn_vk_v2_compute_destroy(v2, c1);
        rn_vk_v2_destroy(v2);
        printf("ALL 3 TESTS PASSED ON HARDWARE (RX 7600, metal2vulkan 0.2.0 + Set 1, ZERO libLLVM/spirv-val)!\n");
        return 0;
    }
}

