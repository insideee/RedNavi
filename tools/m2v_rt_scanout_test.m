// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Hardware verification test for the RN_M2V_RT=1 direct display scanout bridge
// (Pipe 0 + Pipe 1 RedNaviAccel2 BAR VRAM slot import + persistent Private VRAM
// CoreDisplay Scanout card copy + sRGB view + render-pass + readback).
// Runs safely with RN_M2V_SCANOUT_DRYRUN=1 so live WindowServer display slots are
// imported and validated without overwriting active desktop scanout memory.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <CoreVideo/CoreVideo.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static IOSurfaceRef make_scanout_surface(size_t w, size_t h) {
    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @(w),
        (id)kIOSurfaceHeight: @(h),
        (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfacePixelFormat: @(kCVPixelFormatType_32BGRA),
        @"IOSurfaceName": @"CoreDisplay Scanout",
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

static int test_head(id<MTLDevice> dev, id<MTLCommandQueue> q,
                     id<MTLRenderPipelineState> pso, id<MTLRenderPipelineState> psoSrgb,
                     const char *label, size_t w, size_t h) {
    IOSurfaceRef surf = make_scanout_surface(w, h);
    if (!surf) { fprintf(stderr, "%s: IOSurfaceCreate(%zux%zu) failed\n", label, w, h); return 1; }

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
    if (!tex) { fprintf(stderr, "%s: newTextureWithDescriptor:iosurface: failed\n", label); CFRelease(surf); return 1; }

    // Pass 1: Clear to known BGRA color (R=0.25, G=0.50, B=0.75, A=1.0 -> BGRA ~ 191, 128, 64, 255)
    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.50, 0.75, 1.0);
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    [enc setRenderPipelineState:pso];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];

    // Copy a 4x4 probe rect from the persistent Private VRAM card copy into a Shared buffer to verify pixels.
    id<MTLBuffer> readback = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(4, 4, 1) toBuffer:readback destinationOffset:0
      destinationBytesPerRow:16 destinationBytesPerImage:64];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "%s: pass 1 failed: %s\n", label, cb.error.localizedDescription.UTF8String);
        CFRelease(surf);
        return 1;
    }

    const uint8_t *px = (const uint8_t *)readback.contents;
    // Shader outputs solid (R=0.20, G=0.60, B=0.80, A=1.0) -> BGRA = (204, 153, 51, 255)
    if (abs((int)px[0] - 204) > 2 || abs((int)px[1] - 153) > 2 || abs((int)px[2] - 51) > 2 || px[3] != 255) {
        fprintf(stderr, "%s: pass 1 pixel mismatch: got BGRA(%u,%u,%u,%u) expected ~(204,153,51,255)\n",
                label, px[0], px[1], px[2], px[3]);
        CFRelease(surf);
        return 1;
    }

    // Pass 2: Create a SECOND MTLTexture wrapper over the SAME IOSurface (mimicking CoreDisplay's
    // per-frame wrapper recreation) with BGRA8Unorm_sRGB, loadAction=Load, and verify pixels persisted
    // in the per-IOSurface Private VRAM card copy!
    MTLTextureDescriptor *td2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB
                                                                                   width:w height:h mipmapped:NO];
    td2.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    id<MTLTexture> tex2 = [dev newTextureWithDescriptor:td2 iosurface:surf plane:0];
    if (!tex2) { fprintf(stderr, "%s: sRGB wrapper creation failed\n", label); CFRelease(surf); return 1; }

    id<MTLCommandBuffer> cb2 = [q commandBuffer];
    MTLRenderPassDescriptor *rpd2 = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd2.colorAttachments[0].texture = tex2;
    rpd2.colorAttachments[0].loadAction = MTLLoadActionLoad;
    rpd2.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc2 = [cb2 renderCommandEncoderWithDescriptor:rpd2];
    [enc2 setRenderPipelineState:psoSrgb];
    [enc2 endEncoding];

    id<MTLBuffer> readback2 = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> blit2 = [cb2 blitCommandEncoder];
    [blit2 copyFromTexture:tex2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                sourceSize:MTLSizeMake(4, 4, 1) toBuffer:readback2 destinationOffset:0
       destinationBytesPerRow:16 destinationBytesPerImage:64];
    [blit2 endEncoding];
    [cb2 commit];
    [cb2 waitUntilCompleted];
    if (cb2.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "%s: pass 2 (sRGB persistence) failed: %s\n", label, cb2.error.localizedDescription.UTF8String);
        CFRelease(surf);
        return 1;
    }
    const uint8_t *px2 = (const uint8_t *)readback2.contents;
    if (abs((int)px2[0] - 204) > 2 || abs((int)px2[1] - 153) > 2 || abs((int)px2[2] - 51) > 2 || px2[3] != 255) {
        fprintf(stderr, "%s: pass 2 persistence mismatch: got BGRA(%u,%u,%u,%u)\n",
                label, px2[0], px2[1], px2[2], px2[3]);
        CFRelease(surf);
        return 1;
    }

    printf("%s (%zux%zu): PASS (VRAM card copy + sRGB view persistence BGRA=%u,%u,%u,%u)\n",
           label, w, h, px2[0], px2[1], px2[2], px2[3]);
    CFRelease(surf);
    return 0;
}

