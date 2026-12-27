// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Runtime loader for librn_m2v_runtime.dylib (opt-in via RN_M2V_RT=1).
#include "rn_m2v_rt_loader.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static pthread_mutex_t g_rt_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_rt_state = 0; // 0=uninit, 1=ready, -1=failed
static char g_rt_err[512];
static rn_m2v_rt_api g_rt_api;
static rn_m2v_rt_device *g_rt_dev = NULL;
static char g_vk_dir[1024];
static char g_cache_dir[512];
static void *g_icd_handle = NULL;

int rn_m2v_rt_enabled(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("RN_M2V_RT");
        if (e && e[0] == '0') v = 0;
        else if (e && e[0] == '1') v = 1;
        else v = (access("/Users/Shared/rednavi-m2v-rt", F_OK) == 0) ? 1 : 0;
    }
    return v;
}

static void find_vk_dir(char *out, size_t outlen) {
    const char *env_dir = getenv("RN_VK_DIR");
    if (env_dir && env_dir[0]) {
        snprintf(out, outlen, "%s", env_dir);
        return;
    }
    Dl_info dli;
    if (dladdr((const void *)rn_m2v_rt_enabled, &dli) && dli.dli_fname) {
        char tmp[1024];
        snprintf(tmp, sizeof(tmp), "%s", dli.dli_fname);
        char *macos = strstr(tmp, "/Contents/MacOS/");
        if (macos) {
            *macos = '\0';
            snprintf(out, outlen, "%s/Contents/Resources/vk", tmp);
            if (access(out, R_OK) == 0) return;
        }
    }
    snprintf(out, outlen, "/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk");
}

#define LOAD_SYM(field, sym) do { \
    void *_p = dlsym(h, sym); \
    if (!_p) { \
        snprintf(g_rt_err, sizeof(g_rt_err), "missing symbol %s", sym); \
        return -1; \
    } \
    memcpy(&g_rt_api.field, &_p, sizeof(_p)); \
} while (0)

#define LOAD_OPT_SYM(field, sym) do { \
    void *_p = dlsym(h, sym); \
    if (_p) memcpy(&g_rt_api.field, &_p, sizeof(_p)); \
    else g_rt_api.field = NULL; \
} while (0)

