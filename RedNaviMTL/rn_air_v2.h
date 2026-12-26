// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// C ABI seam for metal2vulkan 0.2.0 (Set 1 identity bindless heap, native Rust AIR front end:
// no libLLVM.dylib, no libSPIRV-Tools.dylib). Loaded dynamically via dlopen.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RN_AIR_V2_ABI_VERSION 1
#define RN_AIR_V2_MAX_SET0_BINDINGS 64
#define RN_AIR_V2_MAX_PUSH_FIELDS 128
#define RN_AIR_V2_MAX_SPEC_ENTRIES 64
#define RN_AIR_V2_MAX_PUSH_RANGES 4

// Metal stage enum (matches metal2vulkan::pipeline::Stage)
enum {
    RN_AIR_V2_STAGE_VERTEX   = 0,
    RN_AIR_V2_STAGE_FRAGMENT = 1,
    RN_AIR_V2_STAGE_KERNEL   = 2,
};

// Metal slot class (matches metal2vulkan::pipeline::SlotClass)
enum {
    RN_AIR_V2_SLOT_BUFFER  = 0,
    RN_AIR_V2_SLOT_TEXTURE = 1,
    RN_AIR_V2_SLOT_SAMPLER = 2,
};

// Push field kind (subset of metal2vulkan::pipeline::PushField)
enum {
    RN_AIR_V2_PF_UNKNOWN              = 0,
    RN_AIR_V2_PF_ARG_TABLE_ADDR       = 1,  // u64: BDA of stage's ArgumentTable buffer
    RN_AIR_V2_PF_DISPATCH_REGION      = 2,  // 32 bytes: region_bytes(base, threads, tpt)
    RN_AIR_V2_PF_SLOT_GUEST_BASE      = 3,  // u64: Buffer(gpuAddr + off - 2^31) or Texture/Sampler gpuResourceID
    RN_AIR_V2_PF_SLOT_BOUNDS          = 4,  // uvec2 (8 bytes): [bind_offset, buffer_len]
    RN_AIR_V2_PF_SLOT_BIND_OFFSET     = 5,  // u32: residual bind offset for Set 0 storage buffer
    RN_AIR_V2_PF_ZERO_ADDRESS         = 6,  // u64: BDA of 64-byte zero buffer
    RN_AIR_V2_PF_CONSTEXPR_SAMPLER    = 7,  // u32: Set 1 sampler index (sampler_desc holds VkSampler params)
    RN_AIR_V2_PF_CONSTANT_DATA_ADDR   = 8,  // u64: BDA of stage's constant_data buffer
    RN_AIR_V2_PF_TEXTURE_LEVELS       = 9,  // u32: texture mipmap level count
    RN_AIR_V2_PF_TEXTURE_LEVEL_BASE   = 10, // u32: Set 1 storage level run base index
    RN_AIR_V2_PF_TEXTURE_SIZE         = 11, // u32: texture buffer width / size
    RN_AIR_V2_PF_VERTEX_BUFFER_STRIDE = 12, // u32: vertex buffer stride for slot_index
    RN_AIR_V2_PF_TAIL_WORD            = 13, // u32: zero
    RN_AIR_V2_PF_FETCHED_COLOR        = 14, // u32: Set 1 sampled-image index for attachment fetch
    RN_AIR_V2_PF_VIEWPORT_COUNT       = 15, // u32: active viewport count (1)
    RN_AIR_V2_PF_RT_ARRAY_LEN         = 16, // u32: render target array length (1)
};

// Specialization constant key kind (matches metal2vulkan::pipeline::SpecKey)
enum {
    RN_AIR_V2_SPEC_UNKNOWN          = 0,
    RN_AIR_V2_SPEC_LOCAL_SIZE_X     = 1,
    RN_AIR_V2_SPEC_LOCAL_SIZE_Y     = 2,
    RN_AIR_V2_SPEC_LOCAL_SIZE_Z     = 3,
    RN_AIR_V2_SPEC_FLAT_LOCAL_SIZE  = 4,
    RN_AIR_V2_SPEC_MULTI_REGION     = 5,
    RN_AIR_V2_SPEC_TG_LENGTH        = 6,
    RN_AIR_V2_SPEC_SAMPLE_COUNT     = 7,
    RN_AIR_V2_SPEC_DEEP_TG          = 8,
    RN_AIR_V2_SPEC_WG_SIZE_X        = 9,
    RN_AIR_V2_SPEC_WG_SIZE_Y        = 10,
    RN_AIR_V2_SPEC_WG_SIZE_Z        = 11,
    RN_AIR_V2_SPEC_TEXEL_BUF_WORDS  = 12,
    RN_AIR_V2_SPEC_TEXTURE_ROWS     = 13,
    RN_AIR_V2_SPEC_POINT_CLASS      = 14,
    RN_AIR_V2_SPEC_POLYGON_POINTS   = 15,
};

