// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Set 1 identity bindless heap + metal2vulkan 0.2.0 compute/render execution layer (Caminho 1).
#include "rn_vk_v2.h"
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#define V2_TEXTURES 65536u
#define V2_SAMPLERS 4000u

#define V2_DFUNCS(X) \
    X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) \
    X(CreateDescriptorPool) X(DestroyDescriptorPool) \
    X(AllocateDescriptorSets) X(UpdateDescriptorSets) \
    X(CreatePipelineLayout) X(DestroyPipelineLayout) \
    X(CreateShaderModule) X(DestroyShaderModule) \
    X(CreateComputePipelines) X(CreateGraphicsPipelines) X(DestroyPipeline) \
    X(CreateImageView) X(CreateSampler) X(DestroySampler) \
    X(CreateRenderPass) X(DestroyRenderPass) \
    X(CreateFramebuffer) X(DestroyFramebuffer) \
    X(AllocateCommandBuffers) X(FreeCommandBuffers) \
    X(BeginCommandBuffer) X(EndCommandBuffer) X(ResetCommandBuffer) \
    X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdPushConstants) \
    X(CmdDispatch) X(CmdPipelineBarrier) \
    X(CmdBeginRenderPass) X(CmdEndRenderPass) \
    X(CmdSetViewport) X(CmdSetScissor) X(CmdDraw) \
    X(CreateFence) X(DestroyFence) X(WaitForFences) X(ResetFences) \
    X(QueueSubmit)

typedef uint32_t (*fn_abi_ver)(void);
typedef rn_air_v2_device *(*fn_dev_create)(void *, void *, void *, uint32_t, char *, size_t);
typedef void (*fn_dev_destroy)(rn_air_v2_device *);
typedef int (*fn_compile_compute)(rn_air_v2_device *, const void *, size_t, const char *, const rn_air_v2_const *, uint32_t, rn_air_v2_pipeline_out *, char *, size_t);
typedef int (*fn_compile_render)(rn_air_v2_device *, const void *, size_t, const char *, const rn_air_v2_const *, uint32_t, const void *, size_t, const char *, const rn_air_v2_const *, uint32_t, const rn_air_v2_render_desc *, rn_air_v2_pipeline_out *, char *, size_t);
typedef void (*fn_pipe_free)(rn_air_v2_pipeline_out *);
typedef int (*fn_region_bytes)(const uint32_t[3], const uint32_t[3], const uint32_t[3], int, uint8_t[32]);
typedef uint64_t (*fn_tex_id)(uint32_t, uint32_t);
typedef uint64_t (*fn_samp_id)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);

struct rn_vk_v2 {
    rn_vk *vk;
    VkInstance inst;
    VkPhysicalDevice pd;
    VkDevice dev;
    VkQueue queue;
    VkCommandPool pool;
    uint32_t apiVer;
#define X(n) PFN_vk##n n;
    V2_DFUNCS(X)
#undef X
    void *airlib;
    rn_air_v2_device *airdev;
    fn_dev_create air_dev_create;
    fn_dev_destroy air_dev_destroy;
    fn_compile_compute air_compile_compute;
    fn_compile_render air_compile_render;
    fn_pipe_free air_pipe_free;
    fn_region_bytes air_region_bytes;
    fn_tex_id air_tex_id;
    fn_samp_id air_samp_id;
    VkDescriptorSetLayout empty_dsl;
    VkDescriptorSetLayout set1_dsl;
    VkDescriptorPool set1_pool;
    VkDescriptorSet set1;
    VkSampler default_plain_sampler;
    VkSampler default_cmp_sampler;
    pthread_mutex_t mu;
    pthread_mutex_t submit_mu;
    uint32_t next_img;
    uint32_t next_samp;
    VkSampler owned_samplers[V2_SAMPLERS];
    uint32_t n_owned_samplers;
    rn_vk_buffer *zero_buf;
    uint64_t zero_addr;
    rn_vk_buffer *arg_buf;
    uint64_t arg_addr;
    void *arg_map;
    VkCommandBuffer cb;
    VkFence fence;
};

struct rn_vk_v2_compute {
    rn_air_v2_pipeline_out meta;
    VkShaderModule sm;
    VkDescriptorSetLayout set0_dsl;
    VkDescriptorPool set0_pool;
    VkDescriptorSet set0;
    VkPipelineLayout pl;
    uint32_t constexpr_slots[RN_AIR_V2_MAX_PUSH_FIELDS];
    rn_vk_buffer *const_buf;
    uint64_t const_addr;
    struct { uint32_t tpt[3]; int multi; uint64_t tg_hash; VkPipeline pipe; } variants[32];
    uint32_t nvariants;
};

struct rn_vk_v2_render {
    rn_air_v2_pipeline_out meta;
    VkShaderModule vs_sm, fs_sm;
    VkDescriptorSetLayout set0_dsl;
    VkDescriptorPool set0_pool;
    VkDescriptorSet set0;
    VkPipelineLayout pl;
    VkRenderPass rp;
    VkPipeline pipe;
    uint32_t constexpr_slots[RN_AIR_V2_MAX_PUSH_FIELDS];
    rn_vk_buffer *vs_const_buf, *fs_const_buf;
    uint64_t vs_const_addr, fs_const_addr;
    uint32_t color_vk_fmt;
};

static void seterr(char *err, size_t n, const char *msg) {
    if (err && n) snprintf(err, n, "%s", msg);
}

static VkSampler make_sampler_from_v2(rn_vk_v2 *v2, const rn_air_v2_sampler_desc *sd) {
    VkSamplerCreateInfo si = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = (VkFilter)sd->mag_filter,
        .minFilter = (VkFilter)sd->min_filter,
        .mipmapMode = (VkSamplerMipmapMode)sd->mipmap_mode,
        .addressModeU = (VkSamplerAddressMode)sd->address_u,
        .addressModeV = (VkSamplerAddressMode)sd->address_v,
        .addressModeW = (VkSamplerAddressMode)sd->address_w,
        .mipLodBias = sd->mip_lod_bias,
        .anisotropyEnable = sd->aniso_enable ? VK_TRUE : VK_FALSE,
        .maxAnisotropy = sd->max_anisotropy,
        .compareEnable = sd->compare_enable ? VK_TRUE : VK_FALSE,
        .compareOp = (VkCompareOp)sd->compare_op,
        .minLod = sd->min_lod,
        .maxLod = sd->max_lod,
        .borderColor = (VkBorderColor)sd->border_color,
        .unnormalizedCoordinates = VK_FALSE,
    };
    VkSampler s = VK_NULL_HANDLE;
    if (v2->CreateSampler(v2->dev, &si, NULL, &s) != VK_SUCCESS) return VK_NULL_HANDLE;
    return s;
}

static uint32_t place_sampler_in_set1(rn_vk_v2 *v2, VkSampler plain, VkSampler cmp, VkSampler integer) {
    pthread_mutex_lock(&v2->mu);
    if (v2->next_samp >= V2_SAMPLERS) { pthread_mutex_unlock(&v2->mu); return 0; }
    uint32_t slot = v2->next_samp++;
    VkDescriptorImageInfo ii[3] = {
        {.sampler = plain ? plain : v2->default_plain_sampler},
        {.sampler = cmp ? cmp : v2->default_cmp_sampler},
        {.sampler = integer ? integer : (plain ? plain : v2->default_plain_sampler)},
    };
    VkWriteDescriptorSet w[3];
    for (int i = 0; i < 3; i++) {
        w[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = v2->set1,
            .dstBinding = 2u + (uint32_t)i,
            .dstArrayElement = slot,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
            .pImageInfo = &ii[i],
        };
    }
    v2->UpdateDescriptorSets(v2->dev, 3, w, 0, NULL);
    pthread_mutex_unlock(&v2->mu);
    return slot;
}