static int load_all_syms(void *h, uint32_t abi) {
    LOAD_SYM(abi_version, "rn_m2v_rt_abi_version");
    LOAD_SYM(device_open, "rn_m2v_rt_device_open");
    LOAD_SYM(device_destroy, "rn_m2v_rt_device_destroy");
    LOAD_SYM(device_name, "rn_m2v_rt_device_name");

    LOAD_SYM(heap_create, "rn_m2v_rt_heap_create");
    LOAD_SYM(heap_destroy, "rn_m2v_rt_heap_destroy");
    LOAD_SYM(heap_length, "rn_m2v_rt_heap_length");
    LOAD_SYM(heap_new_buffer, "rn_m2v_rt_heap_new_buffer");

    LOAD_SYM(buffer_create, "rn_m2v_rt_buffer_create");
    LOAD_SYM(buffer_import_host, "rn_m2v_rt_buffer_import_host");
    LOAD_SYM(buffer_destroy, "rn_m2v_rt_buffer_destroy");
    LOAD_SYM(buffer_contents, "rn_m2v_rt_buffer_contents");
    LOAD_SYM(buffer_gpu_address, "rn_m2v_rt_buffer_gpu_address");
    LOAD_SYM(buffer_did_modify_range, "rn_m2v_rt_buffer_did_modify_range");

    LOAD_SYM(texture_create, "rn_m2v_rt_texture_create");
    LOAD_SYM(texture_import_host, "rn_m2v_rt_texture_import_host");
    LOAD_SYM(texture_import_host_tiled, "rn_m2v_rt_texture_import_host_tiled");
    LOAD_SYM(texture_create_over_buffer, "rn_m2v_rt_texture_create_over_buffer");
    LOAD_SYM(texture_create_tiled_over_buffer, "rn_m2v_rt_texture_create_tiled_over_buffer");
    LOAD_SYM(texture_create_view, "rn_m2v_rt_texture_create_view");
    LOAD_SYM(texture_destroy, "rn_m2v_rt_texture_destroy");
    LOAD_SYM(texture_gpu_resource_id, "rn_m2v_rt_texture_gpu_resource_id");
    LOAD_SYM(texture_replace_region, "rn_m2v_rt_texture_replace_region");
    LOAD_SYM(texture_get_bytes, "rn_m2v_rt_texture_get_bytes");
    LOAD_SYM(texture_did_modify_data, "rn_m2v_rt_texture_did_modify_data");

    LOAD_SYM(sampler_create, "rn_m2v_rt_sampler_create");
    LOAD_SYM(sampler_destroy, "rn_m2v_rt_sampler_destroy");
    LOAD_SYM(sampler_gpu_resource_id, "rn_m2v_rt_sampler_gpu_resource_id");

    LOAD_SYM(compute_pso_create, "rn_m2v_rt_compute_pso_create");
    LOAD_SYM(compute_pso_destroy, "rn_m2v_rt_compute_pso_destroy");
    LOAD_SYM(compute_pso_function_handle, "rn_m2v_rt_compute_pso_function_handle");

    LOAD_SYM(vft_create, "rn_m2v_rt_vft_create");
    LOAD_SYM(vft_set_function, "rn_m2v_rt_vft_set_function");
    LOAD_SYM(vft_destroy, "rn_m2v_rt_vft_destroy");

    LOAD_SYM(render_pso_create, "rn_m2v_rt_render_pso_create");
    LOAD_SYM(render_pso_destroy, "rn_m2v_rt_render_pso_destroy");

    LOAD_SYM(ds_create, "rn_m2v_rt_ds_create");
    LOAD_SYM(ds_destroy, "rn_m2v_rt_ds_destroy");

    LOAD_SYM(cb_create, "rn_m2v_rt_cb_create");
    LOAD_SYM(cb_commit, "rn_m2v_rt_cb_commit");
    LOAD_SYM(cb_wait, "rn_m2v_rt_cb_wait");
    LOAD_SYM(cb_commit_and_wait, "rn_m2v_rt_cb_commit_and_wait");
    LOAD_SYM(cb_destroy, "rn_m2v_rt_cb_destroy");

    LOAD_SYM(comp_begin, "rn_m2v_rt_comp_begin");
    LOAD_SYM(comp_set_pso, "rn_m2v_rt_comp_set_pso");
    LOAD_SYM(comp_set_buffer, "rn_m2v_rt_comp_set_buffer");
    LOAD_SYM(comp_set_bytes, "rn_m2v_rt_comp_set_bytes");
    LOAD_SYM(comp_set_texture, "rn_m2v_rt_comp_set_texture");
    LOAD_SYM(comp_set_sampler, "rn_m2v_rt_comp_set_sampler");
    LOAD_SYM(comp_set_vft, "rn_m2v_rt_comp_set_vft");
    LOAD_SYM(comp_set_tg_len, "rn_m2v_rt_comp_set_tg_len");
    LOAD_SYM(comp_dispatch_threads, "rn_m2v_rt_comp_dispatch_threads");
    LOAD_SYM(comp_dispatch_threadgroups, "rn_m2v_rt_comp_dispatch_threadgroups");
    LOAD_SYM(comp_end, "rn_m2v_rt_comp_end");

    LOAD_SYM(rend_begin, "rn_m2v_rt_rend_begin");
    LOAD_SYM(rend_set_pso, "rn_m2v_rt_rend_set_pso");
    LOAD_SYM(rend_set_ds, "rn_m2v_rt_rend_set_ds");
    LOAD_SYM(rend_set_cull, "rn_m2v_rt_rend_set_cull");
    LOAD_SYM(rend_set_winding, "rn_m2v_rt_rend_set_winding");
    LOAD_SYM(rend_set_viewport, "rn_m2v_rt_rend_set_viewport");
    LOAD_SYM(rend_set_scissor, "rn_m2v_rt_rend_set_scissor");
    LOAD_SYM(rend_set_blend_color, "rn_m2v_rt_rend_set_blend_color");
    LOAD_SYM(rend_set_stencil_ref, "rn_m2v_rt_rend_set_stencil_ref");
    LOAD_SYM(rend_set_buffer, "rn_m2v_rt_rend_set_buffer");
    LOAD_SYM(rend_set_bytes, "rn_m2v_rt_rend_set_bytes");
    LOAD_SYM(rend_set_texture, "rn_m2v_rt_rend_set_texture");
    LOAD_SYM(rend_set_sampler, "rn_m2v_rt_rend_set_sampler");
    LOAD_SYM(rend_draw, "rn_m2v_rt_rend_draw");
    LOAD_SYM(rend_draw_indexed, "rn_m2v_rt_rend_draw_indexed");
    LOAD_SYM(rend_end, "rn_m2v_rt_rend_end");

    LOAD_SYM(blit_begin, "rn_m2v_rt_blit_begin");
    LOAD_SYM(blit_copy_buf, "rn_m2v_rt_blit_copy_buf");
    LOAD_SYM(blit_fill_buf, "rn_m2v_rt_blit_fill_buf");
    LOAD_SYM(blit_copy_tex, "rn_m2v_rt_blit_copy_tex");
    LOAD_SYM(blit_copy_buf_to_tex, "rn_m2v_rt_blit_copy_buf_to_tex");
    LOAD_SYM(blit_copy_tex_to_buf, "rn_m2v_rt_blit_copy_tex_to_buf");
    LOAD_SYM(blit_gen_mips, "rn_m2v_rt_blit_gen_mips");
    LOAD_SYM(blit_sync_buf, "rn_m2v_rt_blit_sync_buf");
    LOAD_SYM(blit_sync_tex, "rn_m2v_rt_blit_sync_tex");
    LOAD_SYM(blit_end, "rn_m2v_rt_blit_end");

    if (abi >= 7u) {
        LOAD_SYM(cb_commit_async, "rn_m2v_rt_cb_commit_async");
        LOAD_SYM(metrics, "rn_m2v_rt_metrics");
    } else {
        LOAD_OPT_SYM(cb_commit_async, "rn_m2v_rt_cb_commit_async");
        LOAD_OPT_SYM(metrics, "rn_m2v_rt_metrics");
    }
    if (abi >= 8u) {
        LOAD_SYM(texture_create_over_buffer_ex, "rn_m2v_rt_texture_create_over_buffer_ex");
        LOAD_SYM(texture_in_place, "rn_m2v_rt_texture_in_place");
    } else {
        LOAD_OPT_SYM(texture_create_over_buffer_ex, "rn_m2v_rt_texture_create_over_buffer_ex");
        LOAD_OPT_SYM(texture_in_place, "rn_m2v_rt_texture_in_place");
    }
    if (abi >= 10u) {
        LOAD_SYM(cb_send_now, "rn_m2v_rt_cb_send_now");
    } else {
        LOAD_OPT_SYM(cb_send_now, "rn_m2v_rt_cb_send_now");
    }
    if (abi >= 11u) {
        LOAD_SYM(buffer_import_vram_fd, "rn_m2v_rt_buffer_import_vram_fd");
        LOAD_SYM(device_caps, "rn_m2v_rt_device_caps");
        LOAD_SYM(fence_create, "rn_m2v_rt_fence_create");
        LOAD_SYM(fence_destroy, "rn_m2v_rt_fence_destroy");
        LOAD_SYM(comp_memory_barrier, "rn_m2v_rt_comp_memory_barrier");
        LOAD_SYM(comp_update_fence, "rn_m2v_rt_comp_update_fence");
        LOAD_SYM(comp_wait_fence, "rn_m2v_rt_comp_wait_fence");
        LOAD_SYM(rend_set_primitive_restart, "rn_m2v_rt_rend_set_primitive_restart");
        LOAD_SYM(rend_set_depth_bias, "rn_m2v_rt_rend_set_depth_bias");
        LOAD_SYM(rend_set_depth_clip_mode, "rn_m2v_rt_rend_set_depth_clip_mode");
        LOAD_SYM(rend_set_triangle_fill_mode, "rn_m2v_rt_rend_set_triangle_fill_mode");
        LOAD_SYM(rend_set_provoking_vertex, "rn_m2v_rt_rend_set_provoking_vertex");
        LOAD_SYM(rend_set_line_width, "rn_m2v_rt_rend_set_line_width");
        LOAD_SYM(rend_set_sampler_lod, "rn_m2v_rt_rend_set_sampler_lod");
        LOAD_SYM(rend_set_viewports, "rn_m2v_rt_rend_set_viewports");
        LOAD_SYM(rend_set_scissors, "rn_m2v_rt_rend_set_scissors");
        LOAD_SYM(rend_texture_barrier, "rn_m2v_rt_rend_texture_barrier");
        LOAD_SYM(rend_memory_barrier, "rn_m2v_rt_rend_memory_barrier");
        LOAD_SYM(rend_set_vertex_buffer_stride, "rn_m2v_rt_rend_set_vertex_buffer_stride");
        LOAD_SYM(rend_set_vertex_buffer_offset_stride, "rn_m2v_rt_rend_set_vertex_buffer_offset_stride");
        LOAD_SYM(rend_set_vertex_bytes_stride, "rn_m2v_rt_rend_set_vertex_bytes_stride");
        LOAD_SYM(rend_set_color_store_action, "rn_m2v_rt_rend_set_color_store_action");
        LOAD_SYM(rend_set_depth_store_action, "rn_m2v_rt_rend_set_depth_store_action");
        LOAD_SYM(rend_set_stencil_store_action, "rn_m2v_rt_rend_set_stencil_store_action");
        LOAD_SYM(rend_update_fence, "rn_m2v_rt_rend_update_fence");
        LOAD_SYM(rend_wait_fence, "rn_m2v_rt_rend_wait_fence");
        LOAD_SYM(blit_copy_buf_to_tex_opt, "rn_m2v_rt_blit_copy_buf_to_tex_opt");
        LOAD_SYM(blit_copy_tex_to_buf_opt, "rn_m2v_rt_blit_copy_tex_to_buf_opt");
        LOAD_SYM(blit_update_fence, "rn_m2v_rt_blit_update_fence");
        LOAD_SYM(blit_wait_fence, "rn_m2v_rt_blit_wait_fence");
    }
    if (abi >= 12u) {
        LOAD_SYM(comp_begin_type, "rn_m2v_rt_comp_begin_type");
        LOAD_SYM(compute_pso_info, "rn_m2v_rt_compute_pso_info");
    }
    return 0;
}

