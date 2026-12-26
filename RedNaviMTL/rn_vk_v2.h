// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Set 1 identity bindless heap + metal2vulkan 0.2.0 compute/render execution layer
// built over RedNavi's rn_vk (Caminho 1 prototype).
#pragma once
#include "rn_vk.h"
#include "rn_air_v2.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct rn_vk_v2 rn_vk_v2;
typedef struct rn_vk_v2_compute rn_vk_v2_compute;
typedef struct rn_vk_v2_render rn_vk_v2_render;

// Opens the Set 1 identity bindless heap and loads librn_air2spirv_v2.dylib.
// v2_dylib_path may be NULL to search next to RADV (Contents/Resources/vk/librn_air2spirv_v2.dylib).
rn_vk_v2 *rn_vk_v2_create(rn_vk *vk, const char *v2_dylib_path, char *err, size_t errlen);
void rn_vk_v2_destroy(rn_vk_v2 *v2);

// Registers an rn_vk_image into Set 1 (binding 0 SAMPLED_IMAGE + binding 1 STORAGE_IMAGE if storage-capable)
// and returns its 64-bit Metal gpuResourceID (index | (TextureWord << 32)).
uint64_t rn_vk_v2_register_image(rn_vk_v2 *v2, rn_vk_image *im, uint32_t mtl_pixel_format);

// Registers a sampler into Set 1 (bindings 2/3/4) and returns its 64-bit gpuResourceID.
uint64_t rn_vk_v2_register_sampler(rn_vk_v2 *v2, const rn_vk_sampler_desc *d);

// Compiles a Metal compute kernel from raw AIR bitcode or .metallib via metal2vulkan 0.2.0.
rn_vk_v2_compute *rn_vk_v2_compute_create(
    rn_vk_v2 *v2,
    const void *air_bytes, size_t air_len,
    const char *entry,
    const rn_air_v2_const *consts, uint32_t nconsts,
    uint64_t *out_compile_us,
    char *err, size_t errlen);

rn_vk_v2_compute *rn_vk_v2_compute_create_linked(
    rn_vk_v2 *v2,
    const void *air_bytes, size_t air_len,
    const char *entry,
    const rn_air_v2_const *consts, uint32_t nconsts,
    const rn_air_v2_linked_fn *linked, uint32_t nlinked,
    uint64_t *out_compile_us,
    char *err, size_t errlen);

void rn_vk_v2_compute_destroy(rn_vk_v2 *v2, rn_vk_v2_compute *c);

// Bound resources for one compute dispatch or render draw stage.
typedef struct {
    rn_vk_buffer *buffers[31];
    uint64_t      buffer_offsets[31];
    rn_vk_image  *textures[32];
    uint64_t      texture_ids[32];
    uint64_t      sampler_ids[16];
} rn_vk_v2_bindings;

// Dispatches a v2 compute pipeline with grid `threads` and threadgroup size `tpt`.
int rn_vk_v2_compute_dispatch_threads(
    rn_vk_v2 *v2,
    rn_vk_v2_compute *c,
    const rn_vk_v2_bindings *bind,
    const uint32_t threads[3],
    const uint32_t tpt[3],
    char *err, size_t errlen);

// Unified compute dispatch supporting both dispatchThreads (is_groups=0) and
// dispatchThreadgroups (is_groups=1) plus dynamic threadgroup memory lengths (tg_lengths may be NULL).
int rn_vk_v2_compute_dispatch(
    rn_vk_v2 *v2,
    rn_vk_v2_compute *c,
    const rn_vk_v2_bindings *bind,
    const uint32_t grid_or_groups[3],
    const uint32_t tpt[3],
    int is_groups,
    const uint32_t *tg_lengths,
    uint32_t ntg_lengths,
    char *err, size_t errlen);

// Compiles a Metal vertex + optional fragment pipeline via metal2vulkan 0.2.0 (simple selftest helper).
rn_vk_v2_render *rn_vk_v2_render_create(
    rn_vk_v2 *v2,
    const void *vs_air, size_t vs_len, const char *vs_entry,
    const void *fs_air, size_t fs_len, const char *fs_entry,
    const rn_air_v2_render_desc *rdesc,
    uint32_t topology,
    uint64_t *out_compile_us,
    char *err, size_t errlen);

// Full Metal render pipeline creation with function constants, per-attachment blend state,
// and dynamic-rendering Vulkan pipeline variant caching (topology, cull, winding, target formats).
rn_vk_v2_render *rn_vk_v2_render_create_ex(
    rn_vk_v2 *v2,
    const void *vs_air, size_t vs_len, const char *vs_entry,
    const rn_air_v2_const *vs_consts, uint32_t vs_nconsts,
    const void *fs_air, size_t fs_len, const char *fs_entry,
    const rn_air_v2_const *fs_consts, uint32_t fs_nconsts,
    const rn_air_v2_render_desc *rdesc,
    const rn_vk_blend blends[8],
    int opengl_clip,
    uint64_t *out_compile_us,
    char *err, size_t errlen);

void rn_vk_v2_render_destroy(rn_vk_v2 *v2, rn_vk_v2_render *r);

typedef struct {
    rn_vk_image *image;
    int          clear;
    float        clear_rgba[4];
    int          store;
    uint64_t     v2_res_id;      // Set 1 resource ID (for [[color(n)]] framebuffer fetch if used)
    uint32_t     area_w, area_h; // renderTargetWidth/Height (0 = full target)
} rn_vk_v2_pass_target;

typedef struct {
    rn_vk_depth *depth;
    int          clear_depth;
    double       depth_value;
    int          clear_stencil;
    uint32_t     stencil_value;
} rn_vk_v2_depth_target;

typedef struct {
    rn_vk_v2_render  *pipe;
    uint32_t          topology;       // MTLPrimitiveType: 0 point, 1 line, 2 line_strip, 3 tri, 4 tri_strip
    uint32_t          cull_mode;      // MTLCullMode: 0 none, 1 front, 2 back
    int               front_clockwise;
    rn_vk_v2_bindings vs_bind;
    rn_vk_v2_bindings fs_bind;
    int               has_viewport;
    double            viewport[6];    // x, y, w, h, znear, zfar
    int               has_scissor;
    uint32_t          scissor[4];     // x, y, w, h
    int               has_blend_color;
    float             blend_color[4];
    rn_vk_ds          ds;
    rn_vk_buffer     *index_buffer;
    uint64_t          index_offset;
    int               index32;
    int32_t           base_vertex;
    uint32_t          first_vertex;
    uint32_t          vertex_count;
    uint32_t          instance_count;
    uint32_t          first_instance;
} rn_vk_v2_draw_cmd;

// Executes a multi-draw Vulkan 1.3 dynamic rendering pass into 1..8 color targets + optional depth/stencil.
int rn_vk_v2_render_pass(
    rn_vk_v2 *v2,
    const rn_vk_v2_pass_target *targets,
    uint32_t ntargets,
    const rn_vk_v2_depth_target *depth,
    const rn_vk_v2_draw_cmd *draws,
    uint32_t ndraws,
    char *err, size_t errlen);

// Executes a single render pass drawing `vertex_count` vertices into `target` (cleared to clear_rgba).
int rn_vk_v2_render_draw(
    rn_vk_v2 *v2,
    rn_vk_v2_render *r,
    rn_vk_image *target,
    const float clear_rgba[4],
    const rn_vk_v2_bindings *vs_bind,
    const rn_vk_v2_bindings *fs_bind,
    uint32_t vertex_count,
    uint32_t instance_count,
    char *err, size_t errlen);

#ifdef __cplusplus
}
#endif

