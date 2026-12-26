// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Correctness + throughput benchmark for IOSurface textures, NoCopy buffers,
// and UAPI v12 VCN -> Metal VRAM zero-copy twin sharing (--vram-twin).
#import <Foundation/Foundation.h>
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurface.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "../RedNavi/rn_uapi.h"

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
     "}\n"
     "kernel void k_ycbcr_probe(texture2d<float, access::read> yTex [[texture(0)]],\n"
     "                          texture2d<float, access::read> uvTex [[texture(1)]],\n"
     "                          device uint *outWords [[buffer(0)]],\n"
     "                          uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= 1920u || gid.y >= 1080u) return;\n"
     "    uint2 yCoord = gid * 2u;\n"
     "    float y0 = yTex.read(yCoord).r;\n"
     "    float y1 = yTex.read(yCoord + uint2(1u, 1u)).r;\n"
     "    float2 uv = uvTex.read(gid).rg;\n"
     "    uint yw0 = uint(y0 * 65535.0f + 0.5f);\n"
     "    uint yw1 = uint(y1 * 65535.0f + 0.5f);\n"
     "    uint cbw = uint(uv.x * 65535.0f + 0.5f);\n"
     "    uint crw = uint(uv.y * 65535.0f + 0.5f);\n"
     "    if (gid.x == 0u && gid.y == 0u) {\n"
     "        outWords[0] = yw0;\n"
     "        outWords[2] = cbw;\n"
     "        outWords[3] = crw;\n"
     "    }\n"
     "    if (gid.x == 1919u && gid.y == 1079u) {\n"
     "        outWords[1] = yw1;\n"
     "    }\n"
     "    if ((yw0 | yw1 | cbw | crw) == 0xffffffffu) {\n"
     "        outWords[4] = yw0;\n"
     "    }\n"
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

typedef int (*pfn_tok_from_fd_t)(int, uint64_t *, uint64_t *, uint64_t *);
typedef int (*pfn_share_pub_t)(const struct rn_uc_share_publish *, struct rn_uc_share_publish_result *);

static int query_kext_uapi_version(uint32_t *outVersion) {
    if (outVersion) *outVersion = 0;
    io_service_t svc = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching("RedNaviProbe"));
    if (!svc) return -ENODEV;
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || !conn) return -EACCES;
    struct rn_uc_info info;
    size_t sz = sizeof(info);
    memset(&info, 0, sizeof(info));
    kr = IOConnectCallStructMethod(conn, RN_UC_INFO, NULL, 0, &info, &sz);
    IOServiceClose(conn);
    if (kr != KERN_SUCCESS) return -EIO;
    if (outVersion) *outVersion = info.version;
    return 0;
}