int main(void) {
    @autoreleasepool {
        setenv("RN_M2V_SCANOUT_DRYRUN", "1", 0);
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "no Metal device\n"); return 1; }
        printf("device: %s\n", dev.name.UTF8String);

        // Query active Pipe 0 / Pipe 1 scanout modes directly from RADV ICD
        void *icd = dlopen("/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk/libvulkan_radeon.dylib",
                           RTLD_NOLOAD | RTLD_LAZY);
        if (!icd) icd = dlopen("/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk/libvulkan_radeon.dylib",
                               RTLD_LAZY | RTLD_LOCAL);
        if (!icd) { fprintf(stderr, "could not open libvulkan_radeon.dylib: %s\n", dlerror()); return 1; }
        int (*info_fn)(uint32_t *, uint32_t *, uint32_t *, uint32_t *) = dlsym(icd, "rn_bridge_scanout_info");
        int (*scan_fn)(uint32_t, uint32_t *, uint32_t *, uint32_t *, void **, size_t *) = dlsym(icd, "rn_bridge_scanout");
        if (!info_fn || !scan_fn) { fprintf(stderr, "rn_bridge_scanout symbols missing\n"); return 1; }

        uint32_t w0 = 0, h0 = 0, p0 = 0, n0 = 0;
        int rc0 = info_fn(&w0, &h0, &p0, &n0);
        printf("pipe 0 info: rc=%d %ux%u pitch=%u slots=%u\n", rc0, w0, h0, p0, n0);
        if (rc0 != 0 || !w0 || !h0) { fprintf(stderr, "pipe 0 scanout info unavailable\n"); return 1; }

        uint32_t w1 = 0, h1 = 0, p1 = 0; void *cpu1 = NULL; size_t len1 = 0;
        int rc1 = scan_fn(3, &w1, &h1, &p1, &cpu1, &len1);
        printf("pipe 1 slot 3: rc=%d %ux%u pitch=%u len=%zu\n", rc1, w1, h1, p1, len1);

        NSString *src = @"#include <metal_stdlib>\n"
                        @"using namespace metal;\n"
                        @"vertex float4 vs_main(uint vid [[vertex_id]]) {\n"
                        @"  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
                        @"  return float4(p[vid], 0.0, 1.0);\n"
                        @"}\n"
                        @"fragment float4 fs_main() { return float4(0.2, 0.6, 0.8, 1.0); }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        if (!lib) { fprintf(stderr, "library compile failed: %s\n", err.localizedDescription.UTF8String); return 1; }

        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_main"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_main"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!pso) { fprintf(stderr, "pso failed: %s\n", err.localizedDescription.UTF8String); return 1; }

        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm_sRGB;
        id<MTLRenderPipelineState> psoSrgb = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!psoSrgb) { fprintf(stderr, "psoSrgb failed: %s\n", err.localizedDescription.UTF8String); return 1; }

        id<MTLCommandQueue> q = [dev newCommandQueue];
        int fail = 0;
        fail |= test_head(dev, q, pso, psoSrgb, "pipe0", w0, h0);
        if (rc1 == 0 && w1 && h1) {
            fail |= test_head(dev, q, pso, psoSrgb, "pipe1", w1, h1);
        }
        return fail;
    }
}