// Plain-data VkSampler creation parameters for a constexpr sampler
typedef struct {
    uint32_t valid;
    uint32_t mag_filter;      // VkFilter (0=NEAREST, 1=LINEAR)
    uint32_t min_filter;      // VkFilter
    uint32_t mipmap_mode;     // VkSamplerMipmapMode (0=NEAREST, 1=LINEAR)
    uint32_t address_u;       // VkSamplerAddressMode
    uint32_t address_v;       // VkSamplerAddressMode
    uint32_t address_w;       // VkSamplerAddressMode
    float    mip_lod_bias;
    uint32_t aniso_enable;
    float    max_anisotropy;
    uint32_t compare_enable;
    uint32_t compare_op;      // VkCompareOp
    float    min_lod;
    float    max_lod;
    uint32_t border_color;    // VkBorderColor
    uint32_t sampler_array;   // 0=plain (binding 2), 1=compare (binding 3), 2=integer (binding 4)
} rn_air_v2_sampler_desc;

typedef struct {
    uint32_t binding;         // binding number in set 0
    uint32_t descriptor_type; // VkDescriptorType (7=STORAGE_BUFFER, 6=UNIFORM_BUFFER)
    uint32_t stage_flags;     // VkShaderStageFlags
    uint32_t stage;           // RN_AIR_V2_STAGE_*
    uint32_t slot_index;      // Metal [[buffer(n)]] index
} rn_air_v2_set0_binding;

typedef struct {
    uint32_t kind;            // RN_AIR_V2_PF_*
    uint32_t stage;           // RN_AIR_V2_STAGE_*
    uint32_t loc_is_argtable; // 0 = push constants, 1 = stage's ArgumentTable buffer
    uint32_t offset;          // byte offset in push block or ArgumentTable
    uint32_t size;            // byte size (4, 8, or 32)
    uint32_t slot_stage;      // RN_AIR_V2_STAGE_* (for SlotRef fields)
    uint32_t slot_class;      // RN_AIR_V2_SLOT_* (for SlotRef fields)
    uint32_t slot_index;      // Metal slot index (or color index / vb index)
    rn_air_v2_sampler_desc constexpr_sampler;
} rn_air_v2_push_field;

typedef struct {
    uint32_t spec_id;
    uint32_t kind;            // RN_AIR_V2_SPEC_*
    uint32_t index;           // TgLength index, etc.
    uint32_t size;            // byte size (4)
    uint64_t default_val;
} rn_air_v2_spec_entry;

typedef struct {
    uint32_t stage_flags;     // VkShaderStageFlags
    uint32_t offset;
    uint32_t size;
} rn_air_v2_push_range;

typedef struct {
    uint32_t *spirv;
    size_t    spirv_bytes;
    uint8_t  *constant_data;
    size_t    constant_data_bytes;
    uint32_t  nspec;
    rn_air_v2_spec_entry specs[RN_AIR_V2_MAX_SPEC_ENTRIES];
    uint32_t  required_subgroup_size; // 0 if none
    uint32_t  stage_flags;            // VkPipelineShaderStageCreateFlags
    uint32_t  argument_table_size;    // byte size of stage's ArgumentTable BDA buffer (0 if none)
    uint32_t  push_offset;
    uint32_t  push_size;
} rn_air_v2_stage_out;

typedef struct {
    uint32_t uses_set1;
    uint32_t uses_set2;
    uint32_t nset0;
    rn_air_v2_set0_binding set0[RN_AIR_V2_MAX_SET0_BINDINGS];
    uint32_t npush_ranges;
    rn_air_v2_push_range push_ranges[RN_AIR_V2_MAX_PUSH_RANGES];
    uint32_t npush_fields;
    rn_air_v2_push_field push_fields[RN_AIR_V2_MAX_PUSH_FIELDS];
    rn_air_v2_stage_out compute; // compute stage (for compile_compute)
    rn_air_v2_stage_out vertex;  // vertex stage (for compile_render)
    rn_air_v2_stage_out fragment;// fragment stage (for compile_render)
    uint32_t has_fragment;
    uint64_t compile_time_us;
    uint32_t nvbindings;
    struct { uint32_t binding, buffer_index, stride, input_rate, divisor; } vbindings[32];
    uint32_t nvattributes;
    struct { uint32_t location, binding, vk_format, offset; } vattributes[32];
} rn_air_v2_pipeline_out;

