// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// C ABI seam to an external metal2vulkan-runtime shared library (librn_m2v_runtime.dylib),
// loaded via dlopen at runtime when RN_M2V_RT=1 (Path 2 prototype).
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RN_M2V_RT_ABI_VERSION 12u
#define RN_M2V_OVER_HOST_IN_PLACE 1u
#define RN_M2V_OVER_IN_PLACE_ONLY 2u

// Device capability flag bits (rn_m2v_rt_device_caps.flags)
#define RN_M2V_CAP_PROVOKING_VERTEX       (1u << 0)
#define RN_M2V_CAP_PRIM_RESTART_INDEX     (1u << 1)
#define RN_M2V_CAP_PRIM_RESTART_IN_LISTS  (1u << 2)
#define RN_M2V_CAP_OPENGL_DEPTH_MODE      (1u << 3)
#define RN_M2V_CAP_FILL_LINES             (1u << 4)
#define RN_M2V_CAP_FILL_POINTS            (1u << 5)
#define RN_M2V_CAP_DYNAMIC_ATTR_STRIDE    (1u << 6)
#define RN_M2V_CAP_PROG_SAMPLE_POSITIONS  (1u << 7)
#define RN_M2V_CAP_DEPTH_CLAMP            (1u << 8)
#define RN_M2V_CAP_WIDE_LINES             (1u << 9)

// Primitive restart modes for rend_set_primitive_restart
#define RN_M2V_PRIM_RESTART_ALL_ONES          0u
#define RN_M2V_PRIM_RESTART_INDEX             1u
#define RN_M2V_PRIM_RESTART_ALL_ONES_IN_LISTS 2u
#define RN_M2V_PRIM_RESTART_INDEX_IN_LISTS    3u
#define RN_M2V_PRIM_RESTART_NEVER             4u

typedef struct rn_m2v_rt_device       rn_m2v_rt_device;
typedef struct rn_m2v_rt_heap         rn_m2v_rt_heap;
typedef struct rn_m2v_rt_buffer       rn_m2v_rt_buffer;
typedef struct rn_m2v_rt_texture      rn_m2v_rt_texture;
typedef struct rn_m2v_rt_sampler      rn_m2v_rt_sampler;
typedef struct rn_m2v_rt_compute_pso  rn_m2v_rt_compute_pso;
typedef struct rn_m2v_rt_render_pso   rn_m2v_rt_render_pso;
typedef struct rn_m2v_rt_ds           rn_m2v_rt_ds;
typedef struct rn_m2v_rt_vft          rn_m2v_rt_vft;
typedef struct rn_m2v_rt_cb           rn_m2v_rt_cb;
typedef struct rn_m2v_rt_comp_enc     rn_m2v_rt_comp_enc;
typedef struct rn_m2v_rt_rend_enc     rn_m2v_rt_rend_enc;
typedef struct rn_m2v_rt_blit_enc     rn_m2v_rt_blit_enc;
typedef struct rn_m2v_rt_fence        rn_m2v_rt_fence;

typedef struct {
    uint32_t flags;
    uint8_t  supports_primitive_restart_index;
    uint8_t  supports_primitive_restart_in_lists;
    uint8_t  supports_provoking_vertex_mode;
    uint8_t  supports_open_gl_depth_mode;
    uint8_t  supports_triangle_fill_lines;
    uint8_t  supports_triangle_fill_points;
    uint8_t  supports_dynamic_attribute_stride;
    uint8_t  supports_programmable_sample_positions;
    uint8_t  supports_depth_clamp;
    uint8_t  supports_wide_lines;
    uint8_t  _pad0[2];
    uint32_t sample_counts_mask;
    float    max_line_width;
    uint32_t reserved[4];
} rn_m2v_rt_device_caps;

typedef struct {
    double origin_x;
    double origin_y;
    double width;
    double height;
    double znear;
    double zfar;
} rn_m2v_rt_viewport;