int rn_m2v_rt_init(const rn_m2v_rt_api **out_api, rn_m2v_rt_device **out_dev,
                   char *err, size_t errlen) {
    pthread_mutex_lock(&g_rt_mu);
    if (g_rt_state == 0) {
        find_vk_dir(g_vk_dir, sizeof(g_vk_dir));
        const char *vkdir = g_vk_dir;

        char icd[1200];
        snprintf(icd, sizeof(icd), "%s/rn_icd.json", vkdir);
        if (!getenv("VK_ICD_FILENAMES") && access(icd, R_OK) == 0) {
            setenv("VK_ICD_FILENAMES", icd, 0);
        }

        char icdlib[1200];
        snprintf(icdlib, sizeof(icdlib), "%s/libvulkan_radeon.dylib", vkdir);
        if (access(icdlib, R_OK) == 0) {
            setenv("RN_M2V_VK_ICD", icdlib, 0);
        }
        setenv("MESA_SHADER_CACHE_DISABLE", "true", 0);
        if (!getenv("RADV_DEBUG")) {
            const char *pn = getprogname();
            const int is_comp = (pn && (strcmp(pn, "WindowServer") == 0 || strcmp(pn, "loginwindow") == 0));
            const int force_dcc = (access("/Users/Shared/rednavi-dcc", F_OK) == 0);
            const int force_nodcc = (access("/Users/Shared/rednavi-nodcc", F_OK) == 0);
            if ((is_comp && !force_dcc) || force_nodcc) {
                setenv("RADV_DEBUG", "nodcc,nofastclears", 0);
            }
        }

        char vklib[1200];
        snprintf(vklib, sizeof(vklib), "%s/libvulkan.1.dylib", vkdir);
        if (access(vklib, R_OK) == 0) {
            setenv("RN_M2V_VK_LOADER", vklib, 0);
            (void)dlopen(vklib, RTLD_NOW | RTLD_GLOBAL);
        }

        const char *rt_override = getenv("RN_M2V_RT_LIB");
        char rtlib[1200];
        if (rt_override && rt_override[0]) {
            snprintf(rtlib, sizeof(rtlib), "%s", rt_override);
        } else {
            snprintf(rtlib, sizeof(rtlib), "%s/librn_m2v_runtime.dylib", vkdir);
        }

        void *h = dlopen(rtlib, RTLD_NOW | RTLD_LOCAL);
        if (!h) {
            snprintf(g_rt_err, sizeof(g_rt_err), "dlopen(%s): %s", rtlib, dlerror());
            g_rt_state = -1;
        } else {
            uint32_t (*abi_fn)(void) = NULL;
            void *_abi_p = dlsym(h, "rn_m2v_rt_abi_version");
            if (_abi_p) memcpy(&abi_fn, &_abi_p, sizeof(_abi_p));
            uint32_t abi = abi_fn ? abi_fn() : 0u;
            if (!abi_fn) {
                snprintf(g_rt_err, sizeof(g_rt_err), "missing symbol rn_m2v_rt_abi_version");
                g_rt_state = -1;
            } else if (abi != RN_M2V_RT_ABI_VERSION) {
                snprintf(g_rt_err, sizeof(g_rt_err), "ABI mismatch: got %u expected %u",
                         abi, RN_M2V_RT_ABI_VERSION);
                g_rt_state = -1;
            } else if (load_all_syms(h, abi) != 0) {
                g_rt_state = -1;
            }
        }
        if (g_rt_state == 0) {
            static char uid_cache[256];
            const char *cache_dir = getenv("RN_M2V_RT_CACHE");
            if (!cache_dir || !cache_dir[0]) {
                const int euid = (int)geteuid();
                const char *bases[3] = { "/Users/Shared/rednavi-m2v-cache", "/private/var/tmp/rednavi-m2v-cache", "/tmp/rednavi-m2v-cache" };
                for (int bi = 0; bi < 3 && !cache_dir; bi++) {
                    (void)mkdir(bases[bi], 0777);
                    snprintf(uid_cache, sizeof(uid_cache), "%s/u%d", bases[bi], euid);
                    (void)mkdir(uid_cache, 0755);
                    if (faccessat(AT_FDCWD, uid_cache, W_OK | X_OK, AT_EACCESS) == 0) {
                        cache_dir = uid_cache;
                    }
                }
                if (!cache_dir) {
                    char darwin_cache[220];
                    if (confstr(_CS_DARWIN_USER_CACHE_DIR, darwin_cache, sizeof(darwin_cache)) > 0) {
                        snprintf(uid_cache, sizeof(uid_cache), "%s/rednavi-m2v-cache", darwin_cache);
                        (void)mkdir(uid_cache, 0755);
                        if (faccessat(AT_FDCWD, uid_cache, W_OK | X_OK, AT_EACCESS) == 0) {
                            cache_dir = uid_cache;
                        }
                    }
                }
                if (!cache_dir) {
                    snprintf(uid_cache, sizeof(uid_cache), "/Users/Shared/rednavi-m2v-cache/u%d", euid);
                    if (faccessat(AT_FDCWD, uid_cache, R_OK | X_OK, AT_EACCESS) == 0) {
                        cache_dir = uid_cache;
                    }
                }
            }
            if (cache_dir && cache_dir[0]) {
                snprintf(g_cache_dir, sizeof(g_cache_dir), "%s", cache_dir);
            } else {
                g_cache_dir[0] = '\0';
            }
            g_rt_dev = g_rt_api.device_open(cache_dir, g_rt_err, sizeof(g_rt_err));
            if (!g_rt_dev) {
                g_rt_state = -1;
            } else {
                g_rt_state = 1;
            }
        }
    }
    int ok = (g_rt_state == 1);
    if (ok) {
        if (out_api) *out_api = &g_rt_api;
        if (out_dev) *out_dev = g_rt_dev;
    } else if (err && errlen > 0) {
        snprintf(err, errlen, "%s", g_rt_err);
    }
    pthread_mutex_unlock(&g_rt_mu);
    return ok ? 0 : -1;
}