static int init_set1(rn_vk_v2 *v2, char *err, size_t errlen) {
    VkDescriptorSetLayoutCreateInfo edci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    if (v2->CreateDescriptorSetLayout(v2->dev, &edci, NULL, &v2->empty_dsl) != VK_SUCCESS) {
        seterr(err, errlen, "CreateDescriptorSetLayout(empty) failed");
        return 0;
    }
    const VkDescriptorBindingFlags bflag =
        VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
        VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
        VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
    VkDescriptorBindingFlags flags[7] = {bflag, bflag, bflag, bflag, bflag, bflag, bflag};
    VkDescriptorSetLayoutBinding b[7] = {
        {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,        V2_TEXTURES, VK_SHADER_STAGE_ALL, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,        V2_TEXTURES, VK_SHADER_STAGE_ALL, NULL},
        {2, VK_DESCRIPTOR_TYPE_SAMPLER,              V2_SAMPLERS, VK_SHADER_STAGE_ALL, NULL},
        {3, VK_DESCRIPTOR_TYPE_SAMPLER,              V2_SAMPLERS, VK_SHADER_STAGE_ALL, NULL},
        {4, VK_DESCRIPTOR_TYPE_SAMPLER,              V2_SAMPLERS, VK_SHADER_STAGE_ALL, NULL},
        {5, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, V2_TEXTURES, VK_SHADER_STAGE_ALL, NULL},
        {6, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, V2_TEXTURES, VK_SHADER_STAGE_ALL, NULL},
    };
    VkDescriptorSetLayoutBindingFlagsCreateInfo bf = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .bindingCount = 7,
        .pBindingFlags = flags,
    };
    VkDescriptorSetLayoutCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = &bf,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
        .bindingCount = 7,
        .pBindings = b,
    };
    if (v2->CreateDescriptorSetLayout(v2->dev, &dci, NULL, &v2->set1_dsl) != VK_SUCCESS) {
        seterr(err, errlen, "CreateDescriptorSetLayout(set1) failed");
        return 0;
    }
    VkDescriptorPoolSize ps[5] = {
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,        V2_TEXTURES},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,        V2_TEXTURES},
        {VK_DESCRIPTOR_TYPE_SAMPLER,              V2_SAMPLERS * 3u},
        {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, V2_TEXTURES},
        {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, V2_TEXTURES},
    };
    VkDescriptorPoolCreateInfo dpi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT,
        .maxSets = 1,
        .poolSizeCount = 5,
        .pPoolSizes = ps,
    };
    if (v2->CreateDescriptorPool(v2->dev, &dpi, NULL, &v2->set1_pool) != VK_SUCCESS) {
        seterr(err, errlen, "CreateDescriptorPool(set1) failed");
        return 0;
    }
    VkDescriptorSetAllocateInfo dsai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = v2->set1_pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &v2->set1_dsl,
    };
    if (v2->AllocateDescriptorSets(v2->dev, &dsai, &v2->set1) != VK_SUCCESS) {
        seterr(err, errlen, "AllocateDescriptorSets(set1) failed");
        return 0;
    }
    VkSamplerCreateInfo sp = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST,
        .minFilter = VK_FILTER_NEAREST,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .maxLod = VK_LOD_CLAMP_NONE,
    };
    if (v2->CreateSampler(v2->dev, &sp, NULL, &v2->default_plain_sampler) != VK_SUCCESS) {
        seterr(err, errlen, "CreateSampler(default plain) failed");
        return 0;
    }
    sp.compareEnable = VK_TRUE;
    sp.compareOp = VK_COMPARE_OP_NEVER;
    if (v2->CreateSampler(v2->dev, &sp, NULL, &v2->default_cmp_sampler) != VK_SUCCESS) {
        seterr(err, errlen, "CreateSampler(default cmp) failed");
        return 0;
    }
    VkDescriptorImageInfo null_img = {.imageView = VK_NULL_HANDLE, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
    VkBufferView null_bv = VK_NULL_HANDLE;
    VkDescriptorImageInfo s0[3] = {
        {.sampler = v2->default_plain_sampler},
        {.sampler = v2->default_cmp_sampler},
        {.sampler = v2->default_plain_sampler},
    };
    VkWriteDescriptorSet w[7] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = v2->set1, .dstBinding = 0, .dstArrayElement = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &null_img},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = v2->set1, .dstBinding = 1, .dstArrayElement = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &null_img},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = v2->set1, .dstBinding = 2, .dstArrayElement = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &s0[0]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = v2->set1, .dstBinding = 3, .dstArrayElement = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &s0[1]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = v2->set1, .dstBinding = 4, .dstArrayElement = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &s0[2]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = v2->set1, .dstBinding = 5, .dstArrayElement = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, .pTexelBufferView = &null_bv},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = v2->set1, .dstBinding = 6, .dstArrayElement = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, .pTexelBufferView = &null_bv},
    };
    v2->UpdateDescriptorSets(v2->dev, 7, w, 0, NULL);
    v2->next_img = 1;
    v2->next_samp = 1;
    return 1;
}

rn_vk_v2 *rn_vk_v2_create(rn_vk *vk, const char *v2_dylib_path, char *err, size_t errlen) {
    if (!vk) { seterr(err, errlen, "null rn_vk"); return NULL; }
    rn_vk_raw_handles h;
    rn_vk_get_raw_handles(vk, &h);
    if (!h.device || !h.instance || !h.physical_device || !h.gipa) {
        seterr(err, errlen, "rn_vk has no Vulkan device handles");
        return NULL;
    }
    if (!h.has_set1_v2) {
        seterr(err, errlen, "rn_vk was not opened with RN_AIR_V2=1 (Vulkan 1.3 + robustness2)");
        return NULL;
    }
    rn_vk_v2 *v2 = calloc(1, sizeof(*v2));
    if (!v2) return NULL;
    v2->vk = vk;
    v2->inst = (VkInstance)h.instance;
    v2->pd = (VkPhysicalDevice)h.physical_device;
    v2->dev = (VkDevice)h.device;
    v2->queue = (VkQueue)h.queue;
    v2->pool = (VkCommandPool)h.cmd_pool;
    v2->apiVer = h.api_version;
    pthread_mutex_init(&v2->mu, NULL);
    pthread_mutex_init(&v2->submit_mu, NULL);

    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)h.gipa;
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(v2->inst, "vkGetDeviceProcAddr");
    if (!gdpa) { seterr(err, errlen, "no vkGetDeviceProcAddr"); goto fail; }
#define X(n) v2->n = (PFN_vk##n)gdpa(v2->dev, "vk" #n);
    V2_DFUNCS(X)