typedef struct {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
} rn_m2v_rt_scissor;

typedef struct {
    int32_t     index;       // >= 0: by index; < 0: by name
    const char *name;
    uint32_t    data_type;   // MTLDataType
    uint32_t    size;
    const void *data;
} rn_m2v_rt_const;

typedef struct {
    const void            *air_bytes;
    size_t                 air_len;
    const char            *entry;
    const char            *specialized_name;
    uint32_t               is_private;
    uint32_t               is_binary;
    const rn_m2v_rt_const *consts;
    uint32_t               nconsts;
} rn_m2v_rt_linked_fn;

typedef struct {
    uint32_t texture_type;   // MTLTextureType
    uint32_t pixel_format;   // MTLPixelFormat
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t mipmap_levels;
    uint32_t sample_count;
    uint32_t array_length;
    uint32_t usage;          // MTLTextureUsage
    uint32_t storage_mode;   // 0=Shared, 1=Managed, 2=Private
    uint8_t  swizzle[4];     // MTLTextureSwizzle (0 = default identity)
} rn_m2v_rt_tex_desc;

typedef struct {
    uint32_t min_filter;     // 0=Nearest, 1=Linear
    uint32_t mag_filter;
    uint32_t mip_filter;     // 0=NotMipmapped, 1=Nearest, 2=Linear
    uint32_t addr[3];        // MTLSamplerAddressMode raw
    uint32_t normalized;     // 1=normalized, 0=pixel
    uint32_t border_color;   // MTLSamplerBorderColor raw
    uint32_t compare_fn;     // MTLCompareFunction raw
    uint32_t max_aniso;
    float    lod_min;
    float    lod_max;
} rn_m2v_rt_sampler_desc;

typedef struct {
    uint32_t pixel_format;   // MTLPixelFormat (0 = none)
    uint32_t blend_enable;
    uint32_t src_rgb;        // MTLBlendFactor raw
    uint32_t dst_rgb;
    uint32_t op_rgb;         // MTLBlendOperation raw
    uint32_t src_alpha;
    uint32_t dst_alpha;
    uint32_t op_alpha;
    uint32_t write_mask;     // MTLColorWriteMask raw
} rn_m2v_rt_color_att_desc;

typedef struct {
    uint32_t                  ncolor;
    rn_m2v_rt_color_att_desc  colors[8];
    uint32_t                  depth_format;    // MTLPixelFormat (0 = none)
    uint32_t                  stencil_format;  // MTLPixelFormat (0 = none)
    uint32_t                  sample_count;
    uint32_t                  opengl_depth_clip;
    uint32_t                  nvattr;
    struct { uint32_t index, format, offset, buffer_index; } vattrs[32];
    uint32_t                  nvlayout;
    struct { uint32_t buffer_index, stride, step_function, step_rate; } vlayouts[32];
    const rn_m2v_rt_linked_fn *vs_linked;
    uint32_t                  vs_nlinked;
    const rn_m2v_rt_linked_fn *fs_linked;
    uint32_t                  fs_nlinked;
} rn_m2v_rt_render_desc;

typedef struct {
    uint32_t stencil_fail;   // MTLStencilOperation raw
    uint32_t depth_fail;
    uint32_t depth_stencil_pass;
    uint32_t compare_fn;     // MTLCompareFunction raw
    uint32_t read_mask;
    uint32_t write_mask;
} rn_m2v_rt_stencil_desc;

typedef struct {
    uint32_t               depth_compare;      // MTLCompareFunction raw
    uint32_t               depth_write_enable;
    uint32_t               has_front_stencil;
    rn_m2v_rt_stencil_desc front;
    uint32_t               has_back_stencil;
    rn_m2v_rt_stencil_desc back;
} rn_m2v_rt_ds_desc;