static int bench_vram_twin(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib,
                           int iters, int requireV12) {
    uint32_t kextVer = 0;
    int krc = query_kext_uapi_version(&kextVer);
    if (krc != 0) {
        printf("[%s] vram-twin: RedNaviProbe IOKit user client unavailable (rc=%d); cannot run UAPI v12 VRAM twin test.\n",
               requireV12 ? "FAIL" : "SKIP", krc);
        return requireV12 ? 1 : 0;
    }
    if (kextVer < 12u) {
        printf("[%s] vram-twin: booted RedNaviProbe kext is UAPI v%u (requires UAPI >= v12 + Step 4 ABI v10 for RN_BO_VRAM export/share).\n",
               requireV12 ? "FAIL" : "SKIP", kextVer);
        return requireV12 ? 1 : 0;
    }

    const uint32_t w = 3840, h = 2160;
    const uint32_t bpr0 = 7680, bpr1 = 7680;
    const uint64_t off0 = 0, off1 = 16588800ull, total = 24883200ull;

    NSError *err = nil;
    id<MTLFunction> fnProbe = [lib newFunctionWithName:@"k_ycbcr_probe"];
    id<MTLComputePipelineState> pso = fnProbe ? [dev newComputePipelineStateWithFunction:fnProbe error:&err] : nil;
    if (!pso) {
        fprintf(stderr, "[FAIL] vram-twin: k_ycbcr_probe PSO failed: %s\n",
                err ? err.localizedDescription.UTF8String : "nil function");
        return 1;
    }

    const char *vkDir = getenv("RN_VK_DIR") ? getenv("RN_VK_DIR")
                      : "/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk";
    char radvPath[1024];
    snprintf(radvPath, sizeof(radvPath), "%s/libvulkan_radeon.dylib", vkDir);
    void *radv = dlopen(radvPath, RTLD_NOW | RTLD_LOCAL);
    PFN_vkGetInstanceProcAddr gipa = radv ? (PFN_vkGetInstanceProcAddr)dlsym(radv, "vk_icdGetInstanceProcAddr") : NULL;
    pfn_tok_from_fd_t tokFromFd = radv ? (pfn_tok_from_fd_t)dlsym(radv, "rn_bridge_bo_token_from_fd") : NULL;
    pfn_share_pub_t sharePub = radv ? (pfn_share_pub_t)dlsym(radv, "rn_bridge_share_publish") : NULL;
    if (!gipa || !tokFromFd || !sharePub) {
        printf("[%s] vram-twin: %s does not export UAPI v12 rn_bridge_share_publish / rn_bridge_bo_token_from_fd yet.\n",
               requireV12 ? "FAIL" : "SKIP", radvPath);
        if (radv) dlclose(radv);
        return requireV12 ? 1 : 0;
    }

    NSDictionary *p0 = @{
        (id)kIOSurfacePlaneWidth: @(w), (id)kIOSurfacePlaneHeight: @(h),
        (id)kIOSurfacePlaneBytesPerElement: @2, (id)kIOSurfacePlaneBytesPerRow: @(bpr0),
        (id)kIOSurfacePlaneSize: @(off1), (id)kIOSurfacePlaneOffset: @0,
    };
    NSDictionary *p1 = @{
        (id)kIOSurfacePlaneWidth: @(w / 2), (id)kIOSurfacePlaneHeight: @(h / 2),
        (id)kIOSurfacePlaneBytesPerElement: @4, (id)kIOSurfacePlaneBytesPerRow: @(bpr1),
        (id)kIOSurfacePlaneSize: @(total - off1), (id)kIOSurfacePlaneOffset: @(off1),
    };
    IOSurfaceRef io = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h),
        (id)kIOSurfacePixelFormat: @((uint32_t)'x420'), (id)kIOSurfaceAllocSize: @(total),
        (id)kIOSurfacePlaneInfo: @[p0, p1],
    });
    if (!io) {
        fprintf(stderr, "[FAIL] vram-twin: IOSurfaceCreate(x420) failed\n");
        dlclose(radv);
        return 1;
    }

    // Poison host IOSurface planes with sentinel pattern: Y=0x2000, Cb=0x3000, Cr=0x5000
    IOSurfaceLock(io, 0, NULL);
    uint16_t *hy = (uint16_t *)IOSurfaceGetBaseAddressOfPlane(io, 0);
    uint16_t *huv = (uint16_t *)IOSurfaceGetBaseAddressOfPlane(io, 1);
    for (size_t i = 0; i < (off1 / 2); i++) hy[i] = 0x2000u;
    for (size_t i = 0; i < ((total - off1) / 4); i++) {
        huv[i * 2] = 0x3000u;
        huv[i * 2 + 1] = 0x5000u;
    }
    IOSurfaceUnlock(io, 0, NULL);

    PFN_vkCreateInstance pCreateInst = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst = VK_NULL_HANDLE;
    if (!pCreateInst || pCreateInst(&ici, NULL, &inst) != VK_SUCCESS) {
        fprintf(stderr, "[FAIL] vram-twin: vkCreateInstance failed\n");
        CFRelease(io);
        dlclose(radv);
        return 1;
    }

    PFN_vkDestroyInstance pDestroyInst = (PFN_vkDestroyInstance)gipa(inst, "vkDestroyInstance");
    PFN_vkEnumeratePhysicalDevices pEnumPd = (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceMemoryProperties pMemProps = (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(inst, "vkGetPhysicalDeviceMemoryProperties");
    PFN_vkCreateDevice pCreateDev = (PFN_vkCreateDevice)gipa(inst, "vkCreateDevice");
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");

    VkPhysicalDevice pd = VK_NULL_HANDLE;
    uint32_t npd = 1;
    if (!pEnumPd || pEnumPd(inst, &npd, &pd) != VK_SUCCESS || !pd) {
        fprintf(stderr, "[FAIL] vram-twin: vkEnumeratePhysicalDevices failed\n");
        if (pDestroyInst) pDestroyInst(inst, NULL);
        CFRelease(io);
        dlclose(radv);
        return 1;
    }
    VkPhysicalDeviceMemoryProperties mp;
    pMemProps(pd, &mp);

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &prio };
    const char *exts[] = { VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME };
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci, .enabledExtensionCount = 2, .ppEnabledExtensionNames = exts };
    VkDevice vdev = VK_NULL_HANDLE;
    if (pCreateDev(pd, &dci, NULL, &vdev) != VK_SUCCESS || !vdev) {
        fprintf(stderr, "[FAIL] vram-twin: vkCreateDevice(external_memory_dma_buf) failed\n");
        if (pDestroyInst) pDestroyInst(inst, NULL);
        CFRelease(io);
        dlclose(radv);
        return 1;
    }

    #define VFN(T, N) T N = (T)gdpa(vdev, #N)
    VFN(PFN_vkDestroyDevice, vkDestroyDevice);
    VFN(PFN_vkGetDeviceQueue, vkGetDeviceQueue);
    VFN(PFN_vkCreateBuffer, vkCreateBuffer);
    VFN(PFN_vkDestroyBuffer, vkDestroyBuffer);
    VFN(PFN_vkGetBufferMemoryRequirements, vkGetBufferMemoryRequirements);
    VFN(PFN_vkAllocateMemory, vkAllocateMemory);
    VFN(PFN_vkFreeMemory, vkFreeMemory);
    VFN(PFN_vkBindBufferMemory, vkBindBufferMemory);
    VFN(PFN_vkMapMemory, vkMapMemory);
    VFN(PFN_vkUnmapMemory, vkUnmapMemory);
    VFN(PFN_vkGetMemoryFdKHR, vkGetMemoryFdKHR);
    VFN(PFN_vkCreateCommandPool, vkCreateCommandPool);
    VFN(PFN_vkDestroyCommandPool, vkDestroyCommandPool);
    VFN(PFN_vkAllocateCommandBuffers, vkAllocateCommandBuffers);
    VFN(PFN_vkBeginCommandBuffer, vkBeginCommandBuffer);
    VFN(PFN_vkEndCommandBuffer, vkEndCommandBuffer);
    VFN(PFN_vkCmdCopyBuffer, vkCmdCopyBuffer);
    VFN(PFN_vkQueueSubmit, vkQueueSubmit);
    VFN(PFN_vkQueueWaitIdle, vkQueueWaitIdle);
    #undef VFN

    int vramMt = -1, hostMt = -1;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
        if (vramMt < 0 && (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && !(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
            vramMt = (int)i;
        if (hostMt < 0 && (f & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                          (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
            hostMt = (int)i;
    }
    if (vramMt < 0 || hostMt < 0 || !vkGetMemoryFdKHR) {
        fprintf(stderr, "[FAIL] vram-twin: missing pure DEVICE_LOCAL (%d) or HOST_VISIBLE (%d) heap or vkGetMemoryFdKHR\n", vramMt, hostMt);
        vkDestroyDevice(vdev, NULL);
        if (pDestroyInst) pDestroyInst(inst, NULL);
        CFRelease(io);
        dlclose(radv);
        return 1;
    }

    VkExternalMemoryBufferCreateInfo emb = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
    VkBufferCreateInfo tbci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &emb, .size = total, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT };
    VkBuffer twinBuf = VK_NULL_HANDLE, stgBuf = VK_NULL_HANDLE;
    VkDeviceMemory twinMem = VK_NULL_HANDLE, stgMem = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    int rc = 1;

    if (vkCreateBuffer(vdev, &tbci, NULL, &twinBuf) != VK_SUCCESS) goto cleanup;
    VkMemoryRequirements tmr;
    vkGetBufferMemoryRequirements(vdev, twinBuf, &tmr);
    VkExportMemoryAllocateInfo ema = { .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
    VkMemoryAllocateInfo tmai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &ema, .allocationSize = tmr.size, .memoryTypeIndex = (uint32_t)vramMt };
    if (vkAllocateMemory(vdev, &tmai, NULL, &twinMem) != VK_SUCCESS || vkBindBufferMemory(vdev, twinBuf, twinMem, 0) != VK_SUCCESS) goto cleanup;

    {
        VkBufferCreateInfo sbci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = total, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT };
        if (vkCreateBuffer(vdev, &sbci, NULL, &stgBuf) != VK_SUCCESS) goto cleanup;
        VkMemoryRequirements smr;
        vkGetBufferMemoryRequirements(vdev, stgBuf, &smr);
        VkMemoryAllocateInfo smai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = smr.size, .memoryTypeIndex = (uint32_t)hostMt };
        uint16_t *sp = NULL;
        if (vkAllocateMemory(vdev, &smai, NULL, &stgMem) != VK_SUCCESS ||
            vkBindBufferMemory(vdev, stgBuf, stgMem, 0) != VK_SUCCESS ||
            vkMapMemory(vdev, stgMem, 0, total, 0, (void **)&sp) != VK_SUCCESS || !sp) goto cleanup;
        for (size_t i = 0; i < (off1 / 2); i++) sp[i] = 0xC000u;
        uint16_t *suv = (uint16_t *)((uint8_t *)sp + off1);
        for (size_t i = 0; i < ((total - off1) / 4); i++) { suv[i * 2] = 0x4000u; suv[i * 2 + 1] = 0x8000u; }
        vkUnmapMemory(vdev, stgMem);
    }

    {
        VkQueue vq = VK_NULL_HANDLE;
        vkGetDeviceQueue(vdev, 0, 0, &vq);
        VkCommandPoolCreateInfo cpci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = 0 };
        if (vkCreateCommandPool(vdev, &cpci, NULL, &pool) != VK_SUCCESS) goto cleanup;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkCommandBufferAllocateInfo cbai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
        vkAllocateCommandBuffers(vdev, &cbai, &cmd);
        VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        vkBeginCommandBuffer(cmd, &bi);
        VkBufferCopy reg = { 0, 0, total };
        vkCmdCopyBuffer(cmd, stgBuf, twinBuf, 1, &reg);
        vkEndCommandBuffer(cmd);
        VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd };
        if (vkQueueSubmit(vq, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS || vkQueueWaitIdle(vq) != VK_SUCCESS) goto cleanup;
    }

    {
        int tfd = -1;
        VkMemoryGetFdInfoKHR gfi = { .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, .memory = twinMem, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
        if (vkGetMemoryFdKHR(vdev, &gfi, &tfd) != VK_SUCCESS || tfd < 0) goto cleanup;
        uint64_t tokHi = 0, tokLo = 0, tokSz = 0;
        int trc = tokFromFd(tfd, &tokHi, &tokLo, &tokSz);
        close(tfd);
        if (trc != 0 || (tokHi == 0 && tokLo == 0)) goto cleanup;

        struct rn_uc_share_publish pub;
        memset(&pub, 0, sizeof(pub));
        pub.surface_id = IOSurfaceGetID(io);
        pub.seed = IOSurfaceGetSeed(io);
        pub.token_hi = tokHi;
        pub.token_lo = tokLo;
        pub.flags = 0;
        pub.layout = (struct rn_uc_share_layout){
            .fourcc = (uint32_t)'x420', .width = w, .height = h, .planes = 2,
            .offset = { off0, off1 }, .bpr = { bpr0, bpr1 }, .mtl_pf = { 20u, 60u },
        };
        if (sharePub(&pub, NULL) != 0) goto cleanup;

        MTLTextureDescriptor *tdY = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Unorm width:w height:h mipmapped:NO];
        tdY.usage = MTLTextureUsageShaderRead;
        MTLTextureDescriptor *tdUV = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG16Unorm width:w / 2 height:h / 2 mipmapped:NO];
        tdUV.usage = MTLTextureUsageShaderRead;
        id<MTLBuffer> outBuf = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];

        double tCold0 = now_ms();
        id<MTLTexture> texY = [dev newTextureWithDescriptor:tdY iosurface:io plane:0];
        id<MTLTexture> texUV = [dev newTextureWithDescriptor:tdUV iosurface:io plane:1];
        double coldImportBindMs = now_ms() - tCold0;
        if (!texY || !texUV || !outBuf) { pub.flags = RN_SHARE_UNPUBLISH; sharePub(&pub, NULL); goto cleanup; }

        int (^runProbe)(id<MTLTexture>, id<MTLTexture>, uint32_t, uint32_t, uint32_t, const char *) =
            ^int(id<MTLTexture> yT, id<MTLTexture> uvT, uint32_t expY, uint32_t expCb, uint32_t expCr, const char *tag) {
                uint32_t *ow = (uint32_t *)outBuf.contents;
                memset(ow, 0, 32);
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:pso];
                [enc setTexture:yT atIndex:0];
                [enc setTexture:uvT atIndex:1];
                [enc setBuffer:outBuf offset:0 atIndex:0];
                [enc dispatchThreads:MTLSizeMake(w / 2, h / 2, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                int ok = (abs((int)ow[0] - (int)expY) <= 1 && abs((int)ow[1] - (int)expY) <= 1 &&
                          abs((int)ow[2] - (int)expCb) <= 1 && abs((int)ow[3] - (int)expCr) <= 1);
                printf("[%s] vram-twin %s: got=(0x%04x,0x%04x,0x%04x,0x%04x) want=(0x%04x,0x%04x,0x%04x)\n",
                       ok ? "PASS" : "FAIL", tag, ow[0], ow[1], ow[2], ow[3], expY, expCb, expCr);
                return ok ? 0 : 1;
            };

        rc = 0;
        rc |= runProbe(texY, texUV, 0xC000u, 0x4000u, 0x8000u, "zero-copy-hit");

        IOSurfaceLock(io, 0, NULL);
        IOSurfaceUnlock(io, 0, NULL);
        rc |= runProbe(texY, texUV, 0x2000u, 0x3000u, 0x5000u, "seed-mismatch-commit-fallback");
        {
            id<MTLTexture> fbY = [dev newTextureWithDescriptor:tdY iosurface:io plane:0];
            id<MTLTexture> fbUV = [dev newTextureWithDescriptor:tdUV iosurface:io plane:1];
            rc |= runProbe(fbY, fbUV, 0x2000u, 0x3000u, 0x5000u, "seed-mismatch-acquire-fallback");
        }

        pub.seed = IOSurfaceGetSeed(io);
        pub.flags = 0;
        sharePub(&pub, NULL);

        double bindTotalMs = 0.0;
        double tLoop0 = now_ms();
        for (int i = 0; i < iters; i++) {
            @autoreleasepool {
                double tb0 = now_ms();
                id<MTLTexture> ty = [dev newTextureWithDescriptor:tdY iosurface:io plane:0];
                id<MTLTexture> tuv = [dev newTextureWithDescriptor:tdUV iosurface:io plane:1];
                bindTotalMs += (now_ms() - tb0);

                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:pso];
                [enc setTexture:ty atIndex:0];
                [enc setTexture:tuv atIndex:1];
                [enc setBuffer:outBuf offset:0 atIndex:0];
                [enc dispatchThreads:MTLSizeMake(w / 2, h / 2, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
            }
        }
        double loopTotalMs = now_ms() - tLoop0;
        const uint32_t *ow = (const uint32_t *)outBuf.contents;
        int benchOk = (abs((int)ow[0] - 0xC000) <= 1 && abs((int)ow[1] - 0xC000) <= 1 &&
                       abs((int)ow[2] - 0x4000) <= 1 && abs((int)ow[3] - 0x8000) <= 1);
        if (!benchOk) rc |= 1;
        printf("[%s] vram-twin 4K x420 latency (%d iters): cold_import_bind=%.3f ms, cached_bind=%.3f ms/iter, bind+4K_read=%.3f ms/iter\n",
               benchOk ? "PASS" : "FAIL", iters, coldImportBindMs, bindTotalMs / iters, loopTotalMs / iters);

        pub.flags = RN_SHARE_UNPUBLISH;
        sharePub(&pub, NULL);
        texY = nil; texUV = nil; outBuf = nil;
    }

cleanup:
    if (pool) vkDestroyCommandPool(vdev, pool, NULL);
    if (stgBuf) vkDestroyBuffer(vdev, stgBuf, NULL);
    if (stgMem) vkFreeMemory(vdev, stgMem, NULL);
    if (twinBuf) vkDestroyBuffer(vdev, twinBuf, NULL);
    if (twinMem) vkFreeMemory(vdev, twinMem, NULL);
    if (vdev) vkDestroyDevice(vdev, NULL);
    if (inst && pDestroyInst) pDestroyInst(inst, NULL);
    if (io) CFRelease(io);
    if (radv) dlclose(radv);
    return rc;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        int vramTwin = 0, requireV12 = 0, itersOverride = 0;
        int runNocopy = 0, run1080p = 0, run4k = 0;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--vram-twin") == 0) vramTwin = 1;
            else if (strcmp(argv[i], "--require-v12") == 0) requireV12 = 1;
            else if (strcmp(argv[i], "--iters") == 0 && i + 1 < argc) itersOverride = atoi(argv[++i]);
            else if (strcmp(argv[i], "nocopy") == 0) runNocopy = 1;
            else if (strcmp(argv[i], "1080p") == 0) run1080p = 1;
            else if (strcmp(argv[i], "4K") == 0 || strcmp(argv[i], "4k") == 0) run4k = 1;
            else {
                fprintf(stderr, "usage: %s [nocopy] [1080p] [4K] [--vram-twin] [--iters N] [--require-v12]\n", argv[0]);
                return 2;
            }
        }
        if (vramTwin) {
            setenv("RN_M2V_RT", "1", 0);
            setenv("RN_VCN_ZC", "1", 0);
        } else if (!runNocopy && !run1080p && !run4k) {
            runNocopy = run1080p = run4k = 1;
        }

        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "MTLCreateSystemDefaultDevice returned nil\n"); return 1; }
        printf("device: %s\n", dev.name.UTF8String);
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSrc options:nil error:&err];
        if (!lib) { fprintf(stderr, "lib: %s\n", err.localizedDescription.UTF8String); return 1; }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) { fprintf(stderr, "newCommandQueue returned nil\n"); return 1; }

        if (vramTwin) {
            return bench_vram_twin(dev, q, lib, itersOverride > 0 ? itersOverride : 200, requireV12);
        }

        id<MTLComputePipelineState> pInc = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k_inc"] error:&err];
        id<MTLComputePipelineState> pCopy = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k_copy_tex"] error:&err];
        if (!pInc || !pCopy) { fprintf(stderr, "pso: %s\n", err.localizedDescription.UTF8String); return 1; }

        int rc = 0;
        if (runNocopy) rc |= bench_nocopy(dev, q, pInc, 16u << 20, itersOverride > 0 ? itersOverride : 10);
        if (run1080p)  rc |= bench_iosurface(dev, q, pCopy, 1920, 1080, itersOverride > 0 ? itersOverride : 10);
        if (run4k)     rc |= bench_iosurface(dev, q, pCopy, 3840, 2160, itersOverride > 0 ? itersOverride : 5);
        return rc;
    }
}