#undef X

    char path[1024];
    if (v2_dylib_path && v2_dylib_path[0]) {
        snprintf(path, sizeof(path), "%s", v2_dylib_path);
    } else {
        snprintf(path, sizeof(path), "%s/librn_air2spirv_v2.dylib", rn_vk_dir());
    }
    v2->airlib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!v2->airlib) {
        if (err && errlen) snprintf(err, errlen, "dlopen(%s): %s", path, dlerror());
        goto fail;
    }
    fn_abi_ver abi = (fn_abi_ver)dlsym(v2->airlib, "rn_air_v2_abi_version");
    if (!abi || abi() != RN_AIR_V2_ABI_VERSION) {
        seterr(err, errlen, "librn_air2spirv_v2 ABI mismatch");
        goto fail;
    }
    v2->air_dev_create      = (fn_dev_create)dlsym(v2->airlib, "rn_air_v2_device_create");
    v2->air_dev_destroy     = (fn_dev_destroy)dlsym(v2->airlib, "rn_air_v2_device_destroy");
    v2->air_compile_compute = (fn_compile_compute)dlsym(v2->airlib, "rn_air_v2_compile_compute");
    v2->air_compile_render  = (fn_compile_render)dlsym(v2->airlib, "rn_air_v2_compile_render");
    v2->air_pipe_free       = (fn_pipe_free)dlsym(v2->airlib, "rn_air_v2_pipeline_free");
    v2->air_region_bytes    = (fn_region_bytes)dlsym(v2->airlib, "rn_air_v2_region_bytes");
    v2->air_tex_id          = (fn_tex_id)dlsym(v2->airlib, "rn_air_v2_texture_resource_id");
    v2->air_samp_id         = (fn_samp_id)dlsym(v2->airlib, "rn_air_v2_sampler_resource_id");
    if (!v2->air_dev_create || !v2->air_compile_compute || !v2->air_compile_render || !v2->air_region_bytes) {
        seterr(err, errlen, "missing symbols in librn_air2spirv_v2.dylib");
        goto fail;
    }

    v2->airdev = v2->air_dev_create(h.instance, h.physical_device, h.gipa, h.api_version, err, errlen);
    if (!v2->airdev) goto fail;

    if (!init_set1(v2, err, errlen)) goto fail;

    v2->zero_buf = rn_vk_buffer_create(vk, 256);
    v2->arg_buf  = rn_vk_buffer_create(vk, 65536);
    if (!v2->zero_buf || !v2->arg_buf) { seterr(err, errlen, "failed to allocate zero/arg buffers"); goto fail; }
    memset(rn_vk_buffer_contents(v2->zero_buf), 0, 256);
    v2->arg_map = rn_vk_buffer_contents(v2->arg_buf);
    memset(v2->arg_map, 0, 65536);
    v2->zero_addr = rn_vk_buffer_address(v2->vk, v2->zero_buf);
    v2->arg_addr = rn_vk_buffer_address(v2->vk, v2->arg_buf);

    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = v2->pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    if (v2->AllocateCommandBuffers(v2->dev, &cbai, &v2->cb) != VK_SUCCESS) {
        seterr(err, errlen, "AllocateCommandBuffers failed");
        goto fail;
    }
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (v2->CreateFence(v2->dev, &fci, NULL, &v2->fence) != VK_SUCCESS) {
        seterr(err, errlen, "CreateFence failed");
        goto fail;
    }
    return v2;

fail:
    rn_vk_v2_destroy(v2);
    return NULL;
}

void rn_vk_v2_destroy(rn_vk_v2 *v2) {
    if (!v2) return;
    if (v2->fence) v2->DestroyFence(v2->dev, v2->fence, NULL);
    if (v2->cb) v2->FreeCommandBuffers(v2->dev, v2->pool, 1, &v2->cb);
    if (v2->zero_buf) rn_vk_buffer_destroy(v2->vk, v2->zero_buf);
    if (v2->arg_buf) rn_vk_buffer_destroy(v2->vk, v2->arg_buf);
    for (uint32_t i = 0; i < v2->n_owned_samplers; i++) {
        if (v2->owned_samplers[i]) v2->DestroySampler(v2->dev, v2->owned_samplers[i], NULL);
    }
    if (v2->default_plain_sampler) v2->DestroySampler(v2->dev, v2->default_plain_sampler, NULL);
    if (v2->default_cmp_sampler) v2->DestroySampler(v2->dev, v2->default_cmp_sampler, NULL);
    if (v2->set1_pool) v2->DestroyDescriptorPool(v2->dev, v2->set1_pool, NULL);
    if (v2->set1_dsl) v2->DestroyDescriptorSetLayout(v2->dev, v2->set1_dsl, NULL);
    if (v2->empty_dsl) v2->DestroyDescriptorSetLayout(v2->dev, v2->empty_dsl, NULL);
    if (v2->airdev && v2->air_dev_destroy) v2->air_dev_destroy(v2->airdev);
    if (v2->airlib) dlclose(v2->airlib);
    pthread_mutex_destroy(&v2->submit_mu);
    pthread_mutex_destroy(&v2->mu);
    free(v2);
}

uint64_t rn_vk_v2_register_image(rn_vk_v2 *v2, rn_vk_image *im, uint32_t mtl_pixel_format) {
    if (!v2 || !im) return 0;
    void *raw_img = NULL, *raw_view = NULL;
    uint32_t vk_fmt = 0, lv = 1;
    int storage = 0;
    if (!rn_vk_image_get_raw(im, &raw_img, &raw_view, &vk_fmt, NULL, NULL, &lv, &storage)) return 0;
    VkImageView storage_view = storage ? (VkImageView)raw_view : VK_NULL_HANDLE;
    if (!storage && (vk_fmt == VK_FORMAT_R8G8B8A8_SRGB || vk_fmt == VK_FORMAT_B8G8R8A8_SRGB)) {
        VkImageViewCreateInfo vci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = (VkImage)raw_img,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = (vk_fmt == VK_FORMAT_R8G8B8A8_SRGB) ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_B8G8R8A8_UNORM,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, lv ? lv : 1u, 0, 1},
        };
        if (v2->CreateImageView(v2->dev, &vci, NULL, &storage_view) != VK_SUCCESS) storage_view = VK_NULL_HANDLE;
    }
    pthread_mutex_lock(&v2->mu);
    if (v2->next_img >= V2_TEXTURES) { pthread_mutex_unlock(&v2->mu); return 0; }
    uint32_t slot = v2->next_img++;
    VkDescriptorImageInfo ii = {.imageView = (VkImageView)raw_view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo sii = {.imageView = storage_view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w[2] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = v2->set1, .dstBinding = 0, .dstArrayElement = slot, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &ii},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = v2->set1, .dstBinding = 1, .dstArrayElement = slot, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &sii},
    };
    v2->UpdateDescriptorSets(v2->dev, 2, w, 0, NULL);
    pthread_mutex_unlock(&v2->mu);
    return v2->air_tex_id(slot, mtl_pixel_format);
}

static VkSamplerAddressMode map_rn_addr(unsigned a) {
    switch (a) {
    case 0: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case 1: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case 2: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 3: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}

static uint32_t map_rn_addr_to_mtl(unsigned a) {
    switch (a) {
    case 0: return 4;
    case 1: return 0;
    case 2: return 2;
    case 3: return 3;
    case 4: return 5;
    default: return 0;
    }
}

uint64_t rn_vk_v2_register_sampler(rn_vk_v2 *v2, const rn_vk_sampler_desc *d) {
    if (!v2 || !d) return 0;
    VkSamplerCreateInfo si = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = d->mag_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .minFilter = d->min_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .mipmapMode = d->mip_filter == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = map_rn_addr(d->address[0]),
        .addressModeV = map_rn_addr(d->address[1]),
        .addressModeW = map_rn_addr(d->address[2]),
        .maxAnisotropy = 1.0f,
        .anisotropyEnable = VK_FALSE,
        .minLod = d->lod_min,
        .maxLod = d->mip_filter == 0 ? 0.0f : (d->lod_max > 0 ? d->lod_max : VK_LOD_CLAMP_NONE),
        .borderColor = d->border == 2 ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : d->border == 1 ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK,
        .unnormalizedCoordinates = VK_FALSE,
    };
    VkSampler plain = VK_NULL_HANDLE, cmp = VK_NULL_HANDLE;
    if (v2->CreateSampler(v2->dev, &si, NULL, &plain) != VK_SUCCESS) return 0;
    (void)cmp;
    uint32_t slot = place_sampler_in_set1(v2, plain, cmp, plain);
    if (!slot) {
        v2->DestroySampler(v2->dev, plain, NULL);
        if (cmp) v2->DestroySampler(v2->dev, cmp, NULL);
        return 0;
    }
    pthread_mutex_lock(&v2->mu);
    if (v2->n_owned_samplers < V2_SAMPLERS) v2->owned_samplers[v2->n_owned_samplers++] = plain;
    if (cmp && v2->n_owned_samplers < V2_SAMPLERS) v2->owned_samplers[v2->n_owned_samplers++] = cmp;
    pthread_mutex_unlock(&v2->mu);
    return v2->air_samp_id(
        slot,
        d->min_filter ? 1u : 0u,
        d->mag_filter ? 1u : 0u,
        d->mip_filter,
        map_rn_addr_to_mtl(d->address[0]),
        map_rn_addr_to_mtl(d->address[1]),
        map_rn_addr_to_mtl(d->address[2]),
        d->pixel_coords ? 1u : 0u,
        d->border,
        0u,
        1u);
}