typedef struct {
    rn_m2v_rt_texture *texture;
    rn_m2v_rt_texture *resolve_texture;
    uint32_t           level;
    uint32_t           slice;
    uint32_t           load_action;   // MTLLoadAction: 0=DontCare, 1=Load, 2=Clear
    uint32_t           store_action;  // MTLStoreAction: 0=DontCare, 1=Store, 2=MultisampleResolve, 3=StoreAndMultisampleResolve
    double             clear_rgba[4];
    uint32_t           depth_plane;
    uint32_t           resolve_level;
    uint32_t           resolve_slice;
    uint32_t           resolve_depth_plane;
} rn_m2v_rt_pass_color;

typedef struct {
    uint32_t             ncolor;
    rn_m2v_rt_pass_color colors[8];
    rn_m2v_rt_texture   *depth_texture;
    uint32_t             depth_load;
    uint32_t             depth_store;
    double               clear_depth;
    rn_m2v_rt_texture   *stencil_texture;
    uint32_t             stencil_load;
    uint32_t             stencil_store;
    uint32_t             clear_stencil;
    uint32_t             render_target_width;
    uint32_t             render_target_height;
    uint32_t             depth_level;
    uint32_t             depth_slice;
    uint32_t             stencil_level;
    uint32_t             stencil_slice;
    uint8_t              open_gl_mode;
    uint8_t              _pad_gl[3];
    rn_m2v_rt_texture   *depth_resolve_tex;
    uint32_t             depth_resolve_level;
    uint32_t             depth_resolve_slice;
    uint32_t             depth_resolve_depth_plane;
    uint32_t             depth_resolve_filter;
    rn_m2v_rt_texture   *stencil_resolve_tex;
    uint32_t             stencil_resolve_level;
    uint32_t             stencil_resolve_slice;
    uint32_t             stencil_resolve_depth_plane;
    uint32_t             stencil_resolve_filter;
} rn_m2v_rt_pass_desc;

#ifndef __cplusplus
_Static_assert(sizeof(rn_m2v_rt_device_caps) == 40, "rn_m2v_rt_device_caps size mismatch");
_Static_assert(sizeof(rn_m2v_rt_viewport) == 48, "rn_m2v_rt_viewport size mismatch");
_Static_assert(sizeof(rn_m2v_rt_scissor) == 16, "rn_m2v_rt_scissor size mismatch");
_Static_assert(sizeof(rn_m2v_rt_pass_color) == 80, "rn_m2v_rt_pass_color size mismatch");
_Static_assert(sizeof(rn_m2v_rt_pass_desc) == 768, "rn_m2v_rt_pass_desc size mismatch");
#endif

typedef void (*rn_m2v_rt_done_fn)(void *ctx, int status, const char *msg);

typedef struct rn_m2v_rt_metrics {
    uint64_t tiled_fills;
    uint64_t tiled_fill_bytes;
    uint64_t bytes_copied;
    uint64_t submissions;
    uint64_t over_copies;
    uint64_t reserved[3];
} rn_m2v_rt_metrics;

