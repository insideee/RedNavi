// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Correctness + throughput benchmark for IOSurface textures and NoCopy buffers
// (compares Legacy, Path 2 copied RN_M2V_NO_ZC=1, and Path 2 zero-copy import_host_memory).
#import <Foundation/Foundation.h>
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static NSString *const kSrc =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void k_inc(device uint *buf [[buffer(0)]], uint id [[thread_position_in_grid]]) {\n"
     "    buf[id] = buf[id] + 1u;\n"
     "}\n"
     "kernel void k_copy_tex(texture2d<float, access::read> src [[texture(0)]],\n"
     "                       texture2d<float, access::write> dst [[texture(1)]],\n"
     "                       uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dst.get_width() || gid.y >= dst.get_height()) return;\n"
     "    float4 c = src.read(gid);\n"
     "    dst.write(float4(c.b, c.g, c.r, 1.0f), gid);\n"
     "}\n";

static IOSurfaceRef make_surface(size_t w, size_t h) {
    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @(w),
        (id)kIOSurfaceHeight: @(h),
        (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfaceBytesPerRow: @(w * 4),
        (id)kIOSurfaceAllocSize: @(w * h * 4),
        (id)kIOSurfacePixelFormat: @(kCVPixelFormatType_32BGRA),
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

static int bench_iosurface(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLComputePipelineState> pso,
                           size_t w, size_t h, int iters) {
    IOSurfaceRef sSrc = make_surface(w, h);
    IOSurfaceRef sDst = make_surface(w, h);
    if (!sSrc || !sDst) { fprintf(stderr, "IOSurfaceCreate failed\n"); return 1; }

    IOSurfaceLock(sSrc, 0, NULL);
    uint8_t *p = (uint8_t *)IOSurfaceGetBaseAddress(sSrc);
    for (size_t i = 0; i < w * h; i++) {
        p[i*4+0] = 30; p[i*4+1] = 110; p[i*4+2] = 210; p[i*4+3] = 255; // BGRA: B=30,G=110,R=210
    }
    IOSurfaceUnlock(sSrc, 0, NULL);

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
    id<MTLTexture> tSrc = [dev newTextureWithDescriptor:td iosurface:sSrc plane:0];
    id<MTLTexture> tDst = [dev newTextureWithDescriptor:td iosurface:sDst plane:0];
    if (!tSrc || !tDst) { fprintf(stderr, "newTextureWithDescriptor:iosurface: failed\n"); return 1; }

    // Warmup + verify pixel swap (BGRA B=30,G=110,R=210 -> B=210,G=110,R=30)
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setTexture:tSrc atIndex:0];
    [enc setTexture:tDst atIndex:1];
    [enc dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    IOSurfaceLock(sDst, kIOSurfaceLockReadOnly, NULL);
    const uint8_t *qpx = (const uint8_t *)IOSurfaceGetBaseAddress(sDst);
    int bad = 0;
    for (size_t i = 0; i < w * h; i += 97) {
        if (qpx[i*4+0] != 210 || qpx[i*4+1] != 110 || qpx[i*4+2] != 30 || qpx[i*4+3] != 255) {
            bad++;
            if (bad <= 3) fprintf(stderr, "  iosurface px[%zu]=%u,%u,%u,%u want 210,110,30,255\n", i, qpx[i*4+0], qpx[i*4+1], qpx[i*4+2], qpx[i*4+3]);
        }
    }
    IOSurfaceUnlock(sDst, kIOSurfaceLockReadOnly, NULL);

    // Timed frames (simulating live video/compositor IOSurface update + GPU pass + read)
    double t0 = now_ms();
    for (int it = 0; it < iters; it++) {
        IOSurfaceLock(sSrc, 0, NULL);
        uint8_t *sp = (uint8_t *)IOSurfaceGetBaseAddress(sSrc);
        sp[0] = (uint8_t)(30 + (it & 15));
        IOSurfaceUnlock(sSrc, 0, NULL);

        id<MTLCommandBuffer> cbi = [q commandBuffer];
        id<MTLComputeCommandEncoder> ei = [cbi computeCommandEncoder];
        [ei setComputePipelineState:pso];
        [ei setTexture:tSrc atIndex:0];
        [ei setTexture:tDst atIndex:1];
        [ei dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [ei endEncoding];
        [cbi commit];
        [cbi waitUntilCompleted];
    }
    double ms_per_frame = (now_ms() - t0) / iters;
    printf("[%s] IOSurface %zux%zu (%d frames): %.2f ms/frame (bad=%d)\n",
           bad ? "FAIL" : "PASS", w, h, iters, ms_per_frame, bad);

    tSrc = nil; tDst = nil;
    CFRelease(sSrc); CFRelease(sDst);
    return bad ? 1 : 0;
}

static int bench_nocopy(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLComputePipelineState> pso, size_t nbytes, int iters) {
    void *mem = NULL;
    if (posix_memalign(&mem, 4096, nbytes) != 0 || !mem) { fprintf(stderr, "posix_memalign failed\n"); return 1; }
    uint32_t *u = (uint32_t *)mem;
    size_t count = nbytes / 4;
    for (size_t i = 0; i < count; i++) u[i] = (uint32_t)i;

    id<MTLBuffer> buf = [dev newBufferWithBytesNoCopy:mem length:nbytes options:MTLResourceStorageModeShared deallocator:nil];
    if (!buf) { fprintf(stderr, "newBufferWithBytesNoCopy failed\n"); free(mem); return 1; }

    double t0 = now_ms();
    for (int it = 0; it < iters; it++) {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:buf offset:0 atIndex:0];
        [enc dispatchThreads:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
    }
    double ms_per_iter = (now_ms() - t0) / iters;

    int bad = 0;
    for (size_t i = 0; i < count; i += 1021) {
        if (u[i] != (uint32_t)(i + (size_t)iters)) {
            bad++;
            if (bad <= 3) fprintf(stderr, "  nocopy[%zu]=%u want %u\n", i, u[i], (uint32_t)(i + (size_t)iters));
        }
    }
    printf("[%s] NoCopy buffer %zu MB (%d iters): %.2f ms/iter (bad=%d)\n",
           bad ? "FAIL" : "PASS", nbytes >> 20, iters, ms_per_iter, bad);
    buf = nil;
    free(mem);
    return bad ? 1 : 0;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        printf("device: %s\n", dev.name.UTF8String);
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSrc options:nil error:&err];
        if (!lib) { fprintf(stderr, "lib: %s\n", err.localizedDescription.UTF8String); return 1; }
        id<MTLComputePipelineState> pInc = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k_inc"] error:&err];
        id<MTLComputePipelineState> pCopy = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k_copy_tex"] error:&err];
        if (!pInc || !pCopy) { fprintf(stderr, "pso: %s\n", err.localizedDescription.UTF8String); return 1; }
        id<MTLCommandQueue> q = [dev newCommandQueue];

        int rc = 0;
        rc |= bench_nocopy(dev, q, pInc, 16u << 20, 10);
        rc |= bench_iosurface(dev, q, pCopy, 1920, 1080, 10);
        rc |= bench_iosurface(dev, q, pCopy, 3840, 2160, 5);
        return rc;
    }
}