static int build_set0_and_layout(rn_vk_v2 *v2, const rn_air_v2_pipeline_out *m,
                                 VkDescriptorSetLayout *out_dsl, VkDescriptorPool *out_pool,
                                 VkDescriptorSet *out_ds, VkPipelineLayout *out_pl,
                                 uint32_t constexpr_slots[RN_AIR_V2_MAX_PUSH_FIELDS],
                                 char *err, size_t errlen) {
    *out_dsl = VK_NULL_HANDLE;
    *out_pool = VK_NULL_HANDLE;
    *out_ds = VK_NULL_HANDLE;
    *out_pl = VK_NULL_HANDLE;

    if (getenv("RN_V2_DEBUG")) {
        fprintf(stderr, "[v2] npush=%u nset0=%u uses_set1=%d nranges=%u\n", m->npush_fields, m->nset0, m->uses_set1, m->npush_ranges);
        for (uint32_t i = 0; i < m->npush_fields; i++) {
            const rn_air_v2_push_field *pf = &m->push_fields[i];
            fprintf(stderr, "  pf[%u]: kind=%u stage=%u loc_arg=%u off=%u sz=%u slot=(st=%u cls=%u idx=%u) cs_valid=%u arr=%u addr=%u,%u,%u filt=%u,%u\n",
                    i, pf->kind, pf->stage, pf->loc_is_argtable, pf->offset, pf->size,
                    pf->slot_stage, pf->slot_class, pf->slot_index,
                    pf->constexpr_sampler.valid, pf->constexpr_sampler.sampler_array,
                    pf->constexpr_sampler.address_u, pf->constexpr_sampler.address_v, pf->constexpr_sampler.address_w,
                    pf->constexpr_sampler.min_filter, pf->constexpr_sampler.mag_filter);
        }
    }
    for (uint32_t i = 0; i < m->npush_fields; i++) {
        const rn_air_v2_push_field *pf = &m->push_fields[i];
        if (pf->kind == RN_AIR_V2_PF_CONSTEXPR_SAMPLER && pf->constexpr_sampler.valid) {
            VkSampler s = make_sampler_from_v2(v2, &pf->constexpr_sampler);
            if (!s) { seterr(err, errlen, "failed to create constexpr VkSampler"); return 0; }
            uint32_t arr = pf->constexpr_sampler.sampler_array;
            uint32_t slot = place_sampler_in_set1(v2, arr == 0 ? s : NULL, arr == 1 ? s : NULL, arr == 2 ? s : NULL);
            if (!slot) { v2->DestroySampler(v2->dev, s, NULL); seterr(err, errlen, "Set 1 sampler slots exhausted"); return 0; }
            pthread_mutex_lock(&v2->mu);
            if (v2->n_owned_samplers < V2_SAMPLERS) v2->owned_samplers[v2->n_owned_samplers++] = s;
            pthread_mutex_unlock(&v2->mu);
            constexpr_slots[i] = slot;
        }
    }

    if (m->nset0 > 0) {
        VkDescriptorSetLayoutBinding bs[RN_AIR_V2_MAX_SET0_BINDINGS];
        for (uint32_t i = 0; i < m->nset0; i++) {
            bs[i] = (VkDescriptorSetLayoutBinding){
                .binding = m->set0[i].binding,
                .descriptorType = (VkDescriptorType)m->set0[i].descriptor_type,
                .descriptorCount = 1,
                .stageFlags = (VkShaderStageFlags)m->set0[i].stage_flags,
            };
        }
        VkDescriptorSetLayoutCreateInfo dci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = m->nset0,
            .pBindings = bs,
        };
        if (v2->CreateDescriptorSetLayout(v2->dev, &dci, NULL, out_dsl) != VK_SUCCESS) {
            seterr(err, errlen, "CreateDescriptorSetLayout(set0) failed");
            return 0;
        }
        VkDescriptorPoolSize ps[2] = {
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, m->nset0},
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, m->nset0},
        };
        VkDescriptorPoolCreateInfo dpi = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .maxSets = 1,
            .poolSizeCount = 2,
            .pPoolSizes = ps,
        };
        if (v2->CreateDescriptorPool(v2->dev, &dpi, NULL, out_pool) != VK_SUCCESS) {
            seterr(err, errlen, "CreateDescriptorPool(set0) failed");
            return 0;
        }
        VkDescriptorSetAllocateInfo dsai = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = *out_pool,
            .descriptorSetCount = 1,
            .pSetLayouts = out_dsl,
        };
        if (v2->AllocateDescriptorSets(v2->dev, &dsai, out_ds) != VK_SUCCESS) {
            seterr(err, errlen, "AllocateDescriptorSets(set0) failed");
            return 0;
        }
    }

    VkDescriptorSetLayout sets[2] = {
        m->nset0 > 0 ? *out_dsl : v2->empty_dsl,
        v2->set1_dsl,
    };
    uint32_t nsets = m->uses_set1 ? 2u : (m->nset0 > 0 ? 1u : 0u);
    VkPushConstantRange prs[RN_AIR_V2_MAX_PUSH_RANGES];
    for (uint32_t i = 0; i < m->npush_ranges; i++) {
        prs[i] = (VkPushConstantRange){
            .stageFlags = (VkShaderStageFlags)m->push_ranges[i].stage_flags,
            .offset = m->push_ranges[i].offset,
            .size = m->push_ranges[i].size,
        };
    }
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = nsets,
        .pSetLayouts = nsets ? sets : NULL,
        .pushConstantRangeCount = m->npush_ranges,
        .pPushConstantRanges = m->npush_ranges ? prs : NULL,
    };
    if (v2->CreatePipelineLayout(v2->dev, &plci, NULL, out_pl) != VK_SUCCESS) {
        seterr(err, errlen, "CreatePipelineLayout failed");
        return 0;
    }
    return 1;
}