const rn_m2v_rt_api *rn_m2v_rt_get_api(void) {
    return (g_rt_state == 1) ? &g_rt_api : NULL;
}

rn_m2v_rt_device *rn_m2v_rt_get_device(void) {
    return (g_rt_state == 1) ? g_rt_dev : NULL;
}

const char *rn_m2v_rt_get_cache_dir(void) {
    return g_cache_dir[0] ? g_cache_dir : NULL;
}

void *rn_m2v_rt_icd_symbol(const char *name) {
    if (!name || !name[0]) return NULL;
    pthread_mutex_lock(&g_rt_mu);
    if (!g_icd_handle) {
        if (!g_vk_dir[0]) find_vk_dir(g_vk_dir, sizeof(g_vk_dir));
        char icdlib[1200];
        snprintf(icdlib, sizeof(icdlib), "%s/libvulkan_radeon.dylib", g_vk_dir);
        g_icd_handle = dlopen(icdlib, RTLD_NOLOAD | RTLD_LAZY);
        if (!g_icd_handle) g_icd_handle = dlopen(icdlib, RTLD_LAZY | RTLD_LOCAL);
    }
    void *sym = g_icd_handle ? dlsym(g_icd_handle, name) : NULL;
    pthread_mutex_unlock(&g_rt_mu);
    return sym;
}