typedef struct {
    int32_t     index;        // >= 0: by index; < 0: by name
    const char *name;
    uint32_t    data_type;    // MTLDataType raw value
    uint32_t    size;
    const void *data;
} rn_air_v2_const;

typedef struct {
    uint32_t ncolor;
    uint32_t color_formats[8]; // MTLPixelFormat raw values (0 = none)
    uint32_t depth_format;     // MTLPixelFormat raw value (0 = none)
    uint32_t stencil_format;   // MTLPixelFormat raw value (0 = none)
    uint32_t sample_count;     // 1, 2, 4, ...
    // Optional vertex descriptor (MTLVertexDescriptor)
    uint32_t nvattr;
    struct { uint32_t index, format, offset, buffer_index; } vattrs[32];
    uint32_t nvlayout;
    struct { uint32_t buffer_index, stride, step_function, step_rate; } vlayouts[32];
} rn_air_v2_render_desc;

typedef struct rn_air_v2_device rn_air_v2_device;

uint32_t rn_air_v2_abi_version(void);

// Creates a metal2vulkan 0.2.0 Device by querying the live Vulkan physical device.
// enabled_exts: NULL-terminated or count-bounded array of VkDevice extension names enabled by rn_vk.
rn_air_v2_device *rn_air_v2_device_create(
    void *vk_instance,
    void *vk_physical_device,
    void *vk_get_instance_proc_addr,
    uint32_t instance_api_version,
    char *err, size_t errlen);

void rn_air_v2_device_destroy(rn_air_v2_device *dev);

typedef struct {
    const void            *air_bytes;
    size_t                 air_len;
    const char            *entry;
    const char            *specialized_name; // optional (NULL = entry)
    uint32_t               is_private;       // 1 = privateFunctions, 0 = functions/binaryFunctions
    uint32_t               is_binary;        // 1 = binaryFunctions
    const rn_air_v2_const *consts;
    uint32_t               nconsts;
} rn_air_v2_linked_fn;

int rn_air_v2_compile_compute_linked(
    rn_air_v2_device *dev,
    const void *air_bytes, size_t air_len,
    const char *entry,
    const rn_air_v2_const *consts, uint32_t nconsts,
    const rn_air_v2_linked_fn *linked, uint32_t nlinked,
    rn_air_v2_pipeline_out *out,
    char *err, size_t errlen);

int rn_air_v2_compile_compute(
    rn_air_v2_device *dev,
    const void *air_bytes, size_t air_len,
    const char *entry,
    const rn_air_v2_const *consts, uint32_t nconsts,
    rn_air_v2_pipeline_out *out,
    char *err, size_t errlen);

int rn_air_v2_compile_render(
    rn_air_v2_device *dev,
    const void *vs_air, size_t vs_len, const char *vs_entry,
    const rn_air_v2_const *vs_consts, uint32_t vs_nconsts,
    const void *fs_air, size_t fs_len, const char *fs_entry,
    const rn_air_v2_const *fs_consts, uint32_t fs_nconsts,
    const rn_air_v2_render_desc *rdesc,
    rn_air_v2_pipeline_out *out,
    char *err, size_t errlen);

void rn_air_v2_pipeline_free(rn_air_v2_pipeline_out *out);

// Helpers backed directly by metal2vulkan 0.2.0 (zero duplicated packing logic in C)
int rn_air_v2_region_bytes(const uint32_t base[3], const uint32_t threads[3], const uint32_t tpt[3], int nonuniform, uint8_t out32[32]);
uint64_t rn_air_v2_texture_resource_id(uint32_t slot_index, uint32_t mtl_pixel_format);
uint64_t rn_air_v2_sampler_resource_id(uint32_t slot_index, uint32_t min_linear, uint32_t mag_linear, uint32_t mip_filter,
                                       uint32_t addr_u, uint32_t addr_v, uint32_t addr_w, uint32_t pixel_coords,
                                       uint32_t border_color, uint32_t compare_fn, uint32_t max_aniso);

#ifdef __cplusplus
}
#endif