static void write_push_fields(
    rn_vk_v2 *v2,
    const rn_air_v2_pipeline_out *m,
    const uint32_t constexpr_slots[RN_AIR_V2_MAX_PUSH_FIELDS],
    const rn_vk_v2_bindings *bind_by_stage[3],
    const uint64_t const_addr_by_stage[3],
    const uint8_t region32[32],
    uint8_t push_buf[256],
    uint32_t *out_arg_used)
{
    memset(push_buf, 0, 256);
    uint64_t arg_stage_addr[3] = {0, 0, 0};
    uint8_t *arg_stage_ptr[3] = {NULL, NULL, NULL};
    uint32_t arg_off = 0;
    const rn_air_v2_stage_out *st_out[3] = {&m->vertex, &m->fragment, &m->compute};
    for (int st = 0; st < 3; st++) {
        uint32_t sz = st_out[st]->argument_table_size;
        if (sz > 0) {
            arg_off = (arg_off + 15u) & ~15u;
            arg_stage_addr[st] = v2->arg_addr + arg_off;
            arg_stage_ptr[st] = (uint8_t *)v2->arg_map + arg_off;
            memset(arg_stage_ptr[st], 0, sz);
            arg_off += sz;
        }
    }
    if (out_arg_used) *out_arg_used = arg_off;

    for (uint32_t i = 0; i < m->npush_fields; i++) {
        const rn_air_v2_push_field *pf = &m->push_fields[i];
        uint8_t *dst = NULL;
        if (pf->loc_is_argtable) {
            if (pf->stage < 3 && arg_stage_ptr[pf->stage]) dst = arg_stage_ptr[pf->stage] + pf->offset;
        } else if (pf->offset + pf->size <= 256) {
            dst = push_buf + pf->offset;
        }
        if (!dst) continue;
        const rn_vk_v2_bindings *b = (pf->slot_stage < 3) ? bind_by_stage[pf->slot_stage] : NULL;
        switch (pf->kind) {
        case RN_AIR_V2_PF_ARG_TABLE_ADDR: {
            uint64_t a = (pf->stage < 3) ? arg_stage_addr[pf->stage] : 0;
            memcpy(dst, &a, 8);
            break;
        }
        case RN_AIR_V2_PF_DISPATCH_REGION:
            if (region32 && pf->size >= 32) memcpy(dst, region32, 32);
            break;
        case RN_AIR_V2_PF_ZERO_ADDRESS:
            memcpy(dst, &v2->zero_addr, 8);
            break;
        case RN_AIR_V2_PF_CONSTANT_DATA_ADDR: {
            uint64_t a = (pf->stage < 3) ? const_addr_by_stage[pf->stage] : 0;
            memcpy(dst, &a, 8);
            break;
        }
        case RN_AIR_V2_PF_SLOT_GUEST_BASE: {
            uint64_t val = 0;
            if (pf->slot_class == RN_AIR_V2_SLOT_BUFFER) {
                uint64_t addr = v2->zero_addr;
                if (b && pf->slot_index < 31 && b->buffers[pf->slot_index]) {
                    uint64_t ba = 0;
                    ba = rn_vk_buffer_address(v2->vk, b->buffers[pf->slot_index]);
                    addr = ba + b->buffer_offsets[pf->slot_index];
                }
                val = addr - (1ULL << 31);
            } else if (pf->slot_class == RN_AIR_V2_SLOT_TEXTURE) {
                if (b && pf->slot_index < 32) val = b->texture_ids[pf->slot_index];
            } else if (pf->slot_class == RN_AIR_V2_SLOT_SAMPLER) {
                if (b && pf->slot_index < 16) val = b->sampler_ids[pf->slot_index];
            }
            memcpy(dst, &val, 8);
            break;
        }
        case RN_AIR_V2_PF_SLOT_BOUNDS: {
            uint32_t w[2] = {0, 0};
            if (b && pf->slot_index < 31 && b->buffers[pf->slot_index]) {
                size_t sz = 0;
                rn_vk_buffer_get_raw(b->buffers[pf->slot_index], NULL, &sz, NULL);
                w[0] = (uint32_t)b->buffer_offsets[pf->slot_index];
                w[1] = (uint32_t)sz;
            }
            memcpy(dst, w, 8);
            break;
        }
        case RN_AIR_V2_PF_SLOT_BIND_OFFSET: {
            uint32_t off = (b && pf->slot_index < 31) ? (uint32_t)b->buffer_offsets[pf->slot_index] : 0;
            memcpy(dst, &off, 4);
            break;
        }
        case RN_AIR_V2_PF_CONSTEXPR_SAMPLER: {
            uint32_t sidx = constexpr_slots[i];
            memcpy(dst, &sidx, 4);
            break;
        }
        case RN_AIR_V2_PF_TEXTURE_LEVELS: {
            uint32_t lv = 1;
            if (b && pf->slot_index < 32 && b->textures[pf->slot_index])
                rn_vk_image_get_raw(b->textures[pf->slot_index], NULL, NULL, NULL, NULL, NULL, &lv, NULL);
            memcpy(dst, &lv, 4);
            break;
        }
        case RN_AIR_V2_PF_TEXTURE_LEVEL_BASE: {
            uint32_t base_slot = 0;
            if (b && pf->slot_index < 32 && b->texture_ids[pf->slot_index])
                base_slot = (uint32_t)(b->texture_ids[pf->slot_index] & 0xFFFFFFFFULL);
            memcpy(dst, &base_slot, 4);
            break;
        }
        case RN_AIR_V2_PF_TEXTURE_SIZE: {
            uint32_t packed = 0;
            if (b && pf->slot_index < 32 && b->textures[pf->slot_index]) {
                uint32_t tw = 0, th = 0;
                if (rn_vk_image_get_raw(b->textures[pf->slot_index], NULL, NULL, NULL, &tw, &th, NULL, NULL))
                    packed = (tw & 0xFFFFu) | ((th & 0xFFFFu) << 16);
            }
            memcpy(dst, &packed, 4);
            break;
        }
        case RN_AIR_V2_PF_VIEWPORT_COUNT:
        case RN_AIR_V2_PF_RT_ARRAY_LEN: {
            uint32_t one = 1;
            memcpy(dst, &one, 4);
            break;
        }
        case RN_AIR_V2_PF_TAIL_WORD: {
            uint32_t z = 0;
            memcpy(dst, &z, 4);
            break;
        }
        default:
            break;
        }
    }
}

static void update_set0_buffers(rn_vk_v2 *v2, const rn_air_v2_pipeline_out *m, VkDescriptorSet ds, const rn_vk_v2_bindings *bind_by_stage[3]) {
    if (!m->nset0 || !ds) return;
    VkDescriptorBufferInfo bi[RN_AIR_V2_MAX_SET0_BINDINGS];
    VkWriteDescriptorSet w[RN_AIR_V2_MAX_SET0_BINDINGS];
    void *zbuf = NULL;
    rn_vk_buffer_get_raw(v2->zero_buf, &zbuf, NULL, NULL);
    for (uint32_t i = 0; i < m->nset0; i++) {
        const rn_air_v2_set0_binding *sb = &m->set0[i];
        const rn_vk_v2_bindings *b = (sb->stage < 3) ? bind_by_stage[sb->stage] : NULL;
        void *buf = zbuf;
        size_t sz = 256;
        uint64_t off = 0;
        if (b && sb->slot_index < 31 && b->buffers[sb->slot_index]) {
            rn_vk_buffer_get_raw(b->buffers[sb->slot_index], &buf, &sz, NULL);
            if (sb->descriptor_type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
                off = b->buffer_offsets[sb->slot_index];
                sz = (sz > off) ? ((sz - off + 3u) & ~3u) : 4u;
            }
        }
        bi[i] = (VkDescriptorBufferInfo){.buffer = (VkBuffer)buf, .offset = off, .range = sz};
        w[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = ds,
            .dstBinding = sb->binding,
            .descriptorCount = 1,
            .descriptorType = (VkDescriptorType)sb->descriptor_type,
            .pBufferInfo = &bi[i],
        };
    }
    v2->UpdateDescriptorSets(v2->dev, m->nset0, w, 0, NULL);
}