// Function table loaded via dlsym from librn_m2v_runtime.dylib
typedef struct {
    uint32_t (*abi_version)(void);
    rn_m2v_rt_device *(*device_open)(const char *cache_dir, char *err, size_t errlen);
    void (*device_destroy)(rn_m2v_rt_device *dev);
    const char *(*device_name)(const rn_m2v_rt_device *dev);

    rn_m2v_rt_heap *(*heap_create)(rn_m2v_rt_device *dev, uint64_t size, uint32_t storage_mode, char *err, size_t errlen);
    void (*heap_destroy)(rn_m2v_rt_heap *heap);
    uint64_t (*heap_length)(const rn_m2v_rt_heap *heap);
    rn_m2v_rt_buffer *(*heap_new_buffer)(rn_m2v_rt_device *dev, rn_m2v_rt_heap *heap, uint64_t offset, uint64_t len, char *err, size_t errlen);

    rn_m2v_rt_buffer *(*buffer_create)(rn_m2v_rt_device *dev, uint64_t len, uint32_t storage_mode, const void *init_bytes, uint64_t init_len, char *err, size_t errlen);
    rn_m2v_rt_buffer *(*buffer_import_host)(rn_m2v_rt_device *dev, void *ptr, uint64_t len, char *err, size_t errlen);
    void (*buffer_destroy)(rn_m2v_rt_buffer *buf);
    void *(*buffer_contents)(const rn_m2v_rt_buffer *buf);
    uint64_t (*buffer_gpu_address)(const rn_m2v_rt_buffer *buf);
    int (*buffer_did_modify_range)(rn_m2v_rt_buffer *buf, uint64_t start, uint64_t len, char *err, size_t errlen);

    rn_m2v_rt_texture *(*texture_create)(rn_m2v_rt_device *dev, const rn_m2v_rt_tex_desc *desc, char *err, size_t errlen);
    rn_m2v_rt_texture *(*texture_import_host)(rn_m2v_rt_device *dev, void *base_ptr, uint64_t alloc_len, uint64_t plane_offset, uint64_t plane_bpr, const rn_m2v_rt_tex_desc *desc, char *err, size_t errlen);
    rn_m2v_rt_texture *(*texture_import_host_tiled)(rn_m2v_rt_device *dev, void *base_ptr, uint64_t alloc_len, uint64_t plane_offset, uint64_t plane_bpr, const rn_m2v_rt_tex_desc *desc, char *err, size_t errlen);
    rn_m2v_rt_texture *(*texture_create_over_buffer)(rn_m2v_rt_device *dev, rn_m2v_rt_buffer *buf, const rn_m2v_rt_tex_desc *desc, uint64_t offset, uint64_t bpr, char *err, size_t errlen);
    rn_m2v_rt_texture *(*texture_create_tiled_over_buffer)(rn_m2v_rt_device *dev, rn_m2v_rt_buffer *buf, const rn_m2v_rt_tex_desc *desc, uint64_t offset, uint64_t bpr, char *err, size_t errlen);
    rn_m2v_rt_texture *(*texture_create_view)(rn_m2v_rt_device *dev, rn_m2v_rt_texture *base, uint32_t pixel_format, uint32_t texture_type, uint32_t first_level, uint32_t level_count, uint32_t first_slice, uint32_t slice_count, const uint8_t swizzle[4], char *err, size_t errlen);
    void (*texture_destroy)(rn_m2v_rt_texture *tex);
    uint64_t (*texture_gpu_resource_id)(const rn_m2v_rt_texture *tex);
    int (*texture_replace_region)(rn_m2v_rt_texture *tex, uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t d, uint32_t level, uint32_t slice, const void *bytes, uint64_t total_bytes, uint64_t bpr, uint64_t bpi, char *err, size_t errlen);
    int (*texture_get_bytes)(rn_m2v_rt_texture *tex, void *out_bytes, uint64_t out_len, uint64_t bpr, uint64_t bpi, uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t d, uint32_t level, uint32_t slice, char *err, size_t errlen);
    int (*texture_did_modify_data)(rn_m2v_rt_texture *tex, char *err, size_t errlen);

    rn_m2v_rt_sampler *(*sampler_create)(rn_m2v_rt_device *dev, const rn_m2v_rt_sampler_desc *desc, char *err, size_t errlen);
    void (*sampler_destroy)(rn_m2v_rt_sampler *samp);
    uint64_t (*sampler_gpu_resource_id)(const rn_m2v_rt_sampler *samp);

    rn_m2v_rt_compute_pso *(*compute_pso_create)(rn_m2v_rt_device *dev, const void *air, size_t air_len, const char *entry, const rn_m2v_rt_const *consts, uint32_t nconsts, const rn_m2v_rt_linked_fn *linked, uint32_t nlinked, uint64_t *out_compile_us, char *err, size_t errlen);
    void (*compute_pso_destroy)(rn_m2v_rt_compute_pso *pso);
    uint32_t (*compute_pso_function_handle)(const rn_m2v_rt_compute_pso *pso, uint32_t linked_index);

    rn_m2v_rt_vft *(*vft_create)(rn_m2v_rt_compute_pso *pso, uint64_t count, char *err, size_t errlen);
    int (*vft_set_function)(rn_m2v_rt_vft *vft, uint64_t index, uint32_t handle_word);
    void (*vft_destroy)(rn_m2v_rt_vft *vft);

    rn_m2v_rt_render_pso *(*render_pso_create)(rn_m2v_rt_device *dev, const void *vs_air, size_t vs_len, const char *vs_entry, const rn_m2v_rt_const *vs_c, uint32_t vs_nc, const void *fs_air, size_t fs_len, const char *fs_entry, const rn_m2v_rt_const *fs_c, uint32_t fs_nc, const rn_m2v_rt_render_desc *rdesc, uint64_t *out_compile_us, char *err, size_t errlen);
    void (*render_pso_destroy)(rn_m2v_rt_render_pso *pso);

    rn_m2v_rt_ds *(*ds_create)(rn_m2v_rt_device *dev, const rn_m2v_rt_ds_desc *desc, char *err, size_t errlen);
    void (*ds_destroy)(rn_m2v_rt_ds *ds);

    rn_m2v_rt_cb *(*cb_create)(rn_m2v_rt_device *dev, char *err, size_t errlen);
    int (*cb_commit)(rn_m2v_rt_cb *cb, char *err, size_t errlen);
    int (*cb_wait)(rn_m2v_rt_cb *cb, char *err, size_t errlen);
    int (*cb_commit_and_wait)(rn_m2v_rt_cb *cb, char *err, size_t errlen);
    void (*cb_destroy)(rn_m2v_rt_cb *cb);

    rn_m2v_rt_comp_enc *(*comp_begin)(rn_m2v_rt_cb *cb, char *err, size_t errlen);
    int (*comp_set_pso)(rn_m2v_rt_comp_enc *enc, rn_m2v_rt_compute_pso *pso, char *err, size_t errlen);
    int (*comp_set_buffer)(rn_m2v_rt_comp_enc *enc, rn_m2v_rt_buffer *buf, uint64_t offset, uint32_t index, char *err, size_t errlen);
    int (*comp_set_bytes)(rn_m2v_rt_comp_enc *enc, const void *bytes, size_t len, uint32_t index, char *err, size_t errlen);
    int (*comp_set_texture)(rn_m2v_rt_comp_enc *enc, rn_m2v_rt_texture *tex, uint32_t index, char *err, size_t errlen);
    int (*comp_set_sampler)(rn_m2v_rt_comp_enc *enc, rn_m2v_rt_sampler *samp, uint32_t index, char *err, size_t errlen);
    int (*comp_set_vft)(rn_m2v_rt_comp_enc *enc, rn_m2v_rt_vft *vft, uint32_t index, char *err, size_t errlen);
    int (*comp_set_tg_len)(rn_m2v_rt_comp_enc *enc, uint32_t length, uint32_t index, char *err, size_t errlen);
    int (*comp_dispatch_threads)(rn_m2v_rt_comp_enc *enc, const uint32_t threads[3], const uint32_t tpt[3], char *err, size_t errlen);
    int (*comp_dispatch_threadgroups)(rn_m2v_rt_comp_enc *enc, const uint32_t groups[3], const uint32_t tpt[3], char *err, size_t errlen);
    void (*comp_end)(rn_m2v_rt_comp_enc *enc);

    rn_m2v_rt_rend_enc *(*rend_begin)(rn_m2v_rt_cb *cb, const rn_m2v_rt_pass_desc *desc, char *err, size_t errlen);
    int (*rend_set_pso)(rn_m2v_rt_rend_enc *enc, rn_m2v_rt_render_pso *pso, char *err, size_t errlen);
    void (*rend_set_ds)(rn_m2v_rt_rend_enc *enc, rn_m2v_rt_ds *ds);
    void (*rend_set_cull)(rn_m2v_rt_rend_enc *enc, uint32_t cull_mode);
    void (*rend_set_winding)(rn_m2v_rt_rend_enc *enc, uint32_t clockwise);
    int (*rend_set_viewport)(rn_m2v_rt_rend_enc *enc, double x, double y, double w, double h, double znear, double zfar, char *err, size_t errlen);
    void (*rend_set_scissor)(rn_m2v_rt_rend_enc *enc, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
    void (*rend_set_blend_color)(rn_m2v_rt_rend_enc *enc, float r, float g, float b, float a);
    void (*rend_set_stencil_ref)(rn_m2v_rt_rend_enc *enc, uint32_t front_ref, uint32_t back_ref);
    int (*rend_set_buffer)(rn_m2v_rt_rend_enc *enc, uint32_t stage, rn_m2v_rt_buffer *buf, uint64_t offset, uint32_t index, char *err, size_t errlen);
    int (*rend_set_bytes)(rn_m2v_rt_rend_enc *enc, uint32_t stage, const void *bytes, size_t len, uint32_t index, char *err, size_t errlen);
    int (*rend_set_texture)(rn_m2v_rt_rend_enc *enc, uint32_t stage, rn_m2v_rt_texture *tex, uint32_t index, char *err, size_t errlen);
    int (*rend_set_sampler)(rn_m2v_rt_rend_enc *enc, uint32_t stage, rn_m2v_rt_sampler *samp, uint32_t index, char *err, size_t errlen);
    int (*rend_draw)(rn_m2v_rt_rend_enc *enc, uint32_t prim, uint32_t first_vertex, uint32_t vertex_count, uint32_t instance_count, uint32_t base_instance, char *err, size_t errlen);
    int (*rend_draw_indexed)(rn_m2v_rt_rend_enc *enc, uint32_t prim, uint32_t index_count, uint32_t index32, rn_m2v_rt_buffer *index_buf, uint64_t index_offset, uint32_t instance_count, int32_t base_vertex, uint32_t base_instance, char *err, size_t errlen);
    void (*rend_end)(rn_m2v_rt_rend_enc *enc);

    rn_m2v_rt_blit_enc *(*blit_begin)(rn_m2v_rt_cb *cb, char *err, size_t errlen);
    int (*blit_copy_buf)(rn_m2v_rt_blit_enc *enc, rn_m2v_rt_buffer *src, uint64_t src_off, rn_m2v_rt_buffer *dst, uint64_t dst_off, uint64_t size, char *err, size_t errlen);
    int (*blit_fill_buf)(rn_m2v_rt_blit_enc *enc, rn_m2v_rt_buffer *dst, uint64_t start, uint64_t len, uint8_t value, char *err, size_t errlen);
    int (*blit_copy_tex)(rn_m2v_rt_blit_enc *enc, rn_m2v_rt_texture *src, uint32_t src_slice, uint32_t src_level, uint32_t sx, uint32_t sy, uint32_t sz, uint32_t w, uint32_t h, uint32_t d, rn_m2v_rt_texture *dst, uint32_t dst_slice, uint32_t dst_level, uint32_t dx, uint32_t dy, uint32_t dz, char *err, size_t errlen);
    int (*blit_copy_buf_to_tex)(rn_m2v_rt_blit_enc *enc, rn_m2v_rt_buffer *src, uint64_t src_off, uint64_t src_bpr, uint64_t src_bpi, uint32_t w, uint32_t h, uint32_t d, rn_m2v_rt_texture *dst, uint32_t dst_slice, uint32_t dst_level, uint32_t dx, uint32_t dy, uint32_t dz, char *err, size_t errlen);
    int (*blit_copy_tex_to_buf)(rn_m2v_rt_blit_enc *enc, rn_m2v_rt_texture *src, uint32_t src_slice, uint32_t src_level, uint32_t sx, uint32_t sy, uint32_t sz, uint32_t w, uint32_t h, uint32_t d, rn_m2v_rt_buffer *dst, uint64_t dst_off, uint64_t dst_bpr, uint64_t dst_bpi, char *err, size_t errlen);
    int (*blit_gen_mips)(rn_m2v_rt_blit_enc *enc, rn_m2v_rt_texture *tex, char *err, size_t errlen);
    int (*blit_sync_buf)(rn_m2v_rt_blit_enc *enc, rn_m2v_rt_buffer *buf, char *err, size_t errlen);
    int (*blit_sync_tex)(rn_m2v_rt_blit_enc *enc, rn_m2v_rt_texture *tex, char *err, size_t errlen);
    void (*blit_end)(rn_m2v_rt_blit_enc *enc);

    // ABI v7 additions
    int (*cb_commit_async)(rn_m2v_rt_cb *cb, rn_m2v_rt_done_fn done, void *ctx, char *err, size_t errlen);
    int (*metrics)(rn_m2v_rt_device *dev, rn_m2v_rt_metrics *out);

    // ABI v8 additions
    rn_m2v_rt_texture *(*texture_create_over_buffer_ex)(rn_m2v_rt_device *dev, rn_m2v_rt_buffer *buf, const rn_m2v_rt_tex_desc *desc, uint64_t offset, uint64_t bpr, uint32_t flags, char *err, size_t errlen);
    int (*texture_in_place)(const rn_m2v_rt_texture *tex);

    // ABI v10 additions
    void (*cb_send_now)(rn_m2v_rt_device *dev, rn_m2v_rt_cb *cb);

    // ABI v11 additions
    rn_m2v_rt_buffer *(*buffer_import_vram_fd)(rn_m2v_rt_device *dev, int fd, uint64_t len, char *err, size_t errlen);
    uint32_t (*device_caps)(const rn_m2v_rt_device *dev, rn_m2v_rt_device_caps *out);
    rn_m2v_rt_fence *(*fence_create)(rn_m2v_rt_device *dev);
    void (*fence_destroy)(rn_m2v_rt_fence *fence);

    void (*comp_memory_barrier)(rn_m2v_rt_comp_enc *enc);
    int  (*comp_update_fence)(rn_m2v_rt_comp_enc *enc, rn_m2v_rt_fence *fence, char *err, size_t errlen);
    int  (*comp_wait_fence)(rn_m2v_rt_comp_enc *enc, rn_m2v_rt_fence *fence, char *err, size_t errlen);

    int  (*rend_set_primitive_restart)(rn_m2v_rt_rend_enc *enc, uint32_t mode, uint32_t index, char *err, size_t errlen);
    void (*rend_set_depth_bias)(rn_m2v_rt_rend_enc *enc, float bias, float slope, float clamp);
    int  (*rend_set_depth_clip_mode)(rn_m2v_rt_rend_enc *enc, uint32_t mode, char *err, size_t errlen);
    int  (*rend_set_triangle_fill_mode)(rn_m2v_rt_rend_enc *enc, uint32_t mode, char *err, size_t errlen);
    int  (*rend_set_provoking_vertex)(rn_m2v_rt_rend_enc *enc, uint32_t mode, char *err, size_t errlen);
    void (*rend_set_line_width)(rn_m2v_rt_rend_enc *enc, float width);
    int  (*rend_set_sampler_lod)(rn_m2v_rt_rend_enc *enc, uint32_t stage, uint32_t slot, rn_m2v_rt_sampler *samp, float lod_min, float lod_max, char *err, size_t errlen);
    int  (*rend_set_viewports)(rn_m2v_rt_rend_enc *enc, const rn_m2v_rt_viewport *vps, uint32_t count, char *err, size_t errlen);
    int  (*rend_set_scissors)(rn_m2v_rt_rend_enc *enc, const rn_m2v_rt_scissor *rects, uint32_t count, char *err, size_t errlen);
    int  (*rend_texture_barrier)(rn_m2v_rt_rend_enc *enc, char *err, size_t errlen);
    int  (*rend_memory_barrier)(rn_m2v_rt_rend_enc *enc, uint32_t scope, uint32_t after_stages, uint32_t before_stages, char *err, size_t errlen);
    int  (*rend_set_vertex_buffer_stride)(rn_m2v_rt_rend_enc *enc, uint32_t slot, rn_m2v_rt_buffer *buf, uint64_t offset, uint64_t stride, char *err, size_t errlen);
    int  (*rend_set_vertex_buffer_offset_stride)(rn_m2v_rt_rend_enc *enc, uint32_t slot, uint64_t offset, uint64_t stride, char *err, size_t errlen);
    int  (*rend_set_vertex_bytes_stride)(rn_m2v_rt_rend_enc *enc, uint32_t slot, const void *data, size_t len, uint64_t stride, char *err, size_t errlen);
    int  (*rend_set_color_store_action)(rn_m2v_rt_rend_enc *enc, uint32_t slot, uint32_t store_action, char *err, size_t errlen);
    int  (*rend_set_depth_store_action)(rn_m2v_rt_rend_enc *enc, uint32_t store_action, char *err, size_t errlen);
    int  (*rend_set_stencil_store_action)(rn_m2v_rt_rend_enc *enc, uint32_t store_action, char *err, size_t errlen);
    int  (*rend_update_fence)(rn_m2v_rt_rend_enc *enc, rn_m2v_rt_fence *fence, uint32_t after_stages, char *err, size_t errlen);
    int  (*rend_wait_fence)(rn_m2v_rt_rend_enc *enc, rn_m2v_rt_fence *fence, uint32_t before_stages, char *err, size_t errlen);

    int  (*blit_copy_buf_to_tex_opt)(rn_m2v_rt_blit_enc *enc, rn_m2v_rt_buffer *src, uint64_t src_off, uint64_t src_bpr, uint64_t src_bpi, uint32_t w, uint32_t h, uint32_t d, rn_m2v_rt_texture *dst, uint32_t dst_slice, uint32_t dst_level, uint32_t dx, uint32_t dy, uint32_t dz, uint32_t options, char *err, size_t errlen);
    int  (*blit_copy_tex_to_buf_opt)(rn_m2v_rt_blit_enc *enc, rn_m2v_rt_texture *src, uint32_t src_slice, uint32_t src_level, uint32_t sx, uint32_t sy, uint32_t sz, uint32_t w, uint32_t h, uint32_t d, rn_m2v_rt_buffer *dst, uint64_t dst_off, uint64_t dst_bpr, uint64_t dst_bpi, uint32_t options, char *err, size_t errlen);
    int  (*blit_update_fence)(rn_m2v_rt_blit_enc *enc, rn_m2v_rt_fence *fence, char *err, size_t errlen);
    int  (*blit_wait_fence)(rn_m2v_rt_blit_enc *enc, rn_m2v_rt_fence *fence, char *err, size_t errlen);

    // ABI v12 additions
    rn_m2v_rt_comp_enc *(*comp_begin_type)(rn_m2v_rt_cb *cb, uint32_t is_concurrent, char *err, size_t errlen);
    int (*compute_pso_info)(const rn_m2v_rt_compute_pso *pso, uint32_t *max_threads, uint32_t *exec_width, uint32_t *static_tg, uint8_t *uses_simd);
} rn_m2v_rt_api;

#ifdef __cplusplus
}
#endif