rn_vk_v2_compute *rn_vk_v2_compute_create(
    rn_vk_v2 *v2,
    const void *air_bytes, size_t air_len,
    const char *entry,
    const rn_air_v2_const *consts, uint32_t nconsts,
    uint64_t *out_compile_us,
    char *err, size_t errlen)
{
    if (!v2) { seterr(err, errlen, "null rn_vk_v2"); return NULL; }
    rn_vk_v2_compute *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    if (v2->air_compile_compute(v2->airdev, air_bytes, air_len, entry, consts, nconsts, &c->meta, err, errlen) != 0) {
        free(c);
        return NULL;
    }
    if (out_compile_us) *out_compile_us = c->meta.compile_time_us;
    if (!build_set0_and_layout(v2, &c->meta, &c->set0_dsl, &c->set0_pool, &c->set0, &c->pl, c->constexpr_slots, err, errlen)) {
        rn_vk_v2_compute_destroy(v2, c);
        return NULL;
    }
    VkShaderModuleCreateInfo smci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = c->meta.compute.spirv_bytes,
        .pCode = c->meta.compute.spirv,
    };
    if (v2->CreateShaderModule(v2->dev, &smci, NULL, &c->sm) != VK_SUCCESS) {
        seterr(err, errlen, "CreateShaderModule(compute) failed");
        rn_vk_v2_compute_destroy(v2, c);
        return NULL;
    }
    if (c->meta.compute.constant_data && c->meta.compute.constant_data_bytes > 0) {
        c->const_buf = rn_vk_buffer_create(v2->vk, c->meta.compute.constant_data_bytes);
        if (c->const_buf) {
            memcpy(rn_vk_buffer_contents(c->const_buf), c->meta.compute.constant_data, c->meta.compute.constant_data_bytes);
            c->const_addr = rn_vk_buffer_address(v2->vk, c->const_buf);
        }
    }
    return c;
}

void rn_vk_v2_compute_destroy(rn_vk_v2 *v2, rn_vk_v2_compute *c) {
    if (!v2 || !c) return;
    for (uint32_t i = 0; i < c->nvariants; i++) {
        if (c->variants[i].pipe) v2->DestroyPipeline(v2->dev, c->variants[i].pipe, NULL);
    }
    if (c->const_buf) rn_vk_buffer_destroy(v2->vk, c->const_buf);
    if (c->sm) v2->DestroyShaderModule(v2->dev, c->sm, NULL);
    if (c->pl) v2->DestroyPipelineLayout(v2->dev, c->pl, NULL);
    if (c->set0_pool) v2->DestroyDescriptorPool(v2->dev, c->set0_pool, NULL);
    if (c->set0_dsl) v2->DestroyDescriptorSetLayout(v2->dev, c->set0_dsl, NULL);
    v2->air_pipe_free(&c->meta);
    free(c);
}

static VkPipeline get_compute_variant(rn_vk_v2 *v2, rn_vk_v2_compute *c, const uint32_t tpt[3], int multi, const uint32_t *tg_lengths, uint32_t ntg_lengths, char *err, size_t errlen) {
    uint64_t tg_hash = 14695981039346656037ULL;
    for (uint32_t i = 0; i < c->meta.compute.nspec; i++) {
        const rn_air_v2_spec_entry *se = &c->meta.compute.specs[i];
        if (se->kind == RN_AIR_V2_SPEC_TG_LENGTH) {
            uint32_t len = (tg_lengths && se->index < ntg_lengths && tg_lengths[se->index]) ? tg_lengths[se->index] : (uint32_t)se->default_val;
            tg_hash = (tg_hash ^ ((uint64_t)se->index << 32 | len)) * 1099511628211ULL;
        }
    }
    pthread_mutex_lock(&v2->mu);
    for (uint32_t i = 0; i < c->nvariants; i++) {
        if (c->variants[i].tpt[0] == tpt[0] && c->variants[i].tpt[1] == tpt[1] &&
            c->variants[i].tpt[2] == tpt[2] && c->variants[i].multi == multi &&
            c->variants[i].tg_hash == tg_hash) {
            VkPipeline hit = c->variants[i].pipe;
            pthread_mutex_unlock(&v2->mu);
            return hit;
        }
    }
    pthread_mutex_unlock(&v2->mu);
    VkSpecializationMapEntry entries[RN_AIR_V2_MAX_SPEC_ENTRIES];
    uint32_t vals[RN_AIR_V2_MAX_SPEC_ENTRIES];
    uint32_t n = c->meta.compute.nspec;
    uint32_t flat = tpt[0] * tpt[1] * tpt[2];
    for (uint32_t i = 0; i < n; i++) {
        const rn_air_v2_spec_entry *se = &c->meta.compute.specs[i];
        entries[i] = (VkSpecializationMapEntry){.constantID = se->spec_id, .offset = i * 4u, .size = 4u};
        uint32_t v = (uint32_t)se->default_val;
        switch (se->kind) {
        case RN_AIR_V2_SPEC_LOCAL_SIZE_X:    v = tpt[0]; break;
        case RN_AIR_V2_SPEC_LOCAL_SIZE_Y:    v = tpt[1]; break;
        case RN_AIR_V2_SPEC_LOCAL_SIZE_Z:    v = tpt[2]; break;
        case RN_AIR_V2_SPEC_FLAT_LOCAL_SIZE: v = flat; break;
        case RN_AIR_V2_SPEC_MULTI_REGION:    v = multi ? 1u : 0u; break;
        case RN_AIR_V2_SPEC_TG_LENGTH:
            if (tg_lengths && se->index < ntg_lengths && tg_lengths[se->index]) v = tg_lengths[se->index];
            break;
        case RN_AIR_V2_SPEC_DEEP_TG:         v = 0u; break;
        case RN_AIR_V2_SPEC_WG_SIZE_X:       v = tpt[0]; break;
        case RN_AIR_V2_SPEC_WG_SIZE_Y:       v = tpt[1]; break;
        case RN_AIR_V2_SPEC_WG_SIZE_Z:       v = tpt[2]; break;
        default: break;
        }
        vals[i] = v;
    }
    VkSpecializationInfo si = {
        .mapEntryCount = n,
        .pMapEntries = n ? entries : NULL,
        .dataSize = n * 4u,
        .pData = n ? vals : NULL,
    };
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo rss = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
        .requiredSubgroupSize = c->meta.compute.required_subgroup_size,
    };
    VkPipelineShaderStageCreateInfo stage = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .pNext = c->meta.compute.required_subgroup_size ? &rss : NULL,
        .flags = (VkPipelineShaderStageCreateFlags)c->meta.compute.stage_flags,
        .stage = VK_SHADER_STAGE_COMPUTE_BIT,
        .module = c->sm,
        .pName = "main",
        .pSpecializationInfo = n ? &si : NULL,
    };
    VkComputePipelineCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = stage,
        .layout = c->pl,
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult r = v2->CreateComputePipelines(v2->dev, VK_NULL_HANDLE, 1, &pci, NULL, &pipe);
    if (r != VK_SUCCESS) {
        if (err && errlen) snprintf(err, errlen, "CreateComputePipelines failed (%d)", r);
        return VK_NULL_HANDLE;
    }
    pthread_mutex_lock(&v2->mu);
    if (c->nvariants < 32) {
        c->variants[c->nvariants].tpt[0] = tpt[0];
        c->variants[c->nvariants].tpt[1] = tpt[1];
        c->variants[c->nvariants].tpt[2] = tpt[2];
        c->variants[c->nvariants].multi = multi;
        c->variants[c->nvariants].tg_hash = tg_hash;
        c->variants[c->nvariants].pipe = pipe;
        c->nvariants++;
    }
    pthread_mutex_unlock(&v2->mu);
    return pipe;
}

int rn_vk_v2_compute_dispatch(
    rn_vk_v2 *v2,
    rn_vk_v2_compute *c,
    const rn_vk_v2_bindings *bind,
    const uint32_t grid_or_groups[3],
    const uint32_t tpt[3],
    int is_groups,
    const uint32_t *tg_lengths,
    uint32_t ntg_lengths,
    char *err, size_t errlen)
{
    if (!v2 || !c || !bind) return 1;
    uint32_t local[3] = {tpt[0] ? tpt[0] : 1u, tpt[1] ? tpt[1] : 1u, tpt[2] ? tpt[2] : 1u};
    uint32_t threads[3];
    int nonuniform = 0;
    if (is_groups) {
        threads[0] = grid_or_groups[0] * local[0];
        threads[1] = grid_or_groups[1] * local[1];
        threads[2] = grid_or_groups[2] * local[2];
        nonuniform = 0;
    } else {
        threads[0] = grid_or_groups[0];
        threads[1] = grid_or_groups[1];
        threads[2] = grid_or_groups[2];
        nonuniform = (threads[0] % local[0] != 0) || (threads[1] % local[1] != 0) || (threads[2] % local[2] != 0);
    }
    if (!threads[0] || !threads[1] || !threads[2]) return 0;

    VkPipeline pipe = get_compute_variant(v2, c, local, nonuniform, tg_lengths, ntg_lengths, err, errlen);
    if (!pipe) return 2;

    uint32_t base[3] = {0, 0, 0};
    uint8_t region32[32] = {0};
    if (v2->air_region_bytes(base, threads, local, nonuniform, region32) != 0) {
        seterr(err, errlen, "rn_air_v2_region_bytes failed");
        return 3;
    }

    pthread_mutex_lock(&v2->submit_mu);
    const rn_vk_v2_bindings *by_stage[3] = {NULL, NULL, bind};
    const uint64_t const_addr[3] = {0, 0, c->const_addr};
    update_set0_buffers(v2, &c->meta, c->set0, by_stage);

    uint8_t push_buf[256];
    write_push_fields(v2, &c->meta, c->constexpr_slots, by_stage, const_addr, region32, push_buf, NULL);

    v2->ResetCommandBuffer(v2->cb, 0);
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    v2->BeginCommandBuffer(v2->cb, &bi);

    for (int i = 0; i < 32; i++) {
        if (!bind->textures[i]) continue;
        void *raw_img = NULL;
        uint32_t lv = 1;
        if (rn_vk_image_get_raw(bind->textures[i], &raw_img, NULL, NULL, NULL, NULL, &lv, NULL)) {
            VkImageMemoryBarrier imb = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = (VkImage)raw_img,
                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, lv, 0, 1},
            };
            v2->CmdPipelineBarrier(v2->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &imb);
        }
    }

    v2->CmdBindPipeline(v2->cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    if (c->meta.nset0 > 0)
        v2->CmdBindDescriptorSets(v2->cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->pl, 0, 1, &c->set0, 0, NULL);
    if (c->meta.uses_set1)
        v2->CmdBindDescriptorSets(v2->cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->pl, 1, 1, &v2->set1, 0, NULL);
    for (uint32_t i = 0; i < c->meta.npush_ranges; i++) {
        const rn_air_v2_push_range *pr = &c->meta.push_ranges[i];
        v2->CmdPushConstants(v2->cb, c->pl, (VkShaderStageFlags)pr->stage_flags, pr->offset, pr->size, push_buf + pr->offset);
    }
    uint32_t gx = (threads[0] + local[0] - 1) / local[0];
    uint32_t gy = (threads[1] + local[1] - 1) / local[1];
    uint32_t gz = (threads[2] + local[2] - 1) / local[2];
    v2->CmdDispatch(v2->cb, gx, gy, gz);

    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
    };
    v2->CmdPipelineBarrier(v2->cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    v2->EndCommandBuffer(v2->cb);

    v2->ResetFences(v2->dev, 1, &v2->fence);
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &v2->cb};
    __builtin_ia32_sfence(); VkResult r = v2->QueueSubmit(v2->queue, 1, &si, v2->fence);
    if (r != VK_SUCCESS) { pthread_mutex_unlock(&v2->submit_mu); if (err && errlen) snprintf(err, errlen, "QueueSubmit failed (%d)", r); return 4; }
    r = v2->WaitForFences(v2->dev, 1, &v2->fence, VK_TRUE, 10000000000ULL);
    pthread_mutex_unlock(&v2->submit_mu);
    if (r != VK_SUCCESS) { if (err && errlen) snprintf(err, errlen, "WaitForFences failed (%d)", r); return 5; }
    return 0;
}

int rn_vk_v2_compute_dispatch_threads(
    rn_vk_v2 *v2,
    rn_vk_v2_compute *c,
    const rn_vk_v2_bindings *bind,
    const uint32_t threads[3],
    const uint32_t tpt[3],
    char *err, size_t errlen)
{
    return rn_vk_v2_compute_dispatch(v2, c, bind, threads, tpt, 0, NULL, 0, err, errlen);
}

static VkFormat mtl_to_vk_color(uint32_t mtl_pf) {
    switch (mtl_pf) {
    case 70: return VK_FORMAT_R8G8B8A8_UNORM;
    case 71: return VK_FORMAT_R8G8B8A8_SRGB;
    case 80: return VK_FORMAT_B8G8R8A8_UNORM;
    case 81: return VK_FORMAT_B8G8R8A8_SRGB;
    case 115: return VK_FORMAT_R16G16B16A16_SFLOAT;
    default: return VK_FORMAT_R8G8B8A8_UNORM;
    }
}

rn_vk_v2_render *rn_vk_v2_render_create(
    rn_vk_v2 *v2,
    const void *vs_air, size_t vs_len, const char *vs_entry,
    const void *fs_air, size_t fs_len, const char *fs_entry,
    const rn_air_v2_render_desc *rdesc,
    uint32_t topology,
    uint64_t *out_compile_us,
    char *err, size_t errlen)
{
    if (!v2 || !rdesc) { seterr(err, errlen, "null arg to rn_vk_v2_render_create"); return NULL; }
    rn_vk_v2_render *r = calloc(1, sizeof(*r));
    if (!r) return NULL;
    if (v2->air_compile_render(v2->airdev, vs_air, vs_len, vs_entry, NULL, 0, fs_air, fs_len, fs_entry, NULL, 0, rdesc, &r->meta, err, errlen) != 0) {
        free(r);
        return NULL;
    }
    if (out_compile_us) *out_compile_us = r->meta.compile_time_us;
    if (!build_set0_and_layout(v2, &r->meta, &r->set0_dsl, &r->set0_pool, &r->set0, &r->pl, r->constexpr_slots, err, errlen)) {
        rn_vk_v2_render_destroy(v2, r);
        return NULL;
    }
    VkShaderModuleCreateInfo vsci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = r->meta.vertex.spirv_bytes, .pCode = r->meta.vertex.spirv};
    if (v2->CreateShaderModule(v2->dev, &vsci, NULL, &r->vs_sm) != VK_SUCCESS) {
        seterr(err, errlen, "CreateShaderModule(vs) failed");
        rn_vk_v2_render_destroy(v2, r);
        return NULL;
    }
    if (r->meta.has_fragment) {
        VkShaderModuleCreateInfo fsci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = r->meta.fragment.spirv_bytes, .pCode = r->meta.fragment.spirv};
        if (v2->CreateShaderModule(v2->dev, &fsci, NULL, &r->fs_sm) != VK_SUCCESS) {
            seterr(err, errlen, "CreateShaderModule(fs) failed");
            rn_vk_v2_render_destroy(v2, r);
            return NULL;
        }
    }
    if (r->meta.vertex.constant_data && r->meta.vertex.constant_data_bytes > 0) {
        r->vs_const_buf = rn_vk_buffer_create(v2->vk, r->meta.vertex.constant_data_bytes);
        if (r->vs_const_buf) {
            memcpy(rn_vk_buffer_contents(r->vs_const_buf), r->meta.vertex.constant_data, r->meta.vertex.constant_data_bytes);
            r->vs_const_addr = rn_vk_buffer_address(v2->vk, r->vs_const_buf);
        }
    }
    if (r->meta.has_fragment && r->meta.fragment.constant_data && r->meta.fragment.constant_data_bytes > 0) {
        r->fs_const_buf = rn_vk_buffer_create(v2->vk, r->meta.fragment.constant_data_bytes);
        if (r->fs_const_buf) {
            memcpy(rn_vk_buffer_contents(r->fs_const_buf), r->meta.fragment.constant_data, r->meta.fragment.constant_data_bytes);
            r->fs_const_addr = rn_vk_buffer_address(v2->vk, r->fs_const_buf);
        }
    }

    r->color_vk_fmt = (uint32_t)mtl_to_vk_color(rdesc->ncolor ? rdesc->color_formats[0] : 70);
    VkAttachmentDescription att = {
        .format = (VkFormat)r->color_vk_fmt,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_GENERAL,
        .finalLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    VkAttachmentReference ref = {.attachment = 0, .layout = VK_IMAGE_LAYOUT_GENERAL};
    VkSubpassDescription sub = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1,
        .pColorAttachments = &ref,
    };
    VkRenderPassCreateInfo rpci = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &att,
        .subpassCount = 1,
        .pSubpasses = &sub,
    };
    if (v2->CreateRenderPass(v2->dev, &rpci, NULL, &r->rp) != VK_SUCCESS) {
        seterr(err, errlen, "CreateRenderPass failed");
        rn_vk_v2_render_destroy(v2, r);
        return NULL;
    }

    VkPipelineShaderStageCreateInfo stages[2];
    uint32_t nstages = 0;
    stages[nstages++] = (VkPipelineShaderStageCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_VERTEX_BIT,
        .module = r->vs_sm,
        .pName = "main",
    };
    if (r->fs_sm) {
        stages[nstages++] = (VkPipelineShaderStageCreateInfo){
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
            .module = r->fs_sm,
            .pName = "main",
        };
    }
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPrimitiveTopology topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    if (topology == 0) topo = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    else if (topology == 1) topo = VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    else if (topology == 2) topo = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    else if (topology == 4) topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = topo};
    VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_CLOCKWISE,
        .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkGraphicsPipelineCreateInfo gpci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = nstages,
        .pStages = stages,
        .pVertexInputState = &vi,
        .pInputAssemblyState = &ia,
        .pViewportState = &vp,
        .pRasterizationState = &rs,
        .pMultisampleState = &ms,
        .pColorBlendState = &cb,
        .pDynamicState = &ds,
        .layout = r->pl,
        .renderPass = r->rp,
        .subpass = 0,
    };
    VkResult vr = v2->CreateGraphicsPipelines(v2->dev, VK_NULL_HANDLE, 1, &gpci, NULL, &r->pipe);
    if (vr != VK_SUCCESS) {
        if (err && errlen) snprintf(err, errlen, "CreateGraphicsPipelines failed (%d)", vr);
        rn_vk_v2_render_destroy(v2, r);
        return NULL;
    }
    return r;
}

void rn_vk_v2_render_destroy(rn_vk_v2 *v2, rn_vk_v2_render *r) {
    if (!v2 || !r) return;
    if (r->pipe) v2->DestroyPipeline(v2->dev, r->pipe, NULL);
    if (r->rp) v2->DestroyRenderPass(v2->dev, r->rp, NULL);
    if (r->vs_const_buf) rn_vk_buffer_destroy(v2->vk, r->vs_const_buf);
    if (r->fs_const_buf) rn_vk_buffer_destroy(v2->vk, r->fs_const_buf);
    if (r->fs_sm) v2->DestroyShaderModule(v2->dev, r->fs_sm, NULL);
    if (r->vs_sm) v2->DestroyShaderModule(v2->dev, r->vs_sm, NULL);
    if (r->pl) v2->DestroyPipelineLayout(v2->dev, r->pl, NULL);
    if (r->set0_pool) v2->DestroyDescriptorPool(v2->dev, r->set0_pool, NULL);
    if (r->set0_dsl) v2->DestroyDescriptorSetLayout(v2->dev, r->set0_dsl, NULL);
    v2->air_pipe_free(&r->meta);
    free(r);
}

int rn_vk_v2_render_draw(
    rn_vk_v2 *v2,
    rn_vk_v2_render *r,
    rn_vk_image *target,
    const float clear_rgba[4],
    const rn_vk_v2_bindings *vs_bind,
    const rn_vk_v2_bindings *fs_bind,
    uint32_t vertex_count,
    uint32_t instance_count,
    char *err, size_t errlen)
{
    if (!v2 || !r || !target) return 1;
    void *raw_img = NULL, *raw_view = NULL;
    uint32_t w = 0, h = 0, lv = 1;
    if (!rn_vk_image_get_raw(target, &raw_img, &raw_view, NULL, &w, &h, &lv, NULL)) return 2;

    VkImageView iv = (VkImageView)raw_view;
    VkFramebufferCreateInfo fci = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = r->rp,
        .attachmentCount = 1,
        .pAttachments = &iv,
        .width = w,
        .height = h,
        .layers = 1,
    };
    VkFramebuffer fb = VK_NULL_HANDLE;
    if (v2->CreateFramebuffer(v2->dev, &fci, NULL, &fb) != VK_SUCCESS) {
        seterr(err, errlen, "CreateFramebuffer failed");
        return 3;
    }

    const rn_vk_v2_bindings *by_stage[3] = {vs_bind, fs_bind, NULL};
    const uint64_t const_addr[3] = {r->vs_const_addr, r->fs_const_addr, 0};
    update_set0_buffers(v2, &r->meta, r->set0, by_stage);

    uint8_t push_buf[256];
    write_push_fields(v2, &r->meta, r->constexpr_slots, by_stage, const_addr, NULL, push_buf, NULL);

    v2->ResetCommandBuffer(v2->cb, 0);
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    v2->BeginCommandBuffer(v2->cb, &bi);

    VkClearValue cv = {.color = {.float32 = {clear_rgba[0], clear_rgba[1], clear_rgba[2], clear_rgba[3]}}};
    VkRenderPassBeginInfo rpbi = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = r->rp,
        .framebuffer = fb,
        .renderArea = {{0, 0}, {w, h}},
        .clearValueCount = 1,
        .pClearValues = &cv,
    };
    v2->CmdBeginRenderPass(v2->cb, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    v2->CmdBindPipeline(v2->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, r->pipe);
    if (r->meta.nset0 > 0)
        v2->CmdBindDescriptorSets(v2->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, r->pl, 0, 1, &r->set0, 0, NULL);
    if (r->meta.uses_set1)
        v2->CmdBindDescriptorSets(v2->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, r->pl, 1, 1, &v2->set1, 0, NULL);
    for (uint32_t i = 0; i < r->meta.npush_ranges; i++) {
        const rn_air_v2_push_range *pr = &r->meta.push_ranges[i];
        v2->CmdPushConstants(v2->cb, r->pl, (VkShaderStageFlags)pr->stage_flags, pr->offset, pr->size, push_buf + pr->offset);
    }
    VkViewport vp = {.x = 0.0f, .y = (float)h, .width = (float)w, .height = -(float)h, .minDepth = 0.0f, .maxDepth = 1.0f};
    VkRect2D sc = {{0, 0}, {w, h}};
    v2->CmdSetViewport(v2->cb, 0, 1, &vp);
    v2->CmdSetScissor(v2->cb, 0, 1, &sc);
    v2->CmdDraw(v2->cb, vertex_count, instance_count ? instance_count : 1, 0, 0);
    v2->CmdEndRenderPass(v2->cb);

    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
    };
    v2->CmdPipelineBarrier(v2->cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    v2->EndCommandBuffer(v2->cb);

    v2->ResetFences(v2->dev, 1, &v2->fence);
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &v2->cb};
    VkResult vr = v2->QueueSubmit(v2->queue, 1, &si, v2->fence);
    if (vr == VK_SUCCESS) vr = v2->WaitForFences(v2->dev, 1, &v2->fence, VK_TRUE, 5000000000ULL);
    v2->DestroyFramebuffer(v2->dev, fb, NULL);
    if (vr != VK_SUCCESS) { if (err && errlen) snprintf(err, errlen, "render submit/wait failed (%d)", vr); return 4; }
    return 0;
}

