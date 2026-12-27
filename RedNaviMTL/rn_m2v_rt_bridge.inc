// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// In-process metal2vulkan-runtime backend bridge (opt-in via RN_M2V_RT=1).
// Included by RedNaviMTL/compute.m; keeps the default legacy path untouched.

#include "../RedNavi/rn_uapi.h"

static uint32_t rn_rt_cached_device_caps(const rn_m2v_rt_api *api, rn_m2v_rt_device *rtdev, rn_m2v_rt_device_caps *out) {
    static dispatch_once_t once;
    static rn_m2v_rt_device_caps s_caps;
    static uint32_t s_flags;
    dispatch_once(&once, ^{
        if (api && rtdev && api->device_caps) {
            s_flags = api->device_caps(rtdev, &s_caps);
        }
    });
    if (out) *out = s_caps;
    return s_flags;
}

static inline BOOL rn_rt_ensure(const rn_m2v_rt_api **out_api, rn_m2v_rt_device **out_dev, NSString **why) {
    char err[512] = "";
    if (rn_m2v_rt_init(out_api, out_dev, err, sizeof(err)) != 0) {
        if (why) *why = [NSString stringWithFormat:@"metal2vulkan-runtime init failed: %s", err];
        static atomic_int said;
        if (atomic_fetch_add(&said, 1) < 4) rn_log("m2v-rt: init failed: %s", err);
        return NO;
    }
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const rn_m2v_rt_api *a = rn_m2v_rt_get_api();
        rn_m2v_rt_device *d = rn_m2v_rt_get_device();
        rn_log("m2v-rt: active in-process runtime on '%s' (cache=%s)",
               (a && d) ? a->device_name(d) : "?",
               rn_m2v_rt_get_cache_dir() ? rn_m2v_rt_get_cache_dir() : "(none)");
    });
    return YES;
}

static inline uint32_t rn_rt_storage_mode_from_opts(MTLResourceOptions o) {
    const NSUInteger sm = o & MTLResourceStorageModeMask;
    if (sm == MTLResourceStorageModeManaged) return 1;
    if (sm == MTLResourceStorageModePrivate) return 2;
    return 0; // Shared
}

static inline uint32_t rn_rt_storage_mode(MTLStorageMode sm) {
    if (sm == MTLStorageModeManaged) return 1;
    if (sm == MTLStorageModePrivate) return 2;
    return 0; // Shared
}

static inline void rn_rt_tex_desc_from_mtl(MTLTextureDescriptor *desc, rn_m2v_rt_tex_desc *out, BOOL forceShared) {
    memset(out, 0, sizeof(*out));
    out->texture_type = (uint32_t)desc.textureType;
    out->pixel_format = (uint32_t)desc.pixelFormat;
    out->width = (uint32_t)MAX((NSUInteger)1, desc.width);
    out->height = (uint32_t)MAX((NSUInteger)1, desc.height);
    out->depth = (uint32_t)MAX((NSUInteger)1, desc.depth);
    out->mipmap_levels = (uint32_t)MAX((NSUInteger)1, desc.mipmapLevelCount);
    out->sample_count = (uint32_t)MAX((NSUInteger)1, desc.sampleCount);
    out->array_length = (uint32_t)MAX((NSUInteger)1, desc.arrayLength);
    out->usage = (uint32_t)desc.usage;
    out->storage_mode = forceShared ? 0u : rn_rt_storage_mode(desc.storageMode);
    if ([desc respondsToSelector:@selector(swizzle)]) {
        MTLTextureSwizzleChannels sw = desc.swizzle;
        // Metal's default swizzle is (Red=2, Green=3, Blue=4, Alpha=5); pass raw enum values.
        out->swizzle[0] = (uint8_t)sw.red;
        out->swizzle[1] = (uint8_t)sw.green;
        out->swizzle[2] = (uint8_t)sw.blue;
        out->swizzle[3] = (uint8_t)sw.alpha;
    }
}

static void rn_rt_pf_block_geom(MTLPixelFormat pf, uint32_t *outBw, uint32_t *outBh, uint32_t *outBsz) {
    uint32_t bw = 1u, bh = 1u, bsz = 0u;
    switch ((uint32_t)pf) {
    case 130: case 131: /* BC1 */
    case 140: case 141: /* BC4 */
    case 170: case 172: /* EAC R11 */
    case 180: case 181: case 182: case 183: /* ETC2 RGB8 / A1 */
        bw = 4u; bh = 4u; bsz = 8u; break;
    case 132: case 133: /* BC2 */
    case 134: case 135: /* BC3 */
    case 142: case 143: /* BC5 */
    case 150: case 151: /* BC6H */
    case 152: case 153: /* BC7 */
    case 174: case 176: /* EAC RG11 */
    case 178: case 179: /* EAC RGBA8 */
        bw = 4u; bh = 4u; bsz = 16u; break;
    case 186: case 204: case 222: bw = 4u;  bh = 4u;  bsz = 16u; break;
    case 187: case 205: case 223: bw = 5u;  bh = 4u;  bsz = 16u; break;
    case 188: case 206: case 224: bw = 5u;  bh = 5u;  bsz = 16u; break;
    case 189: case 207: case 225: bw = 6u;  bh = 5u;  bsz = 16u; break;
    case 190: case 208: case 226: bw = 6u;  bh = 6u;  bsz = 16u; break;
    case 192: case 210: case 228: bw = 8u;  bh = 5u;  bsz = 16u; break;
    case 193: case 211: case 229: bw = 8u;  bh = 6u;  bsz = 16u; break;
    case 194: case 212: case 230: bw = 8u;  bh = 8u;  bsz = 16u; break;
    case 195: case 213: case 231: bw = 10u; bh = 5u;  bsz = 16u; break;
    case 196: case 214: case 232: bw = 10u; bh = 6u;  bsz = 16u; break;
    case 197: case 215: case 233: bw = 10u; bh = 8u;  bsz = 16u; break;
    case 198: case 216: case 234: bw = 10u; bh = 10u; bsz = 16u; break;
    case 199: case 217: case 235: bw = 12u; bh = 10u; bsz = 16u; break;
    case 200: case 218: case 236: bw = 12u; bh = 12u; bsz = 16u; break;
    default: break;
    }
    *outBw = bw; *outBh = bh; *outBsz = bsz;
}
static uint64_t rn_rt_region_byte_span_pf(MTLRegion r, NSUInteger bpr, NSUInteger bpi, unsigned texel, MTLPixelFormat pf) {
    uint32_t bw = 1u, bh = 1u, bsz = 0u;
    rn_rt_pf_block_geom(pf, &bw, &bh, &bsz);
    const uint64_t t = bsz ? (uint64_t)bsz : (texel ? (uint64_t)texel : 4ull);
    const uint64_t w_blk = (MAX((uint64_t)1, (uint64_t)r.size.width) + bw - 1u) / bw;
    const uint64_t h_blk = (MAX((uint64_t)1, (uint64_t)r.size.height) + bh - 1u) / bh;
    const uint64_t d = MAX((uint64_t)1, (uint64_t)r.size.depth);
    const uint64_t row_bytes = w_blk * t;
    const uint64_t eff_bpr = bpr ? (uint64_t)bpr : row_bytes;
    const uint64_t slice_span = (h_blk > 1) ? ((h_blk - 1) * eff_bpr + row_bytes) : row_bytes;
    if (d <= 1) return slice_span;
    const uint64_t eff_bpi = bpi ? (uint64_t)bpi : (eff_bpr * h_blk);
    return (d - 1) * eff_bpi + slice_span;
}

static void rn_rt_async_drain(uint64_t timeout_ms);
static _Atomic uint64_t g_rt_srcraw_skips, g_rt_drain_count;

static inline uint64_t rn_rt_fnv1a_64(uint64_t h, const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ull;
    }
    return h;
}

static inline void rn_rt_drain_if_needed(BOOL *drainedAsync, RedNaviMTLTexture *t, int selfQ) {
    if (drainedAsync && !*drainedAsync && atomic_load(&t->queued_) > selfQ) {
        const uint64_t tDr0 = mach_absolute_time();
        rn_rt_async_drain(0);
        atomic_fetch_add(&g_rt_drain_count, 1);
        __atomic_fetch_add(&rn_vk_fence_ticks, mach_absolute_time() - tDr0, __ATOMIC_RELAXED);
        *drainedAsync = YES;
    }
}

static void rn_rt_sync_iosurface_in(RedNaviMTLTexture *t, BOOL *drainedAsync, int selfQ) {
    if (!t || !t->surf || !t->rtTex || t->zeroCopy) return;
    const uint32_t seed = IOSurfaceGetSeed(t->surf);
    if (t->cardValid && t->surfSeed == seed) return;
    const rn_m2v_rt_api *api = rn_m2v_rt_get_api();
    if (!api) return;
    rn_rt_drain_if_needed(drainedAsync, t, selfQ);
    if (IOSurfaceLock(t->surf, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) return;
    const size_t planes = IOSurfaceGetPlaneCount(t->surf);
    const void *base = planes ? IOSurfaceGetBaseAddressOfPlane(t->surf, t->surfPlane) : IOSurfaceGetBaseAddress(t->surf);
    const size_t bpr = planes ? IOSurfaceGetBytesPerRowOfPlane(t->surf, t->surfPlane) : IOSurfaceGetBytesPerRow(t->surf);
    const size_t h = planes ? IOSurfaceGetHeightOfPlane(t->surf, t->surfPlane) : IOSurfaceGetHeight(t->surf);
    if (base && bpr && h) {
        char err[256] = "";
        const uint64_t total = (uint64_t)bpr * (uint64_t)h;
        api->texture_replace_region(t->rtTex, 0, 0, 0, (uint32_t)t->w, (uint32_t)t->h, 1,
                                    0, 0, base, total, (uint64_t)bpr, 0, err, sizeof(err));
        t->surfSeed = seed;
        t->cardValid = YES;
    }
    IOSurfaceUnlock(t->surf, kIOSurfaceLockReadOnly, NULL);
}

static void rn_rt_sync_iosurface_out(RedNaviMTLTexture *t) {
    if (!t || !t->surf || !t->rtTex || t->zeroCopy) return;
    const rn_m2v_rt_api *api = rn_m2v_rt_get_api();
    if (!api) return;
    if (IOSurfaceLock(t->surf, 0, NULL) != kIOReturnSuccess) return;
    const size_t planes = IOSurfaceGetPlaneCount(t->surf);
    void *base = planes ? IOSurfaceGetBaseAddressOfPlane(t->surf, t->surfPlane) : IOSurfaceGetBaseAddress(t->surf);
    const size_t bpr = planes ? IOSurfaceGetBytesPerRowOfPlane(t->surf, t->surfPlane) : IOSurfaceGetBytesPerRow(t->surf);
    const size_t h = planes ? IOSurfaceGetHeightOfPlane(t->surf, t->surfPlane) : IOSurfaceGetHeight(t->surf);
    if (base && bpr && h) {
        char err[256] = "";
        const uint64_t total = (uint64_t)bpr * (uint64_t)h;
        api->texture_get_bytes(t->rtTex, base, total, (uint64_t)bpr, 0,
                               0, 0, 0, (uint32_t)t->w, (uint32_t)t->h, 1, 0, 0, err, sizeof(err));
    }
    IOSurfaceUnlock(t->surf, 0, NULL);
    t->surfSeed = IOSurfaceGetSeed(t->surf);
    t->cardValid = YES;
}

static void rn_rt_sync_srcraw_in(RedNaviMTLTexture *t, BOOL *drainedAsync, int selfQ) {
    if (!t || !t->rtTex || t->zeroCopy) return;
    const rn_m2v_rt_api *api = rn_m2v_rt_get_api();
    if (!api) return;
    const uint64_t row = (uint64_t)t->w * (t->texel ? (uint64_t)t->texel : 4ull);
    const uint64_t total = (t->h > 1 ? (uint64_t)(t->h - 1) * (uint64_t)t->srcBpr : 0ull) + row;
    if (!row || !total) return;

    const void *uploadPtr = NULL;
    uint8_t *heapCopy = NULL;
    static pthread_mutex_t scratchMu = PTHREAD_MUTEX_INITIALIZER;
    static uint8_t *scratchBuf = NULL;
    static size_t scratchCap = 0;
    BOOL lockedScratch = NO;
    BOOL haveHash = NO;
    uint64_t hash = 0;

    if (t->srcRaw) {
        if (total > (128ull << 20)) return;
        pthread_mutex_lock(&scratchMu);
        lockedScratch = YES;
        if ((size_t)total > scratchCap) {
            uint8_t *nb = (uint8_t *)realloc(scratchBuf, (size_t)total);
            if (!nb) { pthread_mutex_unlock(&scratchMu); return; }
            scratchBuf = nb;
            scratchCap = (size_t)total;
        }
        BOOL ok = rn_copy_from_caller(scratchBuf, t->srcRaw, (size_t)total);
        if (!ok) {
            // Caller memory may have shrunk or been unmapped on a trailing page: copy readable rows safely.
            memset(scratchBuf, 0, (size_t)total);
            NSUInteger copiedRows = 0;
            for (NSUInteger y = 0; y < t->h; y++) {
                if (!rn_copy_from_caller(scratchBuf + y * t->srcBpr, t->srcRaw + y * t->srcBpr, (size_t)row)) break;
                copiedRows++;
            }
            if (copiedRows == 0) {
                pthread_mutex_unlock(&scratchMu);
                return;
            }
        }
        if (total <= 65536ull) {
            uint64_t h = 14695981039346656037ull;
            if ((uint64_t)t->srcBpr == row || t->h <= 1) {
                h = rn_rt_fnv1a_64(h, scratchBuf, (size_t)total);
            } else {
                for (NSUInteger y = 0; y < t->h; y++) {
                    h = rn_rt_fnv1a_64(h, scratchBuf + (size_t)y * (size_t)t->srcBpr, (size_t)row);
                }
            }
            hash = h;
            haveHash = YES;
            if (t->cardValid && t->rtSrcRawHasHash && hash == t->rtSrcRawHash) {
                pthread_mutex_unlock(&scratchMu);
                atomic_fetch_add(&g_rt_srcraw_skips, 1);
                return;
            }
        }
        if (drainedAsync && !*drainedAsync && atomic_load(&t->queued_) > selfQ) {
            heapCopy = (uint8_t *)malloc((size_t)total);
            if (heapCopy) {
                memcpy(heapCopy, scratchBuf, (size_t)total);
                pthread_mutex_unlock(&scratchMu);
                lockedScratch = NO;
                rn_rt_drain_if_needed(drainedAsync, t, selfQ);
                uploadPtr = heapCopy;
            } else {
                rn_rt_drain_if_needed(drainedAsync, t, selfQ);
                uploadPtr = scratchBuf;
            }
        } else {
            uploadPtr = scratchBuf;
        }
    } else if (t->srcBuf && t->srcBuf->rtBuf) {
        const uint8_t *bp = (const uint8_t *)api->buffer_contents(t->srcBuf->rtBuf);
        if (bp) {
            rn_rt_drain_if_needed(drainedAsync, t, selfQ);
            uploadPtr = bp + t->srcOff;
        }
    }
    if (!uploadPtr) {
        if (lockedScratch) pthread_mutex_unlock(&scratchMu);
        if (heapCopy) free(heapCopy);
        return;
    }

    char err[256] = "";
    const int rc = api->texture_replace_region(t->rtTex, 0, 0, 0, (uint32_t)t->w, (uint32_t)t->h, 1,
                                               0, 0, uploadPtr, total, (uint64_t)t->srcBpr, 0, err, sizeof(err));
    if (lockedScratch) pthread_mutex_unlock(&scratchMu);
    if (heapCopy) free(heapCopy);
    if (rc == 0 && haveHash) {
        t->rtSrcRawHash = hash;
        t->rtSrcRawHasHash = YES;
        t->cardValid = YES;
    }

    if (rc != 0) {
        static atomic_int said;
        if (atomic_fetch_add(&said, 1) < 12)
            rn_log("m2v-rt sync_srcraw_in(%lux%lu pf=%lu) failed: %s", (unsigned long)t->w, (unsigned long)t->h, (unsigned long)t->pf, err);
    } else if (t->levels_ > 1) {
        rn_m2v_rt_device *rtdev = rn_m2v_rt_get_device();
        rn_m2v_rt_cb *mcb = rtdev ? api->cb_create(rtdev, err, sizeof(err)) : NULL;
        if (mcb) {
            rn_m2v_rt_blit_enc *mb = api->blit_begin(mcb, err, sizeof(err));
            if (mb) {
                (void)api->blit_gen_mips(mb, t->rtTex, err, sizeof(err));
                api->blit_end(mb);
                (void)api->cb_commit_and_wait(mcb, err, sizeof(err));
            }
            api->cb_destroy(mcb);
        }
    }
}

// ---------------- Direct Display Scanout Bridge (RedNaviAccel2, Pipe 0 + Pipe 1) ----------------
// Resolves rn_bridge_scanout / rn_bridge_scanout_info / rn_bridge_present directly from the
// bundled RADV ICD without opening a legacy rn_vk device, imports each display BAR VRAM slot
// via VK_EXT_external_memory_host (texture_import_host), maintains per-IOSurface persistent
// Private VRAM card copies for CoreDisplay dirty-rect rendering, and blits into a leased
// scanout slot inside the same command buffer submission before committing to RedNaviAccel2.

typedef int (*rn_rt_scanout_fn)(uint32_t, uint32_t *, uint32_t *, uint32_t *, void **, size_t *);
typedef int (*rn_rt_scanout_info_fn)(uint32_t *, uint32_t *, uint32_t *, uint32_t *);
typedef int (*rn_rt_present_fn)(uint32_t, int);

static pthread_mutex_t g_rt_stage_mu = PTHREAD_MUTEX_INITIALIZER;

static rn_rt_present_fn rn_rt_present_sym(void) {
    static rn_rt_present_fn fn;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ fn = (rn_rt_present_fn)rn_m2v_rt_icd_symbol("rn_bridge_present"); });
    return fn;
}

static void rn_rt_stage_id_locked(rn_rt_present_fn present, uint32_t id) {
    static uint32_t last = ~0u;
    if (id != last) {
        present(0xFFFD0000u | (id & 0xFFFFu), 0);
        present(0xFFFC0000u | (id >> 16), 0);
        last = id;
    }
}

static int rn_rt_query_surf_head(uint32_t surfId) {
    if (!surfId) return -1;
    typedef struct { uint32_t id; int8_t head; uint64_t ts; } RNRTSurfHead;
    static RNRTSurfHead cache[64];
    static unsigned nextSlot;
    static mach_timebase_info_data_t tb;
    rn_rt_present_fn present = rn_rt_present_sym();
    if (!present) return -1;
    pthread_mutex_lock(&g_rt_stage_mu);
    if (!tb.denom) mach_timebase_info(&tb);
    const uint64_t now = mach_absolute_time();
    int found = -1;
    for (unsigned i = 0; i < 64; i++) {
        if (cache[i].id == surfId) {
            found = (int)i;
            const uint64_t ttl = (cache[i].head == 0 || cache[i].head == 1) ? 250000000ull : 4000000ull;
            if ((now - cache[i].ts) * tb.numer / tb.denom < ttl) {
                int hd = cache[i].head;
                pthread_mutex_unlock(&g_rt_stage_mu);
                return hd;
            }
            break;
        }
    }
    rn_rt_stage_id_locked(present, surfId);
    int hd = present(0xFFFF0300u, 0);
    if (hd == 0 || hd == 1) {
        const unsigned slot = found >= 0 ? (unsigned)found : (nextSlot++ & 63u);
        cache[slot] = (RNRTSurfHead){surfId, (int8_t)hd, now};
    } else {
        const unsigned slot = found >= 0 ? (unsigned)found : (nextSlot++ & 63u);
        cache[slot] = (RNRTSurfHead){surfId, -1, now};
        hd = -1;
    }
    pthread_mutex_unlock(&g_rt_stage_mu);
    return hd;
}

static BOOL rn_rt_surf_should_present(uint32_t scanId, unsigned head) {
    if (!scanId || head >= 2u) return YES;
    const int kh = rn_rt_query_surf_head(scanId);
    typedef struct { uint32_t id; uint8_t head; uint8_t misses; } RNRTUnpres;
    static RNRTUnpres tab[32];
    static unsigned nextSlot;
    static os_unfair_lock mu = OS_UNFAIR_LOCK_INIT;
    os_unfair_lock_lock(&mu);
    int found = -1;
    for (int i = 0; i < 32; i++) if (tab[i].id == scanId && tab[i].head == head) { found = i; break; }
    if (kh == (int)head) {
        if (found >= 0) tab[found].id = 0;
        os_unfair_lock_unlock(&mu);
        return YES;
    }
    if (found < 0) {
        found = (int)(nextSlot++ & 31u);
        tab[found] = (RNRTUnpres){scanId, (uint8_t)head, 0};
    }
    if (tab[found].misses < 8) tab[found].misses++;
    const BOOL allow = tab[found].misses <= 2;
    os_unfair_lock_unlock(&mu);
    return allow;
}

typedef struct {
    size_t w, h;
    unsigned n, head;
    rn_m2v_rt_buffer  *buf[3];
    uint32_t           pitch[3];
    rn_m2v_rt_texture *cvt;   // lazy Private BGRA8 w x h for BGR10A2 convert + seeding
    int                front; // last slot flipped (-1 unknown), under g_rt_stage_mu
} RNRTScanSet;

static rn_m2v_rt_buffer *rn_rt_import_scanout_buf(const rn_m2v_rt_api *api, rn_m2v_rt_device *rtdev,
                                                  uint32_t sw, uint32_t sh, uint32_t sp, void *cpu, size_t len) {
    if (!cpu || ((uintptr_t)cpu & 4095u) != 0 || sp < sw * 4u || (sp & 3u) != 0 || !sh) {
        rn_log("m2v-rt direct scanout: invalid BAR slot (%ux%u pitch=%u cpu=%p len=%zu)", sw, sh, sp, cpu, len);
        return NULL;
    }
    const uint64_t il = (uint64_t)len & ~4095ull;
    const uint64_t need = (uint64_t)sp * (uint64_t)(sh - 1u) + (uint64_t)sw * 4ull;
    if (il < need) {
        rn_log("m2v-rt direct scanout: BAR slot too small (il=%llu < need=%llu)", (unsigned long long)il, (unsigned long long)need);
        return NULL;
    }
    char err[256] = "";
    rn_m2v_rt_buffer *b = api->buffer_import_host(rtdev, cpu, il, err, sizeof(err));
    if (!b) rn_log("m2v-rt direct scanout: buffer_import_host(%ux%u pitch=%u len=%llu) failed: %s", sw, sh, sp, (unsigned long long)il, err);
    return b;
}

static rn_m2v_rt_texture *rn_rt_scan_cvt(const rn_m2v_rt_api *api, rn_m2v_rt_device *rtdev, RNRTScanSet *ss) {
    if (!api || !rtdev || !ss) return NULL;
    if (ss->cvt) return ss->cvt;
    pthread_mutex_lock(&g_rt_stage_mu);
    if (!ss->cvt) {
        rn_m2v_rt_tex_desc td;
        memset(&td, 0, sizeof(td));
        td.texture_type = MTLTextureType2D;
        td.pixel_format = MTLPixelFormatBGRA8Unorm;
        td.width = (uint32_t)ss->w;
        td.height = (uint32_t)ss->h;
        td.depth = 1;
        td.mipmap_levels = 1;
        td.sample_count = 1;
        td.array_length = 1;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storage_mode = 2; // Private VRAM
        char err[256] = "";
        ss->cvt = api->texture_create(rtdev, &td, err, sizeof(err));
        if (!ss->cvt) rn_log("m2v-rt direct scanout: cvt(%zux%zu) failed: %s", ss->w, ss->h, err);
    }
    rn_m2v_rt_texture *r = ss->cvt;
    pthread_mutex_unlock(&g_rt_stage_mu);
    return r;
}

static bool g_rt_info_valid;
static uint32_t g_rt_info_w, g_rt_info_h, g_rt_info_p, g_rt_info_n;
static uint64_t g_rt_info_ts;
static mach_timebase_info_data_t g_rt_info_tb;
static pthread_mutex_t g_rt_scan_set_mu = PTHREAD_MUTEX_INITIALIZER;

static void rn_rt_scan_info_invalidate(void) {
    pthread_mutex_lock(&g_rt_scan_set_mu);
    g_rt_info_valid = false;
    g_rt_info_ts = 0;
    pthread_mutex_unlock(&g_rt_scan_set_mu);
}

static BOOL rn_rt_nostage(void) {
    static int v = -1;
    static unsigned n;
    if (v < 0 || (n++ & 63u) == 0) v = (access("/Users/Shared/rednavi-nostage", F_OK) == 0) ? 1 : 0;
    return v != 0;
}

static BOOL rn_rt_scanout_dryrun(void) {
    static int v = -1;
    if (v < 0) v = (getenv("RN_M2V_SCANOUT_DRYRUN") != NULL) ? 1 : 0;
    return v != 0;
}

static RNRTScanSet *rn_rt_scan_set(uint32_t surfId, size_t w, size_t h) {
    static RNRTScanSet sets[32];
    static unsigned count;
    static RNRTScanSet *cur0, *cur1;
    pthread_mutex_t *mu_p = &g_rt_scan_set_mu;
    static dispatch_once_t once;
    static rn_rt_scanout_fn scan;
    static rn_rt_scanout_info_fn info;
    dispatch_once(&once, ^{
        if (access("/Users/Shared/rednavi-nodirectscan", F_OK) == 0) {
            rn_log("m2v-rt direct scanout: turned off by /Users/Shared/rednavi-nodirectscan");
            return;
        }
        scan = (rn_rt_scanout_fn)rn_m2v_rt_icd_symbol("rn_bridge_scanout");
        info = (rn_rt_scanout_info_fn)rn_m2v_rt_icd_symbol("rn_bridge_scanout_info");
        if (!scan || !info) rn_log("m2v-rt direct scanout: rn_bridge_scanout not found in RADV ICD");
    });
    const rn_m2v_rt_api *api = rn_m2v_rt_get_api();
    rn_m2v_rt_device *rtdev = rn_m2v_rt_get_device();
    if (!scan || !info || !api || !rtdev) return NULL;

    static bool p1Have;
    static uint32_t p1W, p1H;
    static uint64_t p1NegTs;
    static mach_timebase_info_data_t p1Tb;
    pthread_mutex_lock(mu_p);
    RNRTScanSet *r = NULL;
    if (!g_rt_info_tb.denom) mach_timebase_info(&g_rt_info_tb);
    const uint64_t infoNow = mach_absolute_time();
    if (!g_rt_info_valid || (infoNow - g_rt_info_ts) * g_rt_info_tb.numer / g_rt_info_tb.denom >= 100000000ull ||
        (w && h && (g_rt_info_w != w || g_rt_info_h != h))) {
        uint32_t tw = 0, th = 0, tp = 0, tn = 0;
        if (info(&tw, &th, &tp, &tn) == 0 && tp >= tw * 4 && tw && th) {
            g_rt_info_valid = true;
            g_rt_info_w = tw; g_rt_info_h = th; g_rt_info_p = tp; g_rt_info_n = tn;
            g_rt_info_ts = infoNow;
        } else {
            g_rt_info_valid = false;
            g_rt_info_ts = infoNow;
        }
    }
    uint32_t bw0 = g_rt_info_w, bh0 = g_rt_info_h, bp0 = g_rt_info_p, n0 = g_rt_info_n;
    const bool have0 = g_rt_info_valid && bp0 >= bw0 * 4 && bw0 && bh0;
    const bool match0 = have0 && bw0 == w && bh0 == h;
    uint32_t bw1 = 0, bh1 = 0, bp1 = 0;
    void *cpu1 = NULL;
    size_t len1 = 0;
    bool match1 = (cur1 && cur1->w == w && cur1->h == h) || (p1Have && p1W == w && p1H == h);
    if (!cur1 && !p1Have) {
        if (!p1Tb.denom) mach_timebase_info(&p1Tb);
        const uint64_t now = mach_absolute_time();
        if (!p1NegTs || (now - p1NegTs) * p1Tb.numer / p1Tb.denom >= 500000000ull) {
            if (scan(3, &bw1, &bh1, &bp1, &cpu1, &len1) == 0 && cpu1 && bw1 && bh1 && bp1 >= bw1 * 4) {
                p1Have = true; p1W = bw1; p1H = bh1;
                if (bw1 == w && bh1 == h) match1 = true;
            } else {
                p1NegTs = now;
            }
        }
    }
    int targetHead = -1;
    if (match0 && !match1) targetHead = 0;
    else if (match1 && !match0) targetHead = 1;
    else if (match0 && match1) {
        pthread_mutex_unlock(mu_p);
        const int knownHead = surfId ? rn_rt_query_surf_head(surfId) : -1;
        pthread_mutex_lock(mu_p);
        targetHead = (knownHead == 0 || knownHead == 1) ? knownHead : -1;
    }

    if (targetHead == 0) {
        const unsigned wantN = n0 > 3 ? 3 : n0;
        if (cur0 && cur0->w == w && cur0->h == h && cur0->n == wantN) r = cur0;
        for (unsigned i = 0; i < count && !r; i++)
            if (sets[i].head == 0 && sets[i].w == w && sets[i].h == h && sets[i].n == wantN) r = &sets[i];
        if (!r && count < 32) {
            r = &sets[count++];
            memset(r, 0, sizeof(*r));
            r->w = w; r->h = h; r->head = 0; r->front = -1;
            for (unsigned i = 0; i < wantN; i++) {
                uint32_t sw = 0, sh = 0, sp = 0; void *cpu = NULL; size_t len = 0;
                if (scan(i, &sw, &sh, &sp, &cpu, &len) || !cpu || sw != w || sh != h) break;
                rn_m2v_rt_buffer *sb = rn_rt_import_scanout_buf(api, rtdev, sw, sh, sp, cpu, len);
                if (!sb) break;
                r->pitch[r->n] = sp;
                r->buf[r->n++] = sb;
            }
            if (r->n) rn_log("m2v-rt direct scanout: imported %u display buffer(s) of %zux%zu (pipe 0)", r->n, w, h);
        }
        if (r) cur0 = r;
    } else if (targetHead == 1) {
        if (cur1 && cur1->w == w && cur1->h == h) r = cur1;
        for (unsigned i = 0; i < count && !r; i++)
            if (sets[i].head == 1 && sets[i].w == w && sets[i].h == h) r = &sets[i];
        if (!r && count < 32) {
            if (!cpu1) (void)scan(3, &bw1, &bh1, &bp1, &cpu1, &len1);
            if (cpu1 && bw1 == w && bh1 == h && bp1 >= bw1 * 4) {
                r = &sets[count++];
                memset(r, 0, sizeof(*r));
                r->w = w; r->h = h; r->head = 1; r->front = -1;
                rn_m2v_rt_buffer *sb0 = rn_rt_import_scanout_buf(api, rtdev, bw1, bh1, bp1, cpu1, len1);
                if (sb0) {
                    r->pitch[r->n] = bp1;
                    r->buf[r->n++] = sb0;
                    for (unsigned i = 1; i < 3; i++) {
                        uint32_t sw = 0, sh = 0, sp = 0; void *cpu = NULL; size_t len = 0;
                        if (scan(3u + i, &sw, &sh, &sp, &cpu, &len) || !cpu || sw != w || sh != h) break;
                        rn_m2v_rt_buffer *sb = rn_rt_import_scanout_buf(api, rtdev, sw, sh, sp, cpu, len);
                        if (!sb) break;
                        r->pitch[r->n] = sp;
                        r->buf[r->n++] = sb;
                    }
                    rn_log("m2v-rt direct scanout: imported %u display buffer(s) of %zux%zu (pipe 1)", r->n, w, h);
                }
            }
        }
        if (r) cur1 = r;
    }
    pthread_mutex_unlock(mu_p);
    return (r && r->n) ? r : NULL;
}

@interface RNRTTexBox : NSObject {
@public
    rn_m2v_rt_texture *tex;
}
+ (instancetype)boxWithTexture:(rn_m2v_rt_texture *)t;
@end
@implementation RNRTTexBox
+ (instancetype)boxWithTexture:(rn_m2v_rt_texture *)t {
    if (!t) return nil;
    RNRTTexBox *b = [RNRTTexBox new];
    b->tex = t;
    return b;
}
- (void)dealloc {
    if (tex && rn_m2v_rt_get_api()) rn_m2v_rt_get_api()->texture_destroy(tex);
    tex = NULL;
}
@end

#define RN_RT_TILED_SLOTS 4
#define RN_RT_PLAIN_SLOTS 4
typedef struct {
    NSUInteger plane;
    uint32_t pf;
    uint32_t w, h;
    uint32_t swizzleKey;
    __strong RNRTTexBox *texBox;
    uint32_t lastSeed;
    uint32_t lastGen;
} RNRTTiledSlot;

typedef struct {
    NSUInteger plane;
    uint32_t basePf;
    uint32_t w, h;
    uint64_t poff;
    uint64_t pbpr;
    __strong RNRTTexBox *texBox;
} RNRTPlainSlot;

@interface RNRTBufBox : NSObject {
@public
    rn_m2v_rt_buffer *buf;
    IOSurfaceRef surf;
    int8_t form; // 0=UNSET, 1=INPLACE, 2=COPIED
    BOOL isDispScan;
    BOOL planeValid[2];
    uint64_t planeOff[2];
    uint64_t planeBpr[2];
    BOOL localWrite;
    _Atomic uint32_t localGen;
    unsigned tiledCount;
    RNRTTiledSlot tiled[RN_RT_TILED_SLOTS];
    unsigned plainCount;
    RNRTPlainSlot plain[RN_RT_PLAIN_SLOTS];
}
@end
@implementation RNRTBufBox
- (void)dealloc {
    for (unsigned i = 0; i < tiledCount; i++) tiled[i].texBox = nil;
    tiledCount = 0;
    for (unsigned i = 0; i < plainCount; i++) plain[i].texBox = nil;
    plainCount = 0;
    if (buf && rn_m2v_rt_get_api()) rn_m2v_rt_get_api()->buffer_destroy(buf);
    buf = NULL;
    if (surf) { CFRelease(surf); surf = NULL; }
}
@end

static void rn_rt_note_local_write(id bufOwner) {
    if (!bufOwner) return;
    RNRTBufBox *bx = (RNRTBufBox *)bufOwner;
    atomic_fetch_add(&bx->localGen, 1u);
    bx->localWrite = YES;
}

#define RN_RT_IOSURF_BUF_CAP 192u
static _Atomic uint32_t g_rt_pass_noop;
static _Atomic uint64_t g_rt_io_hit, g_rt_io_miss, g_rt_io_evict;
static uint32_t g_rt_disp_sids[32];
static unsigned g_rt_disp_sid_n;
static os_unfair_lock g_rt_disp_mu = OS_UNFAIR_LOCK_INIT;

static BOOL rn_rt_disp_sid_known(uint32_t sid) {
    if (!sid) return NO;
    os_unfair_lock_lock(&g_rt_disp_mu);
    BOOL found = NO;
    for (unsigned i = 0; i < g_rt_disp_sid_n; i++) {
        if (g_rt_disp_sids[i] == sid) { found = YES; break; }
    }
    os_unfair_lock_unlock(&g_rt_disp_mu);
    return found;
}

static void rn_rt_disp_sid_remember(uint32_t sid) {
    if (!sid) return;
    os_unfair_lock_lock(&g_rt_disp_mu);
    for (unsigned i = 0; i < g_rt_disp_sid_n; i++) {
        if (g_rt_disp_sids[i] == sid) { os_unfair_lock_unlock(&g_rt_disp_mu); return; }
    }
    if (g_rt_disp_sid_n < 32u) {
        g_rt_disp_sids[g_rt_disp_sid_n++] = sid;
    } else {
        for (unsigned i = 1; i < 32u; i++) g_rt_disp_sids[i - 1] = g_rt_disp_sids[i];
        g_rt_disp_sids[31] = sid;
    }
    os_unfair_lock_unlock(&g_rt_disp_mu);
}
typedef struct {
    uint32_t sid;
    void *base;
    size_t allocSz;
    uint64_t lastUse;
    __strong RNRTBufBox *box;
} RNRTIoSurfBufEntry;

static RNRTIoSurfBufEntry g_rt_iobufs[RN_RT_IOSURF_BUF_CAP];
static unsigned g_rt_iobuf_count;
static size_t g_rt_iobuf_bytes;
static unsigned g_rt_iobuf_acq_n;
static uint64_t g_rt_iobuf_clock;

static void rn_rt_iobuf_remove_at_locked(unsigned i) {
    if (i >= g_rt_iobuf_count) return;
    const size_t sz = g_rt_iobufs[i].allocSz;
    if (g_rt_iobuf_bytes >= sz) g_rt_iobuf_bytes -= sz;
    else g_rt_iobuf_bytes = 0;
    const unsigned last = g_rt_iobuf_count - 1u;
    if (i < last) {
        g_rt_iobufs[i] = g_rt_iobufs[last];
    }
    g_rt_iobufs[last].box = nil;
    g_rt_iobufs[last].allocSz = 0;
    g_rt_iobufs[last].lastUse = 0;
    g_rt_iobufs[last].sid = 0;
    g_rt_iobufs[last].base = NULL;
    g_rt_iobuf_count = last;
    atomic_fetch_add(&g_rt_io_evict, 1);
}

static void rn_rt_iobuf_sweep_locked(size_t reserveBytes, unsigned reserveSlots, BOOL deadOnly) {
    const BOOL isWs = rn_is_ws();
    const unsigned hardCnt = isWs ? 192u : 64u;
    const size_t hardBytes = isWs ? (768ull << 20) : (256ull << 20);
    const unsigned softCnt = isWs ? 160u : 48u;
    const size_t softBytes = isWs ? (512ull << 20) : (192ull << 20);
    const unsigned maxCnt = (reserveSlots < hardCnt) ? (hardCnt - reserveSlots) : 0u;
    const size_t maxBytes = (reserveBytes < hardBytes) ? (hardBytes - reserveBytes) : 0u;
    const unsigned goalCnt = (reserveSlots < softCnt) ? (softCnt - reserveSlots) : 0u;
    const size_t goalBytes = (reserveBytes < softBytes) ? (softBytes - reserveBytes) : 0u;

    // Pass A: drop completely dead entries (only this cache holds both box and surf).
    for (unsigned i = 0; i < g_rt_iobuf_count; ) {
        if (g_rt_iobufs[i].box &&
            g_rt_iobufs[i].box->surf &&
            CFGetRetainCount(g_rt_iobufs[i].box->surf) == 1 &&
            CFGetRetainCount((__bridge CFTypeRef)g_rt_iobufs[i].box) == 1) {
            rn_rt_iobuf_remove_at_locked(i);
        } else {
            i++;
        }
    }
    if (deadOnly) return;

    // Pass B: above soft target, evict least-recently-used idle entries (box rc == 1).
    while (g_rt_iobuf_count > goalCnt || g_rt_iobuf_bytes > goalBytes) {
        unsigned best = g_rt_iobuf_count;
        uint64_t bestUse = UINT64_MAX;
        for (unsigned i = 0; i < g_rt_iobuf_count; i++) {
            if (g_rt_iobufs[i].box &&
                CFGetRetainCount((__bridge CFTypeRef)g_rt_iobufs[i].box) == 1 &&
                g_rt_iobufs[i].lastUse < bestUse) {
                best = i;
                bestUse = g_rt_iobufs[i].lastUse;
            }
        }
        if (best == g_rt_iobuf_count) break;
        rn_rt_iobuf_remove_at_locked(best);
    }

    // Pass C: only above hard ceiling, evict least-recently-used entry unconditionally.
    while (g_rt_iobuf_count > 0 &&
           (g_rt_iobuf_count > maxCnt || g_rt_iobuf_bytes > maxBytes)) {
        unsigned best = 0;
        uint64_t bestUse = g_rt_iobufs[0].lastUse;
        for (unsigned i = 1; i < g_rt_iobuf_count; i++) {
            if (g_rt_iobufs[i].lastUse < bestUse) {
                best = i;
                bestUse = g_rt_iobufs[i].lastUse;
            }
        }
        rn_rt_iobuf_remove_at_locked(best);
    }
}

static BOOL rn_rt_tiled_pf_ok(uint32_t pf) {
    switch (pf) {
    case 10: case 20: case 30: case 60: case 70: case 71:
    case 80: case 81: case 90: case 94: case 110: case 115:
        return YES;
    default:
        return NO;
    }
}

static BOOL rn_rt_no_tiled_io(void) {
    static int v = -1;
    static unsigned n;
    if (v < 0 || (n++ & 63u) == 0) {
        v = (getenv("RN_M2V_NO_TILED_IO") != NULL ||
             access("/Users/Shared/rednavi-notiled", F_OK) == 0 ||
             access("/Users/Shared/rednavi-notiledio", F_OK) == 0) ? 1 : 0;
    }
    return v != 0;
}

static BOOL rn_rt_no_seed_skip(void) {
    static int v = -1;
    static unsigned n;
    if (v < 0 || (n++ & 63u) == 0) {
        v = (access("/Users/Shared/rednavi-noseedskip", F_OK) == 0) ? 1 : 0;
    }
    return v != 0;
}

static BOOL rn_rt_no_host_linear(void) {
    static int v = -1;
    static unsigned n;
    if (v < 0 || (n++ & 63u) == 0) {
        v = (getenv("RN_M2V_NO_HOST_LINEAR") != NULL ||
             access("/Users/Shared/rednavi-nohostlinear", F_OK) == 0) ? 1 : 0;
    }
    return v != 0;
}

static inline uint32_t rn_rt_base_pf(uint32_t pf) {
    switch ((MTLPixelFormat)pf) {
    case MTLPixelFormatBGRA8Unorm_sRGB: return (uint32_t)MTLPixelFormatBGRA8Unorm;
    case MTLPixelFormatRGBA8Unorm_sRGB: return (uint32_t)MTLPixelFormatRGBA8Unorm;
    case MTLPixelFormatR8Unorm_sRGB:    return (uint32_t)MTLPixelFormatR8Unorm;
    case MTLPixelFormatRG8Unorm_sRGB:   return (uint32_t)MTLPixelFormatRG8Unorm;
    default: return pf;
    }
}

static inline BOOL rn_rt_is_default_swz(const uint8_t sw[4]) {
    const BOOL allZero = (sw[0] == 0 && sw[1] == 0 && sw[2] == 0 && sw[3] == 0);
    const BOOL ident = (sw[0] == MTLTextureSwizzleRed && sw[1] == MTLTextureSwizzleGreen &&
                        sw[2] == MTLTextureSwizzleBlue && sw[3] == MTLTextureSwizzleAlpha);
    return allZero || ident;
}

static rn_m2v_rt_texture *rn_rt_make_over_buf_tex(const rn_m2v_rt_api *api, rn_m2v_rt_device *rtdev,
                                                   RNRTBufBox *box, const rn_m2v_rt_tex_desc *td,
                                                   uint64_t poff, uint64_t pbpr,
                                                   char *err, size_t errlen) {
    const BOOL noHostLin = rn_rt_no_host_linear();
    const BOOL haveEx = (api->texture_create_over_buffer_ex != NULL && api->texture_in_place != NULL);
    rn_m2v_rt_texture *rt = NULL;
    if (box->form == 0 && !noHostLin && haveEx) {
        rt = api->texture_create_over_buffer_ex(rtdev, box->buf, td, poff, pbpr, RN_M2V_OVER_HOST_IN_PLACE, err, errlen);
        if (rt) box->form = api->texture_in_place(rt) ? 1 : 2;
    } else if (box->form == 1 && haveEx) {
        rt = api->texture_create_over_buffer_ex(rtdev, box->buf, td, poff, pbpr, RN_M2V_OVER_HOST_IN_PLACE, err, errlen);
    } else {
        rt = api->texture_create_over_buffer(rtdev, box->buf, td, poff, pbpr, err, errlen);
        if (rt && box->form == 0) box->form = 2;
    }
    return rt;
}

// Cache host-imported rt::Buffer per IOSurface with a 64-entry / 256 MB budget cap.
// Both tiled[] and plain[] store ONE root VkImage per (plane, basePf, w, h) with default swizzle
// and PixelFormatView; sRGB or custom-swizzle callers receive a texture view over the shared root.
static RNRTBufBox *rn_rt_iosurf_buf_locked(const rn_m2v_rt_api *api, rn_m2v_rt_device *rtdev,
                                           IOSurfaceRef io, void *base, size_t allocSz,
                                           char *err, size_t errlen) {
    const uint32_t sid = (uint32_t)IOSurfaceGetID(io);
    if (!sid) return nil;
    const BOOL isWs = rn_is_ws();
    const unsigned hardCnt = isWs ? 192u : 64u;
    const size_t hardBytes = isWs ? (768ull << 20) : (256ull << 20);
    const unsigned softCnt = isWs ? 160u : 48u;
    const size_t softBytes = isWs ? (512ull << 20) : (192ull << 20);
    const BOOL periodic = ((++g_rt_iobuf_acq_n) & 31u) == 0u;
    if (g_rt_iobuf_count >= softCnt || g_rt_iobuf_bytes >= softBytes) {
        rn_rt_iobuf_sweep_locked(0, 0, NO);
    } else if (periodic) {
        rn_rt_iobuf_sweep_locked(0, 0, YES);
    }
    for (unsigned i = 0; i < g_rt_iobuf_count; i++) {
        if (g_rt_iobufs[i].sid == sid && g_rt_iobufs[i].base == base && g_rt_iobufs[i].allocSz == allocSz) {
            g_rt_iobufs[i].lastUse = ++g_rt_iobuf_clock;
            atomic_fetch_add(&g_rt_io_hit, 1);
            return g_rt_iobufs[i].box;
        }
    }
    atomic_fetch_add(&g_rt_io_miss, 1);
    for (unsigned i = 0; i < g_rt_iobuf_count; ) {
        if (g_rt_iobufs[i].sid == sid || g_rt_iobufs[i].base == base) {
            rn_rt_iobuf_remove_at_locked(i);
        } else {
            i++;
        }
    }
    if (g_rt_iobuf_count >= hardCnt ||
        g_rt_iobuf_bytes + allocSz > hardBytes) {
        rn_rt_iobuf_sweep_locked(allocSz, 1, NO);
    }
    rn_m2v_rt_buffer *rb = api->buffer_import_host(rtdev, base, (uint64_t)allocSz, err, errlen);
    if (!rb) {
        rn_rt_iobuf_sweep_locked(softBytes / 2u, softCnt / 2u, NO);
        rb = api->buffer_import_host(rtdev, base, (uint64_t)allocSz, err, errlen);
        if (!rb) return nil;
    }
    RNRTBufBox *box = [RNRTBufBox new];
    box->buf = rb;
    box->surf = (IOSurfaceRef)CFRetain(io);
    g_rt_iobufs[g_rt_iobuf_count++] = (RNRTIoSurfBufEntry){ sid, base, allocSz, ++g_rt_iobuf_clock, box };
    g_rt_iobuf_bytes += allocSz;
    return box;
}

static BOOL rn_rt_iosurf_peek(IOSurfaceRef io, NSUInteger plane, BOOL *outDisp,
                              void **outBase, size_t *outAllocSz, uint64_t *outPoff, uint64_t *outPbpr) {
    if (!io || plane >= 2) return NO;
    const uint32_t sid = (uint32_t)IOSurfaceGetID(io);
    if (!sid) return NO;
    void *curBase = IOSurfaceGetBaseAddress(io);
    if (!curBase) return NO;
    BOOL hit = NO;
    @synchronized ([RNRTBufBox class]) {
        for (unsigned i = g_rt_iobuf_count; i > 0; i--) {
            RNRTIoSurfBufEntry *e = &g_rt_iobufs[i - 1];
            if (e->sid == sid && e->base == curBase && e->box && e->box->planeValid[plane]) {
                if (outDisp) *outDisp = e->box->isDispScan;
                if (outBase) *outBase = e->base;
                if (outAllocSz) *outAllocSz = e->allocSz;
                if (outPoff) *outPoff = e->box->planeOff[plane];
                if (outPbpr) *outPbpr = e->box->planeBpr[plane];
                hit = YES;
                break;
            }
        }
    }
    return hit;
}


// -----------------------------------------------------------------------------
// Cross-process VCN -> Metal VRAM Zero-Copy Consumer (UAPI v12, ABI v11)
// -----------------------------------------------------------------------------
typedef int (*pfn_rn_bridge_share_lookup_t)(uint32_t sid, struct rn_uc_share_lookup_result *out);
typedef int (*pfn_rn_bridge_bo_token_fd_t)(uint64_t hi, uint64_t lo, uint64_t size);

static pfn_rn_bridge_share_lookup_t g_rt_share_lookup;
static pfn_rn_bridge_bo_token_fd_t  g_rt_bo_token_fd;
static int                          g_rt_vram_syms_state; // 0=unchecked, 1=ready, -1=unavailable

static _Atomic uint64_t g_rt_vram_hit;
static _Atomic uint64_t g_rt_vram_miss;
static _Atomic uint64_t g_rt_vram_fb_seed;
static _Atomic uint64_t g_rt_vram_imports;
static _Atomic uint64_t g_rt_vram_import_ticks;

static BOOL rn_rt_vcnzc_enabled(void) {
    static int cached = -1;
    static unsigned tick = 0;
    if (cached < 0 || ((++tick) & 63u) == 0u) {
        if (access("/Users/Shared/rednavi-novcnzc", F_OK) == 0 || getenv("RN_NO_VCN_ZC") != NULL) {
            cached = 0;
        } else {
            cached = 1;
        }
    }
    return cached != 0;
}

static BOOL rn_rt_vram_bridge_syms(void) {
    if (g_rt_vram_syms_state != 0) return g_rt_vram_syms_state > 0;
    void *p_lk = rn_m2v_rt_icd_symbol("rn_bridge_share_lookup");
    void *p_fd = rn_m2v_rt_icd_symbol("rn_bridge_bo_token_fd");
    if (p_lk && p_fd) {
        memcpy(&g_rt_share_lookup, &p_lk, sizeof(p_lk));
        memcpy(&g_rt_bo_token_fd, &p_fd, sizeof(p_fd));
        g_rt_vram_syms_state = 1;
    } else {
        g_rt_vram_syms_state = -1;
    }
    return g_rt_vram_syms_state > 0;
}

#define RN_RT_VRAM_CACHE_CAP    32u
#define RN_RT_VRAM_CACHE_BUDGET (896ull * 1024ull * 1024ull)

@interface RNRTVramBox : NSObject {
@public
    uint32_t sid;
    uint64_t tokenHi, tokenLo;
    uint64_t allocSz;
    uint32_t seed;
    uint32_t generation;
    struct rn_uc_share_layout layout;
    IOSurfaceRef surf;
    rn_m2v_rt_buffer *buf;
    rn_m2v_rt_texture *planeRoot[2];
    uint64_t lastUse;
}
@end
@implementation RNRTVramBox
- (void)dealloc {
    const rn_m2v_rt_api *api = rn_m2v_rt_get_api();
    if (api) {
        for (int i = 0; i < 2; i++) {
            if (planeRoot[i]) { api->texture_destroy(planeRoot[i]); planeRoot[i] = NULL; }
        }
        if (buf) { api->buffer_destroy(buf); buf = NULL; }
    }
    if (surf) { CFRelease(surf); surf = NULL; }
}
@end

static __strong RNRTVramBox *g_rt_vram_boxes[RN_RT_VRAM_CACHE_CAP];
static unsigned g_rt_vram_count;
static uint64_t g_rt_vram_bytes;
static uint64_t g_rt_vram_clock;

static void rn_rt_vram_remove_at_locked(unsigned idx) {
    RNRTVramBox *b = g_rt_vram_boxes[idx];
    if (b && g_rt_vram_bytes >= b->allocSz) g_rt_vram_bytes -= b->allocSz;
    else if (b) g_rt_vram_bytes = 0;
    const unsigned last = --g_rt_vram_count;
    if (idx < last) g_rt_vram_boxes[idx] = g_rt_vram_boxes[last];
    g_rt_vram_boxes[last] = nil;
}

static void rn_rt_vram_sweep_locked(void) {
    // Pass 1: drop dead entries (only cache holds box and surf).
    for (unsigned i = 0; i < g_rt_vram_count; ) {
        RNRTVramBox *b = g_rt_vram_boxes[i];
        if (b && CFGetRetainCount((__bridge CFTypeRef)b) == 1 && (!b->surf || CFGetRetainCount(b->surf) == 1)) {
            rn_rt_vram_remove_at_locked(i);
        } else {
            i++;
        }
    }
    // Pass 2: LRU eviction while over cap or budget.
    while (g_rt_vram_count >= RN_RT_VRAM_CACHE_CAP || g_rt_vram_bytes >= RN_RT_VRAM_CACHE_BUDGET) {
        if (g_rt_vram_count == 0) break;
        unsigned best = 0;
        uint64_t bestUse = UINT64_MAX;
        for (unsigned i = 0; i < g_rt_vram_count; i++) {
            RNRTVramBox *b = g_rt_vram_boxes[i];
            if (b && b->lastUse < bestUse) { bestUse = b->lastUse; best = i; }
        }
        rn_rt_vram_remove_at_locked(best);
    }
}

static BOOL rn_rt_vram_acquire_tex(const rn_m2v_rt_api *api, rn_m2v_rt_device *rtdev,
                                   IOSurfaceRef io, NSUInteger plane, uint32_t rawDescUsage,
                                   const rn_m2v_rt_tex_desc *td,
                                   rn_m2v_rt_texture **outTex, __strong id *outVramOwner,
                                   uint32_t *outSeed, char *err, size_t errlen) {
    if (!api || !rtdev || !io || plane >= 2 || !td || !outTex || !outVramOwner) return NO;
    if (!api->buffer_import_vram_fd || !api->texture_create_over_buffer_ex) return NO;
    if (!rn_rt_vcnzc_enabled() || !rn_rt_vram_bridge_syms()) return NO;
    if (td->texture_type != MTLTextureType2D || td->mipmap_levels > 1 || td->sample_count > 1) return NO;
    if (rawDescUsage != MTLTextureUsageShaderRead &&
        rawDescUsage != (MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView)) return NO;
    const uint32_t basePf = rn_rt_base_pf(td->pixel_format);
    if (basePf != 10u && basePf != 20u && basePf != 30u && basePf != 60u) return NO;

    const uint32_t sid = (uint32_t)IOSurfaceGetID(io);
    if (!sid) return NO;

    struct rn_uc_share_lookup_result lk;
    memset(&lk, 0, sizeof(lk));
    if (g_rt_share_lookup(sid, &lk) != 0 || lk.layout.planes != 2u || lk.size == 0) {
        return NO;
    }
    if (lk.layout.mtl_pf[plane] != basePf || lk.layout.bpr[plane] == 0 || (lk.layout.bpr[plane] & 255u) != 0 ||
        (lk.layout.offset[plane] & 4095ull) != 0) {
        return NO;
    }
    const uint32_t curSeed = IOSurfaceGetSeed(io);
    if (lk.seed != curSeed) {
        atomic_fetch_add(&g_rt_vram_fb_seed, 1);
        return NO;
    }

    @synchronized ([RNRTVramBox class]) {
        RNRTVramBox *box = nil;
        for (unsigned i = 0; i < g_rt_vram_count; i++) {
            RNRTVramBox *c = g_rt_vram_boxes[i];
            if (c && c->sid == sid && c->tokenHi == lk.token_hi && c->tokenLo == lk.token_lo && c->allocSz == lk.size) {
                box = c;
                box->lastUse = ++g_rt_vram_clock;
                box->seed = lk.seed;
                box->generation = lk.generation;
                atomic_fetch_add(&g_rt_vram_hit, 1);
                break;
            }
        }
        if (!box) {
            atomic_fetch_add(&g_rt_vram_miss, 1);
            rn_rt_vram_sweep_locked();
            const int fd = g_rt_bo_token_fd(lk.token_hi, lk.token_lo, lk.size);
            if (fd < 0) return NO;
            const uint64_t tImp0 = mach_absolute_time();
            // buffer_import_vram_fd takes unconditional ownership of fd (never close it here).
            rn_m2v_rt_buffer *vb = api->buffer_import_vram_fd(rtdev, fd, lk.size, err, errlen);
            atomic_fetch_add(&g_rt_vram_import_ticks, mach_absolute_time() - tImp0);
            if (!vb) return NO;
            atomic_fetch_add(&g_rt_vram_imports, 1);
            box = [RNRTVramBox new];
            box->sid = sid;
            box->tokenHi = lk.token_hi;
            box->tokenLo = lk.token_lo;
            box->allocSz = lk.size;
            box->seed = lk.seed;
            box->generation = lk.generation;
            box->layout = lk.layout;
            box->surf = (IOSurfaceRef)CFRetain(io);
            box->buf = vb;
            box->lastUse = ++g_rt_vram_clock;
            if (g_rt_vram_count < RN_RT_VRAM_CACHE_CAP) {
                g_rt_vram_boxes[g_rt_vram_count++] = box;
                g_rt_vram_bytes += box->allocSz;
            }
        }
        if (!box->planeRoot[plane]) {
            rn_m2v_rt_tex_desc rtd = *td;
            rtd.pixel_format = basePf;
            rtd.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
            rtd.storage_mode = 2; // Private VRAM
            memset(rtd.swizzle, 0, sizeof(rtd.swizzle));
            box->planeRoot[plane] = api->texture_create_over_buffer_ex(
                rtdev, box->buf, &rtd, lk.layout.offset[plane], lk.layout.bpr[plane],
                RN_M2V_OVER_IN_PLACE_ONLY, err, errlen);
            if (!box->planeRoot[plane]) return NO;
        }
        const BOOL defSwz = rn_rt_is_default_swz(td->swizzle);
        if (td->pixel_format == basePf && defSwz) {
            // Create a view or return non-borrowed ref? Return a lightweight view so Texture dealloc stays safe.
            rn_m2v_rt_texture *vt = api->texture_create_view(
                rtdev, box->planeRoot[plane], td->pixel_format, td->texture_type,
                0, 1, 0, 1, NULL, err, errlen);
            if (!vt) return NO;
            *outTex = vt;
        } else {
            rn_m2v_rt_texture *vt = api->texture_create_view(
                rtdev, box->planeRoot[plane], td->pixel_format, td->texture_type,
                0, 1, 0, 1, defSwz ? NULL : td->swizzle, err, errlen);
            if (!vt) return NO;
            *outTex = vt;
        }
        *outVramOwner = box;
        if (outSeed) *outSeed = curSeed;
        return YES;
    }
}


static BOOL rn_rt_vram_try_promote(const rn_m2v_rt_api *api, rn_m2v_rt_device *rtdev, RedNaviMTLTexture *r) {
    if (!api || !rtdev || !r || !r->surf) return NO;
    if (!rn_rt_vcnzc_enabled() || !rn_rt_vram_bridge_syms()) return NO;
    if (IOSurfaceGetPlaneCount(r->surf) != 2 || r->surfPlane >= 2) return NO;
    rn_m2v_rt_tex_desc td;
    memset(&td, 0, sizeof(td));
    td.texture_type = (uint32_t)r->ttype;
    td.pixel_format = (uint32_t)r->pf;
    td.width = (uint32_t)MAX((NSUInteger)1, r->w);
    td.height = (uint32_t)MAX((NSUInteger)1, r->h);
    td.depth = 1; td.mipmap_levels = 1; td.sample_count = 1; td.array_length = 1;
    td.usage = r->usage_ ? (uint32_t)r->usage_ : (uint32_t)MTLTextureUsageShaderRead;
    td.storage_mode = 0;
    td.swizzle[0] = (uint8_t)r->swz.red; td.swizzle[1] = (uint8_t)r->swz.green;
    td.swizzle[2] = (uint8_t)r->swz.blue; td.swizzle[3] = (uint8_t)r->swz.alpha;
    rn_m2v_rt_texture *nt = NULL;
    id nOwner = nil;
    uint32_t nSeed = 0;
    char err[256] = "";
    if (!rn_rt_vram_acquire_tex(api, rtdev, r->surf, r->surfPlane, td.usage, &td,
                                &nt, &nOwner, &nSeed, err, sizeof(err))) {
        return NO;
    }
    if (r->rtTex && !r->rtTexBorrowed) api->texture_destroy(r->rtTex);
    r->rtTex = nt;
    r->rtVramTwin = YES;
    r->rtVramOwner = nOwner;
    r->rtSeedTiled = NO;
    r->rtTexBorrowed = NO;
    r->rtTexOwner = nil;
    r->rtBufOwner = nil;
    r->zeroCopy = YES;
    r->surfSeed = nSeed;
    r->rtGen++;
    return YES;
}

static void rn_rt_vram_check_or_fallback(const rn_m2v_rt_api *api, rn_m2v_rt_device *rtdev, RedNaviMTLTexture *r) {
    if (!api || !rtdev || !r || !r->rtVramTwin || !r->surf) return;
    BOOL valid = rn_rt_vcnzc_enabled() && rn_rt_vram_bridge_syms();
    if (valid) {
        const uint32_t sid = (uint32_t)IOSurfaceGetID(r->surf);
        struct rn_uc_share_lookup_result lk;
        memset(&lk, 0, sizeof(lk));
        RNRTVramBox *vb = (RNRTVramBox *)r->rtVramOwner;
        const uint32_t curSeed = IOSurfaceGetSeed(r->surf);
        if (g_rt_share_lookup(sid, &lk) != 0 || !vb || lk.seed != curSeed) {
            valid = NO;
            atomic_fetch_add(&g_rt_vram_fb_seed, 1);
        } else if (lk.token_hi != vb->tokenHi || lk.token_lo != vb->tokenLo) {
            if (rn_rt_vram_try_promote(api, rtdev, r)) {
                return;
            }
            valid = NO;
            atomic_fetch_add(&g_rt_vram_fb_seed, 1);
        } else {
            r->surfSeed = lk.seed;
        }
    }
    if (valid) return;

    // Fallback to host IOSurface texture (and read back if needed).
    rn_m2v_rt_tex_desc td;
    memset(&td, 0, sizeof(td));
    td.texture_type = (uint32_t)r->ttype;
    td.pixel_format = (uint32_t)r->pf;
    td.width = (uint32_t)MAX((NSUInteger)1, r->w);
    td.height = (uint32_t)MAX((NSUInteger)1, r->h);
    td.depth = 1; td.mipmap_levels = 1; td.sample_count = 1; td.array_length = 1;
    td.usage = r->usage_ ? (uint32_t)r->usage_ : (uint32_t)MTLTextureUsageShaderRead;
    td.storage_mode = 0;
    td.swizzle[0] = (uint8_t)r->swz.red; td.swizzle[1] = (uint8_t)r->swz.green;
    td.swizzle[2] = (uint8_t)r->swz.blue; td.swizzle[3] = (uint8_t)r->swz.alpha;
    char err[256] = "";
    rn_m2v_rt_texture *nt = api->texture_create(rtdev, &td, err, sizeof(err));
    if (!nt) return;
    if (r->rtTex && !r->rtTexBorrowed) api->texture_destroy(r->rtTex);
    r->rtTex = nt;
    r->rtVramTwin = NO;
    r->rtVramOwner = nil;
    r->rtTexBorrowed = NO;
    r->zeroCopy = NO;
    r->cardValid = NO;
    r->rtGen++;
    rn_rt_sync_iosurface_in(r, NULL, 0);
}

static BOOL rn_rt_iosurf_acquire_tex(const rn_m2v_rt_api *api, rn_m2v_rt_device *rtdev,
                                     IOSurfaceRef io, NSUInteger plane, void *base, size_t allocSz,
                                     uint64_t poff, uint64_t pbpr, uint32_t rawDescUsage, BOOL isDispScan,
                                     const rn_m2v_rt_tex_desc *td,
                                     rn_m2v_rt_texture **outTex, __strong id *outTexOwner,
                                     __strong id *outBufOwner, BOOL *outBorrowed, BOOL *outSeedTiled,
                                     uint32_t *outSeed, char *err, size_t errlen) {
    if (!api || !rtdev || !io || !base || !allocSz || !td) return NO;
    const BOOL isWritable = (td->usage & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite)) != 0;
    const uint32_t basePf = rn_rt_base_pf(td->pixel_format);
    const BOOL defSwz = rn_rt_is_default_swz(td->swizzle);
    const BOOL needView = (td->pixel_format != basePf) || !defSwz;
    const BOOL noTiled = rn_rt_no_tiled_io();
    @synchronized ([RNRTBufBox class]) {
        RNRTBufBox *box = rn_rt_iosurf_buf_locked(api, rtdev, io, base, allocSz, err, errlen);
        if (!box || !box->buf) return NO;
        box->isDispScan = isDispScan;
        if (plane < 2) {
            box->planeOff[plane] = poff;
            box->planeBpr[plane] = pbpr;
            box->planeValid[plane] = YES;
        }
        if (isWritable) {
            box->localWrite = YES;
            for (unsigned i = 0; i < box->tiledCount; i++) box->tiled[i].texBox = nil;
            box->tiledCount = 0;
        }
        const BOOL isMultiPlaneYCbCr = (IOSurfaceGetPlaneCount(io) == 2 &&
                                        (basePf == 10u || basePf == 20u || basePf == 30u || basePf == 60u));
        const BOOL allowTiled = (rn_is_ws() || isMultiPlaneYCbCr) && !noTiled && !isDispScan &&
                                (rawDescUsage == MTLTextureUsageShaderRead) &&
                                td->texture_type == MTLTextureType2D &&
                                td->sample_count == 1 &&
                                td->mipmap_levels == 1 &&
                                rn_rt_tiled_pf_ok(basePf) &&
                                !box->localWrite;
        if (allowTiled) {
            RNRTTiledSlot *foundSlot = NULL;
            for (unsigned i = 0; i < box->tiledCount; i++) {
                RNRTTiledSlot *sl = &box->tiled[i];
                if (sl->plane == plane && sl->pf == basePf &&
                    sl->w == td->width && sl->h == td->height && sl->texBox) {
                    foundSlot = sl;
                    break;
                }
            }
            if (!foundSlot) {
                rn_m2v_rt_tex_desc rootTd = *td;
                rootTd.pixel_format = basePf;
                rootTd.usage |= MTLTextureUsagePixelFormatView;
                memset(rootTd.swizzle, 0, sizeof(rootTd.swizzle));
                rn_m2v_rt_texture *tt = api->texture_create_tiled_over_buffer(rtdev, box->buf, &rootTd, poff, pbpr, err, errlen);
                if (tt) {
                    RNRTTexBox *tb = [RNRTTexBox boxWithTexture:tt];
                    const uint32_t seed0 = IOSurfaceGetSeed(io);
                    const uint32_t gen0 = atomic_load(&box->localGen);
                    if (box->tiledCount >= RN_RT_TILED_SLOTS) {
                        for (unsigned j = 0; j + 1 < box->tiledCount; j++) box->tiled[j] = box->tiled[j + 1];
                        box->tiled[box->tiledCount - 1].texBox = nil;
                        box->tiledCount--;
                    }
                    box->tiled[box->tiledCount++] = (RNRTTiledSlot){ plane, basePf, td->width, td->height, 0u, tb, seed0, gen0 };
                    foundSlot = &box->tiled[box->tiledCount - 1];
                }
            }
            if (foundSlot && foundSlot->texBox) {
                if (!needView) {
                    *outTex = foundSlot->texBox->tex;
                    if (outTexOwner) *outTexOwner = foundSlot->texBox;
                    if (outBufOwner) *outBufOwner = box;
                    if (outBorrowed) *outBorrowed = YES;
                    if (outSeedTiled) *outSeedTiled = YES;
                    if (outSeed) *outSeed = foundSlot->lastSeed;
                    return YES;
                }
                rn_m2v_rt_texture *vt = api->texture_create_view(
                    rtdev, foundSlot->texBox->tex, td->pixel_format, td->texture_type,
                    0, 1, 0, 1, defSwz ? NULL : td->swizzle, err, errlen);
                if (vt) {
                    *outTex = vt;
                    if (outTexOwner) *outTexOwner = foundSlot->texBox; // retains tiled root for seed/demote
                    if (outBufOwner) *outBufOwner = box;
                    if (outBorrowed) *outBorrowed = NO;
                    if (outSeedTiled) *outSeedTiled = YES;
                    if (outSeed) *outSeed = foundSlot->lastSeed;
                    return YES;
                }
            }
        }
        // Plain over-buffer root (shared across sRGB/swizzle views; never mixes InPlace and Copied on one box).
        RNRTPlainSlot *foundPlain = NULL;
        for (unsigned i = 0; i < box->plainCount; i++) {
            RNRTPlainSlot *pl = &box->plain[i];
            if (pl->plane == plane && pl->basePf == basePf &&
                pl->w == td->width && pl->h == td->height &&
                pl->poff == poff && pl->pbpr == pbpr && pl->texBox) {
                foundPlain = pl;
                break;
            }
        }
        if (!foundPlain) {
            rn_m2v_rt_tex_desc rootTd = *td;
            rootTd.pixel_format = basePf;
            // Do not force ShaderWrite unless caller requested it (or rawDescUsage == 0):
            // inflated ShaderWrite can trigger silent fallback to Form::Copied.
            rootTd.usage = (td->usage & MTLTextureUsageShaderWrite) |
                           MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
            if (rawDescUsage == 0u) rootTd.usage |= MTLTextureUsageShaderWrite;
            memset(rootTd.swizzle, 0, sizeof(rootTd.swizzle));
            const int8_t prevForm = box->form;
            rn_m2v_rt_texture *rt = rn_rt_make_over_buf_tex(api, rtdev, box, &rootTd, poff, pbpr, err, errlen);
            if (rt && prevForm == 0 && !rn_rt_no_host_linear() &&
                api->texture_in_place && !api->texture_in_place(rt)) {
                rn_m2v_rt_tex_desc retryTd = *td;
                retryTd.pixel_format = basePf;
                if (needView) retryTd.usage |= MTLTextureUsagePixelFormatView;
                memset(retryTd.swizzle, 0, sizeof(retryTd.swizzle));
                if (retryTd.usage != rootTd.usage) {
                    const int8_t savedForm = box->form;
                    box->form = 0;
                    rn_m2v_rt_texture *rt2 = rn_rt_make_over_buf_tex(api, rtdev, box, &retryTd, poff, pbpr, err, errlen);
                    if (rt2 && api->texture_in_place(rt2)) {
                        api->texture_destroy(rt);
                        rt = rt2;
                    } else {
                        if (rt2) api->texture_destroy(rt2);
                        box->form = savedForm;
                    }
                }
            }
            if (!rt) {
                // Retry with caller's exact usage flags (e.g. formats without ShaderWrite/RenderTarget).
                rootTd = *td;
                rootTd.pixel_format = basePf;
                memset(rootTd.swizzle, 0, sizeof(rootTd.swizzle));
                rt = rn_rt_make_over_buf_tex(api, rtdev, box, &rootTd, poff, pbpr, err, errlen);
            }
            if (!rt) return NO;
            RNRTTexBox *pb = [RNRTTexBox boxWithTexture:rt];
            if (box->plainCount >= RN_RT_PLAIN_SLOTS) {
                for (unsigned j = 0; j + 1 < box->plainCount; j++) box->plain[j] = box->plain[j + 1];
                box->plain[box->plainCount - 1].texBox = nil;
                box->plainCount--;
            }
            box->plain[box->plainCount++] = (RNRTPlainSlot){ plane, basePf, td->width, td->height, poff, pbpr, pb };
            foundPlain = &box->plain[box->plainCount - 1];
        }
        if (!needView) {
            *outTex = foundPlain->texBox->tex;
            if (outTexOwner) *outTexOwner = foundPlain->texBox;
            if (outBufOwner) *outBufOwner = box;
            if (outBorrowed) *outBorrowed = YES;
            if (outSeedTiled) *outSeedTiled = NO;
            if (outSeed) *outSeed = IOSurfaceGetSeed(io);
            return YES;
        }
        rn_m2v_rt_texture *vt = api->texture_create_view(
            rtdev, foundPlain->texBox->tex, td->pixel_format, td->texture_type,
            0, 1, 0, 1, defSwz ? NULL : td->swizzle, err, errlen);
        if (!vt) return NO;
        *outTex = vt;
        if (outTexOwner) *outTexOwner = foundPlain->texBox;
        if (outBufOwner) *outBufOwner = box;
        if (outBorrowed) *outBorrowed = NO;
        if (outSeedTiled) *outSeedTiled = NO;
        if (outSeed) *outSeed = IOSurfaceGetSeed(io);
        return YES;
    }
}

static void rn_rt_demote(const rn_m2v_rt_api *api, rn_m2v_rt_device *rtdev, RedNaviMTLTexture *r) {
    if (!api || !rtdev || !r || !r->rtSeedTiled) return;
    RNRTBufBox *box = (RNRTBufBox *)r->rtBufOwner;
    if (!box || !box->buf) return;
    rn_m2v_rt_tex_desc td;
    memset(&td, 0, sizeof(td));
    td.texture_type = (uint32_t)r->ttype;
    td.pixel_format = (uint32_t)r->pf;
    td.width = (uint32_t)MAX((NSUInteger)1, r->w);
    td.height = (uint32_t)MAX((NSUInteger)1, r->h);
    td.depth = 1;
    td.mipmap_levels = 1;
    td.sample_count = 1;
    td.array_length = 1;
    td.usage = r->usage_ ? (uint32_t)r->usage_ : (uint32_t)(MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget);
    td.storage_mode = 0;
    td.swizzle[0] = (uint8_t)r->swz.red;
    td.swizzle[1] = (uint8_t)r->swz.green;
    td.swizzle[2] = (uint8_t)r->swz.blue;
    td.swizzle[3] = (uint8_t)r->swz.alpha;
    char err[256] = "";
    rn_m2v_rt_texture *nt = rn_rt_make_over_buf_tex(api, rtdev, box, &td, r->rtPoff, r->rtPbpr, err, sizeof(err));
    if (!nt) {
        rn_log("m2v-rt: demote over_buffer(%lux%lu pf=%lu) failed: %s", (unsigned long)r->w, (unsigned long)r->h, (unsigned long)r->pf, err);
        return;
    }
    @synchronized ([RNRTBufBox class]) {
        box->localWrite = YES;
        for (unsigned i = 0; i < box->tiledCount; ) {
            if (box->tiled[i].texBox && (box->tiled[i].texBox == r->rtTexOwner || box->tiled[i].texBox->tex == r->rtTex)) {
                for (unsigned j = i; j + 1 < box->tiledCount; j++) box->tiled[j] = box->tiled[j + 1];
                box->tiled[box->tiledCount - 1].texBox = nil;
                box->tiledCount--;
            } else {
                i++;
            }
        }
    }
    if (r->rtTex && !r->rtTexBorrowed) api->texture_destroy(r->rtTex);
    r->rtTex = nt;
    r->rtSeedTiled = NO;
    r->rtTexBorrowed = NO;
    r->rtTexOwner = nil;
    r->rtGen++;
}

static void rn_rt_refresh_view(const rn_m2v_rt_api *api, rn_m2v_rt_device *rtdev, RedNaviMTLTexture *t) {
    if (!api || !rtdev || !t || !t->parent || !t->parent->rtTex) return;
    if (t->parent->rtGen == t->rtGenSeen) return;
    uint8_t swa[4] = { (uint8_t)t->swz.red, (uint8_t)t->swz.green, (uint8_t)t->swz.blue, (uint8_t)t->swz.alpha };
    char err[256] = "";
    rn_m2v_rt_texture *vt = api->texture_create_view(
        rtdev, t->parent->rtTex, (uint32_t)t->pf, (uint32_t)t->rtViewType,
        (uint32_t)t->rtViewLevels.location, (uint32_t)MAX((NSUInteger)1, t->rtViewLevels.length),
        (uint32_t)t->rtViewSlices.location, (uint32_t)MAX((NSUInteger)1, t->rtViewSlices.length),
        t->rtHasSwz ? swa : NULL, err, sizeof(err));
    if (!vt) {
        rn_log("m2v-rt: view rebuild after demote failed: %s", err);
        return;
    }
    if (t->rtTex && !t->rtTexBorrowed) api->texture_destroy(t->rtTex);
    t->rtTex = vt;
    t->rtTexBorrowed = NO;
    t->rtTexOwner = nil;
    t->rtGenSeen = t->parent->rtGen;
}

static void rn_rt_iosurf_check_seed(const rn_m2v_rt_api *api, RedNaviMTLTexture *root) {
    if (!api || !root || !root->surf || !root->rtSeedTiled || !root->rtTex) return;
    RNRTBufBox *box = (RNRTBufBox *)root->rtBufOwner;
    if (!box) return;
    const uint32_t curSeed = IOSurfaceGetSeed(root->surf);
    const uint32_t curGen = atomic_load(&box->localGen);
    const BOOL force = rn_rt_no_seed_skip() || (root->w * root->h < 4096);
    @synchronized ([RNRTBufBox class]) {
        for (unsigned i = 0; i < box->tiledCount; i++) {
            RNRTTiledSlot *sl = &box->tiled[i];
            if (sl->texBox && (sl->texBox == root->rtTexOwner || sl->texBox->tex == root->rtTex)) {
                if (force || curSeed != sl->lastSeed || curGen != sl->lastGen) {
                    sl->lastSeed = curSeed;
                    sl->lastGen = curGen;
                    char derr[128] = "";
                    (void)api->texture_did_modify_data(sl->texBox->tex, derr, sizeof(derr));
                }
                root->surfSeed = curSeed;
                return;
            }
        }
        if (force || curSeed != root->surfSeed) {
            root->surfSeed = curSeed;
            char derr[128] = "";
            rn_m2v_rt_texture *target = root->rtTexOwner ? ((RNRTTexBox *)root->rtTexOwner)->tex : root->rtTex;
            if (target) (void)api->texture_did_modify_data(target, derr, sizeof(derr));
        }
    }
}

typedef struct { uint32_t sid; unsigned head; uint64_t gen; } RNRTScanGenEntry;
static RNRTScanGenEntry g_rt_scan_gens[64];
static unsigned g_rt_scan_gen_count;
static os_unfair_lock g_rt_scan_gen_mu = OS_UNFAIR_LOCK_INIT;

static uint64_t rn_rt_scan_gen_bump(unsigned head, uint32_t sid) {
    if (!sid) return 0;
    os_unfair_lock_lock(&g_rt_scan_gen_mu);
    for (unsigned i = 0; i < g_rt_scan_gen_count; i++) {
        if (g_rt_scan_gens[i].sid == sid && g_rt_scan_gens[i].head == head) {
            uint64_t g = ++g_rt_scan_gens[i].gen;
            os_unfair_lock_unlock(&g_rt_scan_gen_mu);
            return g;
        }
    }
    const unsigned idx = (g_rt_scan_gen_count < 64) ? g_rt_scan_gen_count++ : ((sid ^ (head * 17u)) & 63u);
    g_rt_scan_gens[idx] = (RNRTScanGenEntry){ sid, head, 1u };
    os_unfair_lock_unlock(&g_rt_scan_gen_mu);
    return 1u;
}

static uint64_t rn_rt_scan_gen_cur(unsigned head, uint32_t sid) {
    if (!sid) return 0;
    os_unfair_lock_lock(&g_rt_scan_gen_mu);
    uint64_t g = 0;
    for (unsigned i = 0; i < g_rt_scan_gen_count; i++) {
        if (g_rt_scan_gens[i].sid == sid && g_rt_scan_gens[i].head == head) { g = g_rt_scan_gens[i].gen; break; }
    }
    os_unfair_lock_unlock(&g_rt_scan_gen_mu);
    return g;
}

static uint32_t rn_rt_presenting_scan_sid(RedNaviMTLCommandBuffer *cb, size_t *outW, size_t *outH) {
    uint32_t sid = 0;
    size_t sw = 0, sh = 0;
    for (id rec in cb->records) {
        if (![rec isKindOfClass:[RNRenderPass class]]) continue;
        RNRenderPass *rp = rec;
        if (rp->nt == 0 || !rp->tex[0]) continue;
        RedNaviMTLTexture *r0 = rp->tex[0]->parent ? rp->tex[0]->parent : rp->tex[0];
        if (!r0->displayScan || !r0->surf) continue;
        BOOL onlyFills = (rp->draws.count > 0 ? YES : (rp->rtLoad[0] == 2u));
        for (RNDraw *dk in rp->draws) {
            if (!dk->pso || !dk->pso->names[1] || ![dk->pso->names[1] hasPrefix:@"ColorFill"]) {
                onlyFills = NO;
                break;
            }
        }
        if (!onlyFills) {
            sid = (uint32_t)IOSurfaceGetID(r0->surf);
            sw = r0->w;
            sh = r0->h;
        }
    }
    if (outW) *outW = sw;
    if (outH) *outH = sh;
    return sid;
}

static _Atomic int g_rt_async_out;
static _Atomic int g_rt_scan_inflight[2];
static pthread_mutex_t g_rt_async_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_rt_async_cv = PTHREAD_COND_INITIALIZER;

static BOOL rn_rt_no_async_scan(void) {
    static int v = -1;
    static unsigned n;
    if (v < 0 || (n++ & 63u) == 0) {
        v = (getenv("RN_M2V_NO_ASYNC_SCAN") != NULL ||
             access("/Users/Shared/rednavi-noasyncscan", F_OK) == 0) ? 1 : 0;
    }
    return v != 0;
}

static dispatch_queue_t rn_rt_tail_queue(void) {
    static dispatch_queue_t q;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_queue_attr_t a = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
        q = dispatch_queue_create("rednavi.rt.tail", a);
    });
    return q;
}

static _Atomic uint64_t g_rt_path_pipe, g_rt_path_scan, g_rt_path_sync;
static _Atomic uint64_t g_rt_sync_nc, g_rt_sync_sw, g_rt_sync_szw, g_rt_sync_pres;
static _Atomic uint64_t g_rt_sync_err, g_rt_sync_noscan, g_rt_sync_other;
static _Atomic uint64_t g_rt_gate_wait_ticks;

typedef struct {
    void *cbRef;
    rn_m2v_rt_cb *rcb;
    int status;
    char msg[512];
    BOOL isScanout;
    uint32_t scanHead, scanId, scanSlot;
    RNRTScanSet *scanSetRef;
    CFTypeRef scanOwnerRef;
    size_t scanW, scanH;
    MTLPixelFormat scanSrcPf;
    CFTypeRef postSignalsRef;
    IOSurfaceRef zeroSurfs[16];
    unsigned nZeroSurfs;
    BOOL fastSignal;
} RNRTAsyncDone;

static os_unfair_lock g_rt_send_mu = OS_UNFAIR_LOCK_INIT;
static void rn_rt_cb_send_now_safe(RedNaviMTLCommandBuffer *cb) {
    const rn_m2v_rt_api *api = rn_m2v_rt_get_api();
    rn_m2v_rt_device *rtdev = rn_m2v_rt_get_device();
    if (!api || !rtdev || !api->cb_send_now) return;
    os_unfair_lock_lock(&g_rt_send_mu);
    rn_m2v_rt_cb *rcb = cb->rtCbForSend;
    if (rcb) api->cb_send_now(rtdev, rcb);
    os_unfair_lock_unlock(&g_rt_send_mu);
}

static void rn_rt_finish_cb(RedNaviMTLCommandBuffer *cb);
static void rn_rt_publish_scheduled(RedNaviMTLCommandBuffer *cb);

static void rn_rt_async_tail(void *arg);

static void rn_rt_async_done(void *ctx, int status, const char *msg) {
    RNRTAsyncDone *m = (RNRTAsyncDone *)ctx;
    m->status = status;
    if (msg && msg[0]) snprintf(m->msg, sizeof(m->msg), "%s", msg);
    else m->msg[0] = '\0';
    RedNaviMTLCommandBuffer *cb = (__bridge RedNaviMTLCommandBuffer *)m->cbRef;
    os_unfair_lock_lock(&g_rt_send_mu);
    cb->rtCbForSend = NULL;
    os_unfair_lock_unlock(&g_rt_send_mu);
    if (status == 0 && m->fastSignal) {
        cb->st = MTLCommandBufferStatusCompleted;
        const double now = rn_media_time();
        cb->gpuEnd = now;
        cb->bodyEndT = now;
        cb->sigT = now;
        if (!atomic_exchange_explicit(&cb->signaled_, 1, memory_order_release)) {
            dispatch_semaphore_signal(cb->done);
        }
    }
    dispatch_async_f(rn_rt_tail_queue(), m, rn_rt_async_tail);
}

static void rn_rt_async_drain(uint64_t timeout_ms) {
    if (atomic_load(&g_rt_async_out) <= 0) return;
    pthread_mutex_lock(&g_rt_async_mu);
    if (timeout_ms == 0) {
        while (atomic_load(&g_rt_async_out) > 0) {
            pthread_cond_wait(&g_rt_async_cv, &g_rt_async_mu);
        }
    } else {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += (time_t)(timeout_ms / 1000ull);
        ts.tv_nsec += (long)((timeout_ms % 1000ull) * 1000000ull);
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec += 1; ts.tv_nsec -= 1000000000L; }
        while (atomic_load(&g_rt_async_out) > 0) {
            if (pthread_cond_timedwait(&g_rt_async_cv, &g_rt_async_mu, &ts) != 0) break;
        }
    }
    pthread_mutex_unlock(&g_rt_async_mu);
}

static void rn_rt_metrics_report(void) {
    const rn_m2v_rt_api *api = rn_m2v_rt_get_api();
    rn_m2v_rt_device *rtdev = rn_m2v_rt_get_device();
    if (!api || !rtdev || !api->metrics) return;
    rn_m2v_rt_metrics m;
    memset(&m, 0, sizeof(m));
    if (api->metrics(rtdev, &m) != 0) return;
    static rn_m2v_rt_metrics prev;
    static BOOL havePrev;
    if (!havePrev) {
        prev = m;
        havePrev = YES;
        return;
    }
    const uint64_t dFills = m.tiled_fills - prev.tiled_fills;
    const uint64_t dFillB = m.tiled_fill_bytes - prev.tiled_fill_bytes;
    const uint64_t dCopied = m.bytes_copied - prev.bytes_copied;
    const uint64_t dOver = m.over_copies - prev.over_copies;
    const uint64_t dSubs = m.submissions - prev.submissions;
    prev = m;
    rn_log("m2v-rt metrics (5s): tiled_fills=%llu (%.1f MB), bytes_copied=%.1f MB, over_copies=%llu, submits=%llu",
           (unsigned long long)dFills, (double)dFillB / 1048576.0,
           (double)dCopied / 1048576.0, (unsigned long long)dOver,
           (unsigned long long)dSubs);
    {
        static mach_timebase_info_data_t ptb;
        if (!ptb.denom) mach_timebase_info(&ptb);
        const uint64_t gticks = atomic_exchange(&g_rt_gate_wait_ticks, 0);
        const double gateMs = (double)gticks * ptb.numer / ptb.denom / 1e6;
        rn_log("m2v-rt paths (5s): pipe=%llu scan=%llu sync=%llu (nc=%llu sw=%llu szw=%llu pres=%llu err=%llu noscan=%llu other=%llu) gateWaitMs=%.1f drains=%llu srcSkip=%llu ioHit=%llu ioMiss=%llu ioEvict=%llu cache=%u/%.1fMB noopRP=%u",
               (unsigned long long)atomic_exchange(&g_rt_path_pipe, 0),
               (unsigned long long)atomic_exchange(&g_rt_path_scan, 0),
               (unsigned long long)atomic_exchange(&g_rt_path_sync, 0),
               (unsigned long long)atomic_exchange(&g_rt_sync_nc, 0),
               (unsigned long long)atomic_exchange(&g_rt_sync_sw, 0),
               (unsigned long long)atomic_exchange(&g_rt_sync_szw, 0),
               (unsigned long long)atomic_exchange(&g_rt_sync_pres, 0),
               (unsigned long long)atomic_exchange(&g_rt_sync_err, 0),
               (unsigned long long)atomic_exchange(&g_rt_sync_noscan, 0),
               (unsigned long long)atomic_exchange(&g_rt_sync_other, 0),
               gateMs,
               (unsigned long long)atomic_exchange(&g_rt_drain_count, 0),
               (unsigned long long)atomic_exchange(&g_rt_srcraw_skips, 0),
               (unsigned long long)atomic_exchange(&g_rt_io_hit, 0),
               (unsigned long long)atomic_exchange(&g_rt_io_miss, 0),
               (unsigned long long)atomic_exchange(&g_rt_io_evict, 0),
               g_rt_iobuf_count, (double)g_rt_iobuf_bytes / 1048576.0,
               (unsigned)atomic_exchange(&g_rt_pass_noop, 0));
        const uint64_t vtHit = atomic_exchange(&g_rt_vram_hit, 0);
        const uint64_t vtMiss = atomic_exchange(&g_rt_vram_miss, 0);
        const uint64_t vtFb = atomic_exchange(&g_rt_vram_fb_seed, 0);
        const uint64_t vtImp = atomic_exchange(&g_rt_vram_imports, 0);
        const uint64_t vtTicks = atomic_exchange(&g_rt_vram_import_ticks, 0);
        if (vtHit || vtMiss || vtFb || vtImp) {
            const double vtMs = (double)vtTicks * ptb.numer / ptb.denom / 1e6;
            rn_log("m2v-rt vram-twin (5s): hit=%llu miss=%llu fbSeed=%llu imports=%llu importMs=%.2f",
                   (unsigned long long)vtHit, (unsigned long long)vtMiss,
                   (unsigned long long)vtFb, (unsigned long long)vtImp, vtMs);
        }
    }
}

#define RN_RT_DVRAM_CAP 64
typedef struct {
    uint32_t sid;
    unsigned head;
    size_t w, h;
    MTLPixelFormat vramPf;
    __strong RNRTTexBox *vramBox;
    __strong RNRTTexBox *srgbBox;
} RNRTDisplayVramEntry;

static RNRTDisplayVramEntry g_rt_dvram[RN_RT_DVRAM_CAP];
static unsigned g_rt_dvram_count;
static __strong RNRTTexBox *g_rt_last_shown[2];
static size_t g_rt_last_shown_w[2], g_rt_last_shown_h[2];
static MTLPixelFormat g_rt_last_shown_pf[2];
static __unsafe_unretained id<MTLDevice> g_rt_scan_dev;

static rn_m2v_rt_render_pso *rn_rt_scanout_convert_pso_for(id<MTLDevice> dev, MTLPixelFormat dstPf) {
    const int idx = (dstPf == MTLPixelFormatBGR10A2Unorm) ? 1 : 0;
    static rn_m2v_rt_render_pso *psos[2];
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    if (!psos[idx]) {
        const rn_m2v_rt_api *api = rn_m2v_rt_get_api();
        rn_m2v_rt_device *rtdev = rn_m2v_rt_get_device();
        if (api && rtdev && dev) {
            NSString *src = @"#include <metal_stdlib>\n"
                            @"using namespace metal;\n"
                            @"vertex float4 rn_scan_vs(uint vid [[vertex_id]]) {\n"
                            @"  float2 p[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };\n"
                            @"  return float4(p[vid], 0.0, 1.0);\n"
                            @"}\n"
                            @"fragment float4 rn_scan_fs(float4 pos [[position]], texture2d<float> src [[texture(0)]]) {\n"
                            @"  return src.read(uint2(pos.xy));\n"
                            @"}\n";
            NSError *lerr = nil;
            id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&lerr];
            if (lib) {
                RedNaviMTLFunction *vfn = rn_source_function([lib newFunctionWithName:@"rn_scan_vs"], dev);
                RedNaviMTLFunction *ffn = rn_source_function([lib newFunctionWithName:@"rn_scan_fs"], dev);
                if (vfn && ffn && vfn->bitcode.length && ffn->bitcode.length) {
                    rn_m2v_rt_render_desc rd;
                    memset(&rd, 0, sizeof(rd));
                    rd.ncolor = 1;
                    rd.sample_count = 1;
                    rd.colors[0].pixel_format = (uint32_t)dstPf;
                    rd.colors[0].write_mask = MTLColorWriteMaskAll;
                    uint64_t comp_us = 0;
                    char err[256] = "";
                    psos[idx] = api->render_pso_create(rtdev,
                                                       vfn->bitcode.bytes, vfn->bitcode.length, vfn->name.UTF8String, NULL, 0,
                                                       ffn->bitcode.bytes, ffn->bitcode.length, ffn->name.UTF8String, NULL, 0,
                                                       &rd, &comp_us, err, sizeof(err));
                    if (!psos[idx]) rn_log("m2v-rt scanout blit PSO (pf=%lu) failed: %s", (unsigned long)dstPf, err);
                }
            }
        }
    }
    rn_m2v_rt_render_pso *r = psos[idx];
    pthread_mutex_unlock(&mu);
    return r;
}

static int rn_rt_encode_scanout_convert(const rn_m2v_rt_api *api, id<MTLDevice> dev, rn_m2v_rt_cb *rcb,
                                        rn_m2v_rt_texture *src, rn_m2v_rt_texture *dst, MTLPixelFormat dstPf,
                                        uint32_t w, uint32_t h, char *err, size_t errlen) {
    rn_m2v_rt_render_pso *pso = rn_rt_scanout_convert_pso_for(dev, dstPf);
    if (!pso) { snprintf(err, errlen, "scanout convert PSO unavailable"); return -1; }
    rn_m2v_rt_pass_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.ncolor = 1;
    pd.colors[0].texture = dst;
    pd.colors[0].load_action = 0; // DontCare
    pd.colors[0].store_action = 1; // Store
    rn_m2v_rt_rend_enc *renc = api->rend_begin(rcb, &pd, err, errlen);
    if (!renc) return -1;
    int rc = api->rend_set_pso(renc, pso, err, errlen);
    if (rc == 0) rc = api->rend_set_viewport(renc, 0.0, 0.0, (double)w, (double)h, 0.0, 1.0, err, errlen);
    if (rc == 0) rc = api->rend_set_texture(renc, 1, src, 0, err, errlen);
    if (rc == 0) rc = api->rend_draw(renc, MTLPrimitiveTypeTriangle, 0, 3, 1, 0, err, errlen);
    api->rend_end(renc);
    return rc;
}

static int rn_rt_oneshot_copy_tex(const rn_m2v_rt_api *api, rn_m2v_rt_device *rtdev,
                                  rn_m2v_rt_texture *src, rn_m2v_rt_texture *dst, uint32_t w, uint32_t h) {
    char err[256] = "";
    rn_m2v_rt_cb *rcb = api->cb_create(rtdev, err, sizeof(err));
    if (!rcb) return -1;
    rn_m2v_rt_blit_enc *benc = api->blit_begin(rcb, err, sizeof(err));
    if (!benc) { api->cb_destroy(rcb); return -1; }
    int rc = api->blit_copy_tex(benc, src, 0, 0, 0, 0, 0, w, h, 1, dst, 0, 0, 0, 0, 0, err, sizeof(err));
    api->blit_end(benc);
    if (rc == 0) rc = api->cb_commit_and_wait(rcb, err, sizeof(err));
    api->cb_destroy(rcb);
    return rc;
}

static BOOL rn_rt_scanout_bind(IOSurfaceRef io, MTLPixelFormat pf, size_t w, size_t h,
                               rn_m2v_rt_texture **outTex, rn_m2v_rt_texture **outRoot,
                               __strong id *outOwner, __strong id *outRootOwner) {
    if (!io || !w || !h) return NO;
    if (pf != MTLPixelFormatBGRA8Unorm && pf != MTLPixelFormatBGRA8Unorm_sRGB && pf != MTLPixelFormatBGR10A2Unorm) return NO;
    const MTLPixelFormat wantPf = (pf == MTLPixelFormatBGRA8Unorm_sRGB) ? MTLPixelFormatBGRA8Unorm : pf;
    const uint32_t sid = (uint32_t)IOSurfaceGetID(io);
    if (!sid) return NO;
    RNRTScanSet *ss = rn_rt_scan_set(sid, w, h);
    if (!ss) return NO;
    const rn_m2v_rt_api *api = rn_m2v_rt_get_api();
    rn_m2v_rt_device *rtdev = rn_m2v_rt_get_device();
    if (!api || !rtdev) return NO;
    const unsigned head = ss->head < 2u ? ss->head : 0u;

    @synchronized ([RedNaviMTLTexture class]) {
        int found = -1;
        for (unsigned i = 0; i < g_rt_dvram_count; i++) {
            if (g_rt_dvram[i].sid == sid && g_rt_dvram[i].head == head &&
                g_rt_dvram[i].w == w && g_rt_dvram[i].h == h && g_rt_dvram[i].vramPf == wantPf) {
                found = (int)i;
                break;
            }
        }
        RNRTDisplayVramEntry *e = NULL;
        if (found >= 0) {
            // Move LRU hit to the back without touching refcounts via memmove.
            if ((unsigned)found + 1 < g_rt_dvram_count) {
                RNRTDisplayVramEntry tmp = g_rt_dvram[found];
                for (unsigned j = (unsigned)found; j + 1 < g_rt_dvram_count; j++) g_rt_dvram[j] = g_rt_dvram[j + 1];
                g_rt_dvram[g_rt_dvram_count - 1] = tmp;
            }
            e = &g_rt_dvram[g_rt_dvram_count - 1];
        }
        if (!e) {
            rn_m2v_rt_tex_desc td;
            memset(&td, 0, sizeof(td));
            td.texture_type = MTLTextureType2D;
            td.pixel_format = (uint32_t)wantPf;
            td.width = (uint32_t)w;
            td.height = (uint32_t)h;
            td.depth = 1;
            td.mipmap_levels = 1;
            td.sample_count = 1;
            td.array_length = 1;
            td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
            td.storage_mode = 2; // Private VRAM
            char err[256] = "";
            rn_m2v_rt_texture *vr = api->texture_create(rtdev, &td, err, sizeof(err));
            if (!vr) {
                rn_log("m2v-rt direct scanout: Private VRAM copy %zux%zu pf=%lu failed: %s", w, h, (unsigned long)wantPf, err);
                return NO;
            }
            if (g_rt_dvram_count >= RN_RT_DVRAM_CAP) {
                // Evict oldest entry safely (ARC releases RNRTTexBox only once no live texture/last_shown holds it).
                for (unsigned j = 0; j + 1 < g_rt_dvram_count; j++) g_rt_dvram[j] = g_rt_dvram[j + 1];
                g_rt_dvram[g_rt_dvram_count - 1].vramBox = nil;
                g_rt_dvram[g_rt_dvram_count - 1].srgbBox = nil;
                g_rt_dvram_count--;
            }
            e = &g_rt_dvram[g_rt_dvram_count++];
            e->sid = sid; e->head = head; e->w = w; e->h = h; e->vramPf = wantPf;
            e->vramBox = [RNRTTexBox boxWithTexture:vr];
            e->srgbBox = nil;
            if (!rn_rt_scanout_dryrun()) {
                if (g_rt_last_shown[head] && g_rt_last_shown[head]->tex &&
                    g_rt_last_shown_w[head] == w && g_rt_last_shown_h[head] == h) {
                    rn_m2v_rt_texture *seed = g_rt_last_shown[head]->tex;
                    const MTLPixelFormat seedPf = g_rt_last_shown_pf[head];
                    if (seedPf == wantPf) {
                        (void)rn_rt_oneshot_copy_tex(api, rtdev, seed, vr, (uint32_t)w, (uint32_t)h);
                    } else if (g_rt_scan_dev) {
                        char serr[256] = "";
                        rn_m2v_rt_cb *scb = api->cb_create(rtdev, serr, sizeof(serr));
                        if (scb) {
                            if (rn_rt_encode_scanout_convert(api, g_rt_scan_dev, scb, seed, vr, wantPf, (uint32_t)w, (uint32_t)h, serr, sizeof(serr)) == 0)
                                (void)api->cb_commit_and_wait(scb, serr, sizeof(serr));
                            api->cb_destroy(scb);
                        }
                    }
                } else {
                    pthread_mutex_lock(&g_rt_stage_mu);
                    int f = (ss->front >= 0 && (unsigned)ss->front < ss->n) ? ss->front : 0;
                    pthread_mutex_unlock(&g_rt_stage_mu);
                    rn_m2v_rt_buffer *fbuf = (f >= 0 && (unsigned)f < ss->n) ? ss->buf[f] : NULL;
                    const uint64_t fbpr = (f >= 0 && (unsigned)f < ss->n) ? (uint64_t)ss->pitch[f] : 0ull;
                    if (fbuf && fbpr) {
                        char serr[256] = "";
                        rn_m2v_rt_cb *scb = api->cb_create(rtdev, serr, sizeof(serr));
                        if (scb) {
                            rn_m2v_rt_texture *bDst = (wantPf == MTLPixelFormatBGRA8Unorm) ? vr : rn_rt_scan_cvt(api, rtdev, ss);
                            if (bDst) {
                                rn_m2v_rt_blit_enc *mb = api->blit_begin(scb, serr, sizeof(serr));
                                if (mb) {
                                    int brc = api->blit_copy_buf_to_tex(mb, fbuf, 0, fbpr, fbpr * (uint64_t)h,
                                                                        (uint32_t)w, (uint32_t)h, 1,
                                                                        bDst, 0, 0, 0, 0, 0, serr, sizeof(serr));
                                    api->blit_end(mb);
                                    if (brc == 0 && bDst != vr && g_rt_scan_dev) {
                                        brc = rn_rt_encode_scanout_convert(api, g_rt_scan_dev, scb, bDst, vr, wantPf,
                                                                           (uint32_t)w, (uint32_t)h, serr, sizeof(serr));
                                    }
                                    if (brc == 0) (void)api->cb_commit_and_wait(scb, serr, sizeof(serr));
                                }
                            }
                            api->cb_destroy(scb);
                        }
                    }
                }
            }
            rn_log("m2v-rt direct scanout: VRAM card copy for IOSurface %u (%zux%zu pf=%lu, pipe %u)", (unsigned)sid, w, h, (unsigned long)wantPf, head);
        }
        if (pf == MTLPixelFormatBGRA8Unorm_sRGB) {
            if (!e->srgbBox) {
                char err[256] = "";
                rn_m2v_rt_texture *sv = api->texture_create_view(rtdev, e->vramBox->tex, MTLPixelFormatBGRA8Unorm_sRGB,
                                                                 MTLTextureType2D, 0, 1, 0, 1, NULL, err, sizeof(err));
                if (!sv) {
                    rn_log("m2v-rt direct scanout: sRGB view failed: %s", err);
                    return NO;
                }
                e->srgbBox = [RNRTTexBox boxWithTexture:sv];
            }
            *outTex = e->srgbBox->tex;
            if (outOwner) *outOwner = e->srgbBox;
        } else {
            *outTex = e->vramBox->tex;
            if (outOwner) *outOwner = e->vramBox;
        }
        *outRoot = e->vramBox->tex;
        if (outRootOwner) *outRootOwner = e->vramBox;
        return YES;
    }
}

static RNRTScanSet *rn_rt_stage_lease(uint32_t id, size_t w, size_t h, uint32_t *slot, uint32_t *headOut) {
    if (rn_rt_nostage() || !id) return NULL;
    rn_rt_present_fn present = rn_rt_present_sym();
    RNRTScanSet *set = present ? rn_rt_scan_set(id, w, h) : NULL;
    if (!set || (set->head != 0u && set->head != 1u) || set->n != 3u) return NULL;
    const uint32_t leaseCmd = set->head == 1u ? 0xFFFF0210u : 0xFFFF0200u;
    pthread_mutex_lock(&g_rt_stage_mu);
    rn_rt_stage_id_locked(present, id);
    int r = present(leaseCmd, 0);
    pthread_mutex_unlock(&g_rt_stage_mu);
    if (r < 0 || r > 2) { rn_rt_scan_info_invalidate(); return NULL; }
    *slot = (uint32_t)r;
    if (headOut) *headOut = set->head;
    return set;
}

static int rn_rt_stage_commit(uint32_t head, uint32_t id, uint32_t slot) {
    rn_rt_present_fn present = rn_rt_present_sym();
    if (!present) return -1;
    const uint32_t cmd = (head == 1u ? 0xFFFF0110u : 0xFFFF0100u) | (slot & 0xFu);
    pthread_mutex_lock(&g_rt_stage_mu);
    rn_rt_stage_id_locked(present, id);
    int r = present(cmd, 0);
    pthread_mutex_unlock(&g_rt_stage_mu);
    return r;
}

static void rn_rt_frame_done(void) {
    rn_rt_present_fn present = rn_rt_present_sym();
    if (present) present(0xFFFF0001u, 0);
}

static unsigned rn_rt_scan_head_for(uint32_t surfId, size_t w, size_t h, BOOL *outShouldPresent) {
    RNRTScanSet *ss = surfId ? rn_rt_scan_set(surfId, w, h) : NULL;
    const unsigned hd = (ss && ss->head < 2u) ? ss->head : 0u;
    if (outShouldPresent) *outShouldPresent = (!ss || rn_rt_surf_should_present(surfId, hd));
    return hd;
}

static uint32_t rn_rt_fill_consts(NSArray<NSDictionary *> *fcs, rn_m2v_rt_const *out, uint32_t max) {
    uint32_t n = 0;
    for (NSDictionary *d in fcs) {
        if (n >= max) break;
        NSData *data = d[@"data"];
        if (!data.length) continue;
        rn_m2v_rt_const c;
        memset(&c, 0, sizeof(c));
        c.index = d[@"index"] ? (int32_t)[d[@"index"] intValue] : -1;
        c.name = d[@"name"] ? [d[@"name"] UTF8String] : NULL;
        c.data_type = d[@"type"] ? (uint32_t)[d[@"type"] unsignedIntValue] : 0u;
        c.size = (uint32_t)data.length;
        c.data = data.bytes;
        out[n++] = c;
    }
    return n;
}

// macOS secondary threads (e.g. Firefox's WebRender Renderer thread) default to a 512 KB stack,
// which can overflow during metal2vulkan pipeline lowering/compilation. Run PSO compilation on
// an 8 MB stack pthread whenever the caller has less than 2 MB of stack headroom.
typedef struct {
    void (*fn)(void *);
    void *ctx;
} rn_rt_bigstack_job;

static pthread_mutex_t g_bs_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_bs_req = PTHREAD_COND_INITIALIZER;
static pthread_cond_t g_bs_done = PTHREAD_COND_INITIALIZER;
static pthread_t g_bs_th;
static int g_bs_state; // 0=uninit, 1=ready, -1=failed
static rn_rt_bigstack_job g_bs_cur;
static int g_bs_has_job;

static void *rn_rt_bigstack_worker(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_bs_mu);
        while (!g_bs_has_job) pthread_cond_wait(&g_bs_req, &g_bs_mu);
        rn_rt_bigstack_job job = g_bs_cur;
        g_bs_has_job = 0;
        pthread_mutex_unlock(&g_bs_mu);
        job.fn(job.ctx);
        pthread_mutex_lock(&g_bs_mu);
        g_bs_cur.fn = NULL;
        g_bs_cur.ctx = NULL;
        pthread_cond_broadcast(&g_bs_done);
        pthread_mutex_unlock(&g_bs_mu);
    }
    return NULL;
}

static void rn_rt_run_on_big_stack(void (*fn)(void *), void *ctx) {
    pthread_t self = pthread_self();
    const size_t total = pthread_get_stacksize_np(self);
    uint8_t *top = (uint8_t *)pthread_get_stackaddr_np(self);
    volatile uint8_t marker = 0;
    const uintptr_t sp = (uintptr_t)&marker;
    const uintptr_t bot = (uintptr_t)(top - total);
    if (total >= (4u << 20) && sp > bot && (sp - bot) >= (2u << 20)) {
        fn(ctx);
        return;
    }
    pthread_mutex_lock(&g_bs_mu);
    if (g_bs_state == 1 && pthread_equal(self, g_bs_th)) {
        pthread_mutex_unlock(&g_bs_mu);
        fn(ctx);
        return;
    }
    if (g_bs_state == 0) {
        pthread_attr_t attr;
        if (pthread_attr_init(&attr) == 0) {
            (void)pthread_attr_setstacksize(&attr, 8u << 20);
            if (pthread_create(&g_bs_th, &attr, rn_rt_bigstack_worker, NULL) == 0) {
                g_bs_state = 1;
            } else {
                g_bs_state = -1;
            }
            pthread_attr_destroy(&attr);
        } else {
            g_bs_state = -1;
        }
    }
    if (g_bs_state != 1) {
        pthread_mutex_unlock(&g_bs_mu);
        fn(ctx);
        return;
    }
    while (g_bs_has_job || g_bs_cur.fn != NULL) pthread_cond_wait(&g_bs_done, &g_bs_mu);
    g_bs_cur.fn = fn;
    g_bs_cur.ctx = ctx;
    g_bs_has_job = 1;
    pthread_cond_signal(&g_bs_req);
    while (g_bs_has_job || g_bs_cur.fn != NULL) pthread_cond_wait(&g_bs_done, &g_bs_mu);
    pthread_mutex_unlock(&g_bs_mu);
}

typedef struct {
    const rn_m2v_rt_api *api;
    rn_m2v_rt_device *rtdev;
    const void *air;
    size_t len;
    const char *entry;
    const rn_m2v_rt_const *consts;
    uint32_t nconsts;
    const rn_m2v_rt_linked_fn *linked;
    uint32_t nlinked;
    uint64_t *comp_us;
    char *err;
    size_t errlen;
    rn_m2v_rt_compute_pso *out;
} rn_rt_cpso_job;

static void rn_rt_cpso_run(void *p) {
    rn_rt_cpso_job *j = (rn_rt_cpso_job *)p;
    j->out = j->api->compute_pso_create(j->rtdev, j->air, j->len, j->entry,
                                        j->consts, j->nconsts, j->linked, j->nlinked,
                                        j->comp_us, j->err, j->errlen);
}

typedef struct {
    const rn_m2v_rt_api *api;
    rn_m2v_rt_device *rtdev;
    const void *vs_air;
    size_t vs_len;
    const char *vs_entry;
    const rn_m2v_rt_const *vs_c;
    uint32_t vs_nc;
    const void *fs_air;
    size_t fs_len;
    const char *fs_entry;
    const rn_m2v_rt_const *fs_c;
    uint32_t fs_nc;
    const rn_m2v_rt_render_desc *rd;
    uint64_t *comp_us;
    char *err;
    size_t errlen;
    rn_m2v_rt_render_pso *out;
} rn_rt_rpso_job;

static void rn_rt_rpso_run(void *p) {
    rn_rt_rpso_job *j = (rn_rt_rpso_job *)p;
    j->out = j->api->render_pso_create(j->rtdev,
                                       j->vs_air, j->vs_len, j->vs_entry, j->vs_c, j->vs_nc,
                                       j->fs_air, j->fs_len, j->fs_entry, j->fs_c, j->fs_nc,
                                       j->rd, j->comp_us, j->err, j->errlen);
}

static id rn_rt_make_compute_pso(id<MTLDevice> dev, id fobj, NSError **error) {
    const rn_m2v_rt_api *api = NULL;
    rn_m2v_rt_device *rtdev = NULL;
    NSString *why = nil;
    if (!rn_rt_ensure(&api, &rtdev, &why)) {
        if (error) *error = [NSError errorWithDomain:@"RedNavi" code:1 userInfo:@{NSLocalizedDescriptionKey: why}];
        return nil;
    }
    RedNaviMTLFunction *fn = [fobj isKindOfClass:[RedNaviMTLFunction class]] ? fobj : rn_source_function(fobj, dev);
    if (!fn || !fn->bitcode.length) {
        if (error) *error = [NSError errorWithDomain:@"RedNavi" code:2 userInfo:@{NSLocalizedDescriptionKey: @"m2v-rt: compute function has no AIR bitcode"}];
        return nil;
    }
    rn_m2v_rt_const cbuf[128];
    const uint32_t nc = rn_rt_fill_consts(fn->fcs, cbuf, 128);

    // Collect linked functions (functions, binaryFunctions, privateFunctions) without LLVM IR linking.
    NSMutableArray<RedNaviMTLFunction *> *callable = [NSMutableArray array];
    NSMutableArray<RedNaviMTLFunction *> *allLinked = [NSMutableArray array];
    NSMutableArray<NSNumber *> *linkedFlags = [NSMutableArray array]; // 0=public, 1=private, 2=binary
    for (id lf in fn->linkedFns) {
        RedNaviMTLFunction *rf = [lf isKindOfClass:[RedNaviMTLFunction class]] ? lf : rn_source_function(lf, dev);
        if (rf && rf->bitcode.length) { [callable addObject:rf]; [allLinked addObject:rf]; [linkedFlags addObject:@0]; }
    }
    for (id lf in fn->rtBinaryFns) {
        RedNaviMTLFunction *rf = [lf isKindOfClass:[RedNaviMTLFunction class]] ? lf : rn_source_function(lf, dev);
        if (rf && rf->bitcode.length) { [callable addObject:rf]; [allLinked addObject:rf]; [linkedFlags addObject:@2]; }
    }
    for (id lf in fn->rtPrivateFns) {
        RedNaviMTLFunction *rf = [lf isKindOfClass:[RedNaviMTLFunction class]] ? lf : rn_source_function(lf, dev);
        if (rf && rf->bitcode.length) { [allLinked addObject:rf]; [linkedFlags addObject:@1]; }
    }

    const uint32_t nl = (uint32_t)MIN((NSUInteger)64, allLinked.count);
    rn_m2v_rt_linked_fn larr[64];
    rn_m2v_rt_const lconsts[64][32];
    for (uint32_t i = 0; i < nl; i++) {
        RedNaviMTLFunction *rf = allLinked[i];
        const int flag = [linkedFlags[i] intValue];
        memset(&larr[i], 0, sizeof(larr[i]));
        larr[i].air_bytes = rf->bitcode.bytes;
        larr[i].air_len = rf->bitcode.length;
        larr[i].entry = rf->name.UTF8String;
        larr[i].specialized_name = rf->sname ? rf->sname.UTF8String : NULL;
        larr[i].is_private = (flag == 1) ? 1u : 0u;
        larr[i].is_binary = (flag == 2) ? 1u : 0u;
        larr[i].nconsts = rn_rt_fill_consts(rf->fcs, lconsts[i], 32);
        larr[i].consts = larr[i].nconsts ? lconsts[i] : NULL;
    }

    uint64_t comp_us = 0;
    char err[512] = "";
    rn_rt_cpso_job cj = {
        api, rtdev, fn->bitcode.bytes, fn->bitcode.length, fn->name.UTF8String,
        nc ? cbuf : NULL, nc, nl ? larr : NULL, nl, &comp_us, err, sizeof(err), NULL
    };
    rn_rt_run_on_big_stack(rn_rt_cpso_run, &cj);
    rn_m2v_rt_compute_pso *rpso = cj.out;
    if (!rpso) {
        rn_log("m2v-rt: compute PSO %s failed: %s", fn->name.UTF8String, err);
        if (error) *error = [NSError errorWithDomain:@"RedNavi" code:3 userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"m2v-rt compute PSO %@: %s", fn->name, err]}];
        return nil;
    }
    if (rn_env_log_v2()) {
        rn_log("m2v-rt: compute PSO %s compiled in %.2f ms (fcs=%u linked=%u)", fn->name.UTF8String, comp_us / 1000.0, nc, nl);
    }
    RedNaviMTLComputePipelineState *p = [RedNaviMTLComputePipelineState new];
    p->rtPso = rpso;
    if (api->compute_pso_info) {
        uint32_t mt = 0, ew = 0, stg = 0;
        uint8_t us = 0;
        if (api->compute_pso_info(rpso, &mt, &ew, &stg, &us) == 0) {
            p->rtMaxThreads = mt;
            p->rtExecWidth = ew;
            p->rtStaticTG = stg;
            p->rtUsesSimd = (us != 0);
        }
    }
    p->dev = dev;
    p->src = fn;
    p->fname = fn.name;
    p->rtCallable = callable.count ? callable : nil;
    return p;
}

static id rn_rt_make_render_pso(id<MTLDevice> dev, MTLRenderPipelineDescriptor *desc, NSError **error) {
    const rn_m2v_rt_api *api = NULL;
    rn_m2v_rt_device *rtdev = NULL;
    NSString *why = nil;
    if (!rn_rt_ensure(&api, &rtdev, &why)) {
        if (error) *error = [NSError errorWithDomain:@"RedNavi" code:1 userInfo:@{NSLocalizedDescriptionKey: why}];
        return nil;
    }
    if (!desc.vertexFunction) {
        if (error) *error = [NSError errorWithDomain:@"RedNavi" code:2 userInfo:@{NSLocalizedDescriptionKey: @"m2v-rt: render pipeline has no vertex function"}];
        return nil;
    }
    NSString *glWhy = nil;
    RedNaviMTLFunction *vfn = [desc.vertexFunction isKindOfClass:[RedNaviMTLFunction class]]
        ? (RedNaviMTLFunction *)desc.vertexFunction : rn_gl_function(desc.vertexFunction, dev, &glWhy);
    if (!vfn || !vfn->bitcode.length) {
        NSString *msg = glWhy.length ? glWhy : @"m2v-rt: vertex function has no AIR bitcode";
        if (error) *error = [NSError errorWithDomain:@"RedNavi" code:2 userInfo:@{NSLocalizedDescriptionKey: msg}];
        return nil;
    }
    RedNaviMTLFunction *ffn = nil;
    if (desc.fragmentFunction) {
        glWhy = nil;
        ffn = [desc.fragmentFunction isKindOfClass:[RedNaviMTLFunction class]]
            ? (RedNaviMTLFunction *)desc.fragmentFunction : rn_gl_function(desc.fragmentFunction, dev, &glWhy);
        if (!ffn || !ffn->bitcode.length) {
            NSString *msg = glWhy.length ? glWhy : @"m2v-rt: fragment function has no AIR bitcode";
            if (error) *error = [NSError errorWithDomain:@"RedNavi" code:2 userInfo:@{NSLocalizedDescriptionKey: msg}];
            return nil;
        }
    }
    if (vfn && !ffn && !desc.rasterizationEnabled) {
        RedNaviMTLRenderPipelineState *p = [RedNaviMTLRenderPipelineState new];
        p->discard = YES;
        p->dev = dev;
        p->names[0] = vfn->name;
        p->args[0] = vfn->args;
        return p;
    }

    rn_m2v_rt_const vs_c[128], fs_c[128];
    const uint32_t vs_nc = rn_rt_fill_consts(vfn->fcs, vs_c, 128);
    const uint32_t fs_nc = ffn ? rn_rt_fill_consts(ffn->fcs, fs_c, 128) : 0;

    rn_m2v_rt_render_desc rd;
    memset(&rd, 0, sizeof(rd));
    rd.sample_count = (uint32_t)MAX((NSUInteger)1, desc.rasterSampleCount);
    if ([desc respondsToSelector:@selector(openGLModeEnabled)]) {
        rd.opengl_depth_clip = ((BOOL (*)(id, SEL))objc_msgSend)(desc, @selector(openGLModeEnabled)) ? 1u : 0u;
    }
    rd.depth_format = (uint32_t)desc.depthAttachmentPixelFormat;
    rd.stencil_format = (uint32_t)desc.stencilAttachmentPixelFormat;

    uint32_t maxColor = 0;
    for (NSUInteger i = 0; i < 8; i++) {
        MTLRenderPipelineColorAttachmentDescriptor *ca = desc.colorAttachments[i];
        if (!ca || ca.pixelFormat == MTLPixelFormatInvalid) continue;
        rn_m2v_rt_color_att_desc *dst = &rd.colors[i];
        dst->pixel_format = (uint32_t)ca.pixelFormat;
        dst->blend_enable = ca.blendingEnabled ? 1u : 0u;
        dst->src_rgb = (uint32_t)ca.sourceRGBBlendFactor;
        dst->dst_rgb = (uint32_t)ca.destinationRGBBlendFactor;
        dst->op_rgb = (uint32_t)ca.rgbBlendOperation;
        dst->src_alpha = (uint32_t)ca.sourceAlphaBlendFactor;
        dst->dst_alpha = (uint32_t)ca.destinationAlphaBlendFactor;
        dst->op_alpha = (uint32_t)ca.alphaBlendOperation;
        dst->write_mask = (uint32_t)ca.writeMask;
        maxColor = (uint32_t)(i + 1);
    }
    rd.ncolor = maxColor;

    MTLVertexDescriptor *vd = desc.vertexDescriptor;
    if (vd) {
        for (NSUInteger i = 0; i < 31 && rd.nvlayout < 32; i++) {
            MTLVertexBufferLayoutDescriptor *vl = vd.layouts[i];
            if (!vl || vl.stride == 0) continue;
            rd.vlayouts[rd.nvlayout].buffer_index = (uint32_t)i;
            rd.vlayouts[rd.nvlayout].stride = (uint32_t)vl.stride;
            rd.vlayouts[rd.nvlayout].step_function = (uint32_t)vl.stepFunction;
            rd.vlayouts[rd.nvlayout].step_rate = (uint32_t)vl.stepRate;
            rd.nvlayout++;
        }
        for (NSUInteger i = 0; i < 31 && rd.nvattr < 32; i++) {
            MTLVertexAttributeDescriptor *va = vd.attributes[i];
            if (!va || va.format == MTLVertexFormatInvalid) continue;
            rd.vattrs[rd.nvattr].index = (uint32_t)i;
            rd.vattrs[rd.nvattr].format = (uint32_t)va.format;
            rd.vattrs[rd.nvattr].offset = (uint32_t)va.offset;
            rd.vattrs[rd.nvattr].buffer_index = (uint32_t)va.bufferIndex;
            rd.nvattr++;
        }
    }

    uint32_t vs_nl = 0, fs_nl = 0;
    rn_m2v_rt_linked_fn vs_larr[64], fs_larr[64];
    rn_m2v_rt_const vs_lconsts[64][32], fs_lconsts[64][32];
    NSMutableArray *keepLinked = [NSMutableArray array];
    void (^collectLinked)(MTLLinkedFunctions *, rn_m2v_rt_linked_fn *, rn_m2v_rt_const (*)[32], uint32_t *) =
        ^(MTLLinkedFunctions *lf, rn_m2v_rt_linked_fn *arr, rn_m2v_rt_const (*carr)[32], uint32_t *outN) {
            if (!lf) return;
            NSArray *lists[3] = {
                [lf respondsToSelector:@selector(functions)] ? lf.functions : nil,
                [lf respondsToSelector:@selector(binaryFunctions)] ? lf.binaryFunctions : nil,
                [lf respondsToSelector:@selector(privateFunctions)] ? lf.privateFunctions : nil,
            };
            const uint32_t privFlag[3] = {0, 0, 1};
            const uint32_t binFlag[3] = {0, 1, 0};
            for (int k = 0; k < 3; k++) {
                for (id item in lists[k]) {
                    if (*outN >= 64) return;
                    RedNaviMTLFunction *rf = [item isKindOfClass:[RedNaviMTLFunction class]] ? item : rn_source_function(item, dev);
                    if (!rf || !rf->bitcode.length) continue;
                    [keepLinked addObject:rf];
                    const uint32_t idx = (*outN)++;
                    memset(&arr[idx], 0, sizeof(arr[idx]));
                    arr[idx].air_bytes = rf->bitcode.bytes;
                    arr[idx].air_len = rf->bitcode.length;
                    arr[idx].entry = rf->name.UTF8String;
                    arr[idx].specialized_name = rf->sname ? rf->sname.UTF8String : NULL;
                    arr[idx].is_private = privFlag[k];
                    arr[idx].is_binary = binFlag[k];
                    arr[idx].nconsts = rn_rt_fill_consts(rf->fcs, carr[idx], 32);
                    arr[idx].consts = arr[idx].nconsts ? carr[idx] : NULL;
                }
            }
        };
    if ([desc respondsToSelector:@selector(vertexLinkedFunctions)])
        collectLinked(desc.vertexLinkedFunctions, vs_larr, vs_lconsts, &vs_nl);
    if ([desc respondsToSelector:@selector(fragmentLinkedFunctions)])
        collectLinked(desc.fragmentLinkedFunctions, fs_larr, fs_lconsts, &fs_nl);
    rd.vs_linked = vs_nl ? vs_larr : NULL;
    rd.vs_nlinked = vs_nl;
    rd.fs_linked = fs_nl ? fs_larr : NULL;
    rd.fs_nlinked = fs_nl;
    (void)keepLinked;

    uint64_t comp_us = 0;
    char err[512] = "";
    rn_rt_rpso_job rj = {
        api, rtdev,
        vfn->bitcode.bytes, vfn->bitcode.length, vfn->name.UTF8String, vs_nc ? vs_c : NULL, vs_nc,
        ffn ? ffn->bitcode.bytes : NULL, ffn ? ffn->bitcode.length : 0, ffn ? ffn->name.UTF8String : NULL, fs_nc ? fs_c : NULL, fs_nc,
        &rd, &comp_us, err, sizeof(err), NULL
    };
    rn_rt_run_on_big_stack(rn_rt_rpso_run, &rj);
    rn_m2v_rt_render_pso *rpso = rj.out;
    if (!rpso) {
        rn_log("m2v-rt: render PSO %s / %s failed: %s", vfn->name.UTF8String, ffn ? ffn->name.UTF8String : "-", err);
        if (error) *error = [NSError errorWithDomain:@"RedNavi" code:3 userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"m2v-rt render PSO %@/%@: %s", vfn->name, ffn ? ffn->name : @"-", err]}];
        return nil;
    }
    if (rn_env_log_v2()) {
        rn_log("m2v-rt: render PSO %s / %s compiled in %.2f ms (vs_fc=%u fs_fc=%u vattr=%u)",
               vfn->name.UTF8String, ffn ? ffn->name.UTF8String : "-", comp_us / 1000.0, vs_nc, fs_nc, rd.nvattr);
    }
    RedNaviMTLRenderPipelineState *p = [RedNaviMTLRenderPipelineState new];
    p->rtPso = rpso;
    p->dev = dev;
    p->openglClip = (rd.opengl_depth_clip != 0);
    p->discard = !desc.rasterizationEnabled;
    p->names[0] = vfn->name;
    p->names[1] = ffn ? ffn->name : nil;
    p->args[0] = vfn->args;
    p->args[1] = ffn ? ffn->args : nil;
    return p;
}

static void rn_rt_publish_scheduled(RedNaviMTLCommandBuffer *cb) {
    @synchronized (cb->scheduled) {
        if (!cb->schedPublished) {
            cb->schedPublished = YES;
            NSArray *sh = [cb->scheduled copy];
            [cb->scheduled removeAllObjects];
            dispatch_semaphore_signal(cb->schedDone);
            for (MTLCommandBufferHandler h in sh) h((id<MTLCommandBuffer>)cb);
        }
    }
}

static void rn_rt_finish_cb(RedNaviMTLCommandBuffer *cb) {
    if (cb->st != MTLCommandBufferStatusError) cb->st = MTLCommandBufferStatusCompleted;
    if (cb->queuedTex) {
        pthread_mutex_lock(&g_texq_mu);
        for (RedNaviMTLTexture *t in cb->queuedTex) {
            atomic_fetch_sub(&t->queued_, 1);
            if (cb->useCounted && t->surf) IOSurfaceDecrementUseCount(t->surf);
        }
        pthread_cond_broadcast(&g_texq_cv);
        pthread_mutex_unlock(&g_texq_mu);
        cb->queuedTex = nil;
    }
    rn_rt_publish_scheduled(cb);
    NSArray *ch = nil;
    @synchronized (cb->completed) {
        if (!cb->handlersRun) {
            cb->handlersRun = YES;
            ch = [cb->completed copy];
            [cb->completed removeAllObjects];
        }
    }
    for (MTLCommandBufferHandler h in ch) h((id<MTLCommandBuffer>)cb);
    for (id<MTLDrawable> dr in cb->presents) [dr present];
    if (!atomic_exchange_explicit(&cb->signaled_, 1, memory_order_release)) {
        cb->sigT = rn_media_time();
        dispatch_semaphore_signal(cb->done);
    }
}

static void rn_rt_async_tail(void *arg) {
    RNRTAsyncDone *m = (RNRTAsyncDone *)arg;
    RedNaviMTLCommandBuffer *cb = (__bridge_transfer RedNaviMTLCommandBuffer *)m->cbRef;
    const rn_m2v_rt_api *api = rn_m2v_rt_get_api();
    if (m->rcb && api) api->cb_destroy(m->rcb);
    if (m->status != 0) {
        [cb fail:[NSString stringWithFormat:@"m2v-rt cb_commit_async: %s", m->msg[0] ? m->msg : "error"]];
    }
    if (m->status == 0) {
        for (unsigned zi = 0; zi < m->nZeroSurfs; zi++) {
            if (m->zeroSurfs[zi] && IOSurfaceLock(m->zeroSurfs[zi], 0, NULL) == kIOReturnSuccess) {
                IOSurfaceUnlock(m->zeroSurfs[zi], 0, NULL);
            }
        }
        if (m->isScanout) {
            BOOL presented = (rn_rt_stage_commit(m->scanHead, m->scanId, m->scanSlot) == 0);
            if (presented) {
                if (m->scanSetRef) {
                    pthread_mutex_lock(&g_rt_stage_mu);
                    m->scanSetRef->front = (int)m->scanSlot;
                    pthread_mutex_unlock(&g_rt_stage_mu);
                }
                rn_rt_frame_done();
                rn_frame_note((void *)(uintptr_t)(((uint64_t)m->scanHead << 32) | (uint64_t)m->scanId));
                if (m->scanOwnerRef && m->scanHead < 2u) {
                    RNRTTexBox *own = (__bridge RNRTTexBox *)m->scanOwnerRef;
                    @synchronized ([RedNaviMTLTexture class]) {
                        g_rt_last_shown[m->scanHead] = own;
                        g_rt_last_shown_w[m->scanHead] = m->scanW;
                        g_rt_last_shown_h[m->scanHead] = m->scanH;
                        g_rt_last_shown_pf[m->scanHead] = m->scanSrcPf;
                    }
                }
            }
        }
        if (m->postSignalsRef) {
            NSArray<RNEventOp *> *sigs = CFBridgingRelease(m->postSignalsRef);
            m->postSignalsRef = NULL;
            for (RNEventOp *ev in sigs) {
                if (ev->event) ev->event.signaledValue = ev->value;
            }
        }
    }
    for (unsigned zi = 0; zi < m->nZeroSurfs; zi++) {
        if (m->zeroSurfs[zi]) { CFRelease(m->zeroSurfs[zi]); m->zeroSurfs[zi] = NULL; }
    }
    if (m->postSignalsRef) { CFRelease(m->postSignalsRef); m->postSignalsRef = NULL; }
    cb->gpuEnd = rn_media_time();
    cb->bodyEndT = cb->gpuEnd;
    rn_rt_finish_cb(cb);
    rn_draw_recycle_records(cb->records);
    cb->records = nil;
    cb->keepAlive = nil;
    if (cb->inlineBuf) { free(cb->inlineBuf); cb->inlineBuf = NULL; cb->inlineUsed = cb->inlineCap = 0; }
    if (m->scanOwnerRef) { CFRelease(m->scanOwnerRef); m->scanOwnerRef = NULL; }
    pthread_mutex_lock(&g_rt_async_mu);
    if (m->isScanout && m->scanHead < 2u) {
        atomic_fetch_sub(&g_rt_scan_inflight[m->scanHead], 1);
    } else {
        atomic_fetch_sub(&g_rt_async_out, 1);
    }
    pthread_cond_broadcast(&g_rt_async_cv);
    pthread_mutex_unlock(&g_rt_async_mu);
    free(m);
}


static BOOL rn_rt_read_indirect_args(const rn_m2v_rt_api *api, rn_m2v_rt_device *rtdev,
                                     rn_m2v_rt_buffer *src, uint64_t off, size_t nbytes,
                                     void *outBuf, BOOL *didDrainAsync) {
    if (!api || !rtdev || !src || !outBuf || !nbytes || nbytes > 64) return NO;
    if (didDrainAsync && !*didDrainAsync) {
        rn_rt_async_drain(0);
        *didDrainAsync = YES;
    }
    void *ptr = api->buffer_contents(src);
    if (ptr) {
        memcpy(outBuf, (const uint8_t *)ptr + off, nbytes);
        return YES;
    }
    // Private VRAM indirect buffer: copy into a tiny cached Shared staging buffer.
    static rn_m2v_rt_buffer *s_indStage;
    static pthread_mutex_t s_indMu = PTHREAD_MUTEX_INITIALIZER;
    char err[256] = "";
    pthread_mutex_lock(&s_indMu);
    if (!s_indStage) {
        s_indStage = api->buffer_create(rtdev, 256, 0, NULL, 0, err, sizeof(err));
    }
    BOOL ok = NO;
    if (s_indStage) {
        rn_m2v_rt_cb *scb = api->cb_create(rtdev, err, sizeof(err));
        if (scb) {
            rn_m2v_rt_blit_enc *sbe = api->blit_begin(scb, err, sizeof(err));
            if (sbe) {
                int brc = api->blit_copy_buf(sbe, src, off, s_indStage, 0, (uint64_t)nbytes, err, sizeof(err));
                api->blit_end(sbe);
                if (brc == 0 && api->cb_commit_and_wait(scb, err, sizeof(err)) == 0) {
                    void *sp = api->buffer_contents(s_indStage);
                    if (sp) { memcpy(outBuf, sp, nbytes); ok = YES; }
                }
            }
            api->cb_destroy(scb);
        }
    }
    pthread_mutex_unlock(&s_indMu);
    return ok;
}

static void rn_rt_commit_body(RedNaviMTLCommandBuffer *cb) {
    if (cb->ran) return;
    cb->ran = YES;
    if (!g_rt_scan_dev && cb->dev) g_rt_scan_dev = cb->dev;
    cb->st = MTLCommandBufferStatusCommitted;

    const rn_m2v_rt_api *api = NULL;
    rn_m2v_rt_device *rtdev = NULL;
    NSString *why = nil;
    if (!rn_rt_ensure(&api, &rtdev, &why)) {
        [cb fail:why];
        rn_rt_finish_cb(cb);
        return;
    }

    // Zero-allocation epoch-deduped pre-scan (serialized under commitAsync lock).
    enum {
        RN_RTV_VIEW   = 1u << 0,
        RN_RTV_USE    = 1u << 1,
        RN_RTV_WRITE  = 1u << 2,
        RN_RTV_ZWRITE = 1u << 3,
        RN_RTV_SEED   = 1u << 4,
        RN_RTV_DWRITE = 1u << 5,
        RN_RT_SCAN_CAP = 512,
    };
    static uint32_t g_rt_scan_epoch;
    if (++g_rt_scan_epoch == 0u) g_rt_scan_epoch = 1u;
    const uint32_t epoch = g_rt_scan_epoch;

    static __unsafe_unretained RedNaviMTLBuffer  *s_noCopy[RN_RT_SCAN_CAP];
    static __unsafe_unretained RedNaviMTLTexture *s_surfUsed[RN_RT_SCAN_CAP];
    static __unsafe_unretained RedNaviMTLTexture *s_surfWritten[RN_RT_SCAN_CAP];
    static __unsafe_unretained RedNaviMTLTexture *s_surfZeroWritten[RN_RT_SCAN_CAP];
    static __unsafe_unretained RedNaviMTLTexture *s_surfSeedCheck[RN_RT_SCAN_CAP];
    static __unsafe_unretained RedNaviMTLTexture *s_rtViews[RN_RT_SCAN_CAP];
    static __unsafe_unretained RNRTBufBox        *s_writtenBoxes[64];

    unsigned nNoCopy = 0, nSurfUsed = 0, nSurfWritten = 0, nSurfZeroWritten = 0;
    unsigned nSurfSeedCheck = 0, nRtViews = 0, writtenBoxCount = 0;

    static Class s_clsRP, s_clsBlit, s_clsDisp, s_clsEv, s_clsBar, s_clsFence;
    static dispatch_once_t clsOnce;
    dispatch_once(&clsOnce, ^{
        s_clsRP = [RNRenderPass class];
        s_clsBlit = [RNBlit class];
        s_clsDisp = [RNDispatch class];
        s_clsEv = [RNEventOp class];
        s_clsBar = [RNBarrierOp class];
        s_clsFence = [RNFenceOp class];
    });
    const uint32_t devCaps = rn_rt_cached_device_caps(api, rtdev, NULL);
    for (id rec in cb->records) {
        const Class rcls = object_getClass(rec);
        if (rcls == s_clsRP) {
            RNRenderPass *rp = rec;
            for (unsigned i = 0; i < rp->nt; i++) {
                RedNaviMTLTexture *atts[2] = { rp->tex[i], rp->resolve[i] };
                for (int ai = 0; ai < 2; ai++) {
                    RedNaviMTLTexture *t = atts[ai];
                    if (!t) continue;
                    if (t->parent) {
                        if (t->rtVisitEpoch != epoch) { t->rtVisitEpoch = epoch; t->rtVisitFlags = 0; }
                        if (!(t->rtVisitFlags & RN_RTV_VIEW)) { t->rtVisitFlags |= RN_RTV_VIEW; if (nRtViews < RN_RT_SCAN_CAP) s_rtViews[nRtViews++] = t; }
                    }
                    RedNaviMTLTexture *root = t->parent ? t->parent : t;
                    if (root->srcBuf && root->srcBuf->userPtr && root->srcBuf->rtBuf && !root->srcBuf->rtZeroCopy && root->srcBuf->rtBufEpoch != epoch) {
                        root->srcBuf->rtBufEpoch = epoch;
                        if (nNoCopy < RN_RT_SCAN_CAP) s_noCopy[nNoCopy++] = root->srcBuf;
                    }
                    if (root->rtVisitEpoch != epoch) { root->rtVisitEpoch = epoch; root->rtVisitFlags = 0; }
                    if ((root->surf && !root->zeroCopy) || root->srcRaw || (root->srcBuf && root->rtFallbackBufCopy)) {
                        if (!(root->rtVisitFlags & RN_RTV_USE)) { root->rtVisitFlags |= RN_RTV_USE; if (nSurfUsed < RN_RT_SCAN_CAP) s_surfUsed[nSurfUsed++] = root; }
                        if (root->surf && !root->zeroCopy && !(root->rtVisitFlags & RN_RTV_WRITE)) { root->rtVisitFlags |= RN_RTV_WRITE; if (nSurfWritten < RN_RT_SCAN_CAP) s_surfWritten[nSurfWritten++] = root; }
                    }
                    if (root->surf && root->zeroCopy && !root->displayScan && !root->rtSeedTiled && !root->rtVramTwin &&
                        (!root->usage_ || (root->usage_ & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite))) &&
                        !(root->rtVisitFlags & RN_RTV_ZWRITE)) {
                        root->rtVisitFlags |= RN_RTV_ZWRITE;
                        if (nSurfZeroWritten < RN_RT_SCAN_CAP) s_surfZeroWritten[nSurfZeroWritten++] = root;
                    }
                    if (root->surf && (root->rtSeedTiled || root->rtVramTwin)) {
                        if (!(root->rtVisitFlags & RN_RTV_SEED)) { root->rtVisitFlags |= RN_RTV_SEED; if (nSurfSeedCheck < RN_RT_SCAN_CAP) s_surfSeedCheck[nSurfSeedCheck++] = root; }
                        if (root->rtSeedTiled) root->rtVisitFlags |= RN_RTV_DWRITE;
                    }
                    if (root->rtBufOwner) {
                        __unsafe_unretained RNRTBufBox *bx = (__bridge RNRTBufBox *)(__bridge void *)root->rtBufOwner;
                        BOOL dup = NO;
                        for (unsigned bi = 0; bi < writtenBoxCount; bi++) if (s_writtenBoxes[bi] == bx) { dup = YES; break; }
                        if (!dup && writtenBoxCount < 64) s_writtenBoxes[writtenBoxCount++] = bx;
                    }
                }
            }
            RedNaviMTLTexture *dsAtts[4] = { rp->depthTex, rp->rtStencilTex, rp->rtDepthResolveTex, rp->rtStencilResolveTex };
            for (int di = 0; di < 4; di++) {
                RedNaviMTLTexture *t = dsAtts[di];
                if (!t) continue;
                if (t->parent) {
                    if (t->rtVisitEpoch != epoch) { t->rtVisitEpoch = epoch; t->rtVisitFlags = 0; }
                    if (!(t->rtVisitFlags & RN_RTV_VIEW)) { t->rtVisitFlags |= RN_RTV_VIEW; if (nRtViews < RN_RT_SCAN_CAP) s_rtViews[nRtViews++] = t; }
                }
                RedNaviMTLTexture *root = t->parent ? t->parent : t;
                if (root->rtVisitEpoch != epoch) { root->rtVisitEpoch = epoch; root->rtVisitFlags = 0; }
                if (root->rtBufOwner) {
                    __unsafe_unretained RNRTBufBox *bx = (__bridge RNRTBufBox *)(__bridge void *)root->rtBufOwner;
                    BOOL dup = NO;
                    for (unsigned bi = 0; bi < writtenBoxCount; bi++) if (s_writtenBoxes[bi] == bx) { dup = YES; break; }
                    if (!dup && writtenBoxCount < 64) s_writtenBoxes[writtenBoxCount++] = bx;
                }
            }
            for (RNDraw *dw in rp->draws) {
                if (dw->indexBuf && dw->indexBuf->userPtr && dw->indexBuf->rtBuf && !dw->indexBuf->rtZeroCopy && dw->indexBuf->rtBufEpoch != epoch) {
                    dw->indexBuf->rtBufEpoch = epoch;
                    if (nNoCopy < RN_RT_SCAN_CAP) s_noCopy[nNoCopy++] = dw->indexBuf;
                }
                for (int st = 0; st < 2; st++) {
                    uint32_t bm = dw->bufMask[st] & ~dw->bytesMask[st];
                    while (bm) {
                        const unsigned i = (unsigned)__builtin_ctz(bm);
                        bm &= bm - 1u;
                        RedNaviMTLBuffer *bf = dw->bufs[st][i];
                        if (bf && bf->userPtr && bf->rtBuf && !bf->rtZeroCopy && bf->rtBufEpoch != epoch) {
                            bf->rtBufEpoch = epoch;
                            if (nNoCopy < RN_RT_SCAN_CAP) s_noCopy[nNoCopy++] = bf;
                        }
                    }
                    uint32_t tm = dw->texMask[st];
                    while (tm) {
                        const unsigned i = (unsigned)__builtin_ctz(tm);
                        tm &= tm - 1u;
                        RedNaviMTLTexture *t = dw->texs[st][i];
                        if (!t) continue;
                        if (t->parent) {
                            if (t->rtVisitEpoch != epoch) { t->rtVisitEpoch = epoch; t->rtVisitFlags = 0; }
                            if (!(t->rtVisitFlags & RN_RTV_VIEW)) { t->rtVisitFlags |= RN_RTV_VIEW; if (nRtViews < RN_RT_SCAN_CAP) s_rtViews[nRtViews++] = t; }
                        }
                        RedNaviMTLTexture *root = t->parent ? t->parent : t;
                        if (root->srcBuf && root->srcBuf->userPtr && root->srcBuf->rtBuf && !root->srcBuf->rtZeroCopy && root->srcBuf->rtBufEpoch != epoch) {
                            root->srcBuf->rtBufEpoch = epoch;
                            if (nNoCopy < RN_RT_SCAN_CAP) s_noCopy[nNoCopy++] = root->srcBuf;
                        }
                        if (root->rtVisitEpoch != epoch) { root->rtVisitEpoch = epoch; root->rtVisitFlags = 0; }
                        if ((root->surf && !root->zeroCopy) || root->srcRaw || (root->srcBuf && root->rtFallbackBufCopy)) {
                            if (!(root->rtVisitFlags & RN_RTV_USE)) { root->rtVisitFlags |= RN_RTV_USE; if (nSurfUsed < RN_RT_SCAN_CAP) s_surfUsed[nSurfUsed++] = root; }
                        }
                        if (root->surf && (root->rtSeedTiled || root->rtVramTwin) && !(root->rtVisitFlags & RN_RTV_SEED)) {
                            root->rtVisitFlags |= RN_RTV_SEED;
                            if (nSurfSeedCheck < RN_RT_SCAN_CAP) s_surfSeedCheck[nSurfSeedCheck++] = root;
                        }
                    }
                }
            }
        } else if (rcls == s_clsDisp) {
            RNDispatch *d = rec;
            uint32_t dbm = d->bufMask;
            while (dbm) {
                const unsigned i = (unsigned)__builtin_ctz(dbm); dbm &= dbm - 1u;
                RedNaviMTLBuffer *bf = d->bufs[i];
                if (bf && bf->userPtr && bf->rtBuf && !bf->rtZeroCopy && bf->rtBufEpoch != epoch) {
                    bf->rtBufEpoch = epoch;
                    if (nNoCopy < RN_RT_SCAN_CAP) s_noCopy[nNoCopy++] = bf;
                }
            }
            uint32_t dtm = d->texMask;
            while (dtm) {
                const unsigned i = (unsigned)__builtin_ctz(dtm); dtm &= dtm - 1u;
                RedNaviMTLTexture *t = d->texs[i];
                if (!t) continue;
                if (t->parent) {
                    if (t->rtVisitEpoch != epoch) { t->rtVisitEpoch = epoch; t->rtVisitFlags = 0; }
                    if (!(t->rtVisitFlags & RN_RTV_VIEW)) { t->rtVisitFlags |= RN_RTV_VIEW; if (nRtViews < RN_RT_SCAN_CAP) s_rtViews[nRtViews++] = t; }
                }
                RedNaviMTLTexture *root = t->parent ? t->parent : t;
                if (root->srcBuf && root->srcBuf->userPtr && root->srcBuf->rtBuf && !root->srcBuf->rtZeroCopy && root->srcBuf->rtBufEpoch != epoch) {
                    root->srcBuf->rtBufEpoch = epoch;
                    if (nNoCopy < RN_RT_SCAN_CAP) s_noCopy[nNoCopy++] = root->srcBuf;
                }
                if (root->rtVisitEpoch != epoch) { root->rtVisitEpoch = epoch; root->rtVisitFlags = 0; }
                if ((root->surf && !root->zeroCopy) || root->srcRaw || (root->srcBuf && root->rtFallbackBufCopy)) {
                    if (!(root->rtVisitFlags & RN_RTV_USE)) { root->rtVisitFlags |= RN_RTV_USE; if (nSurfUsed < RN_RT_SCAN_CAP) s_surfUsed[nSurfUsed++] = root; }
                    if (root->surf && !root->zeroCopy && !(root->rtVisitFlags & RN_RTV_WRITE)) { root->rtVisitFlags |= RN_RTV_WRITE; if (nSurfWritten < RN_RT_SCAN_CAP) s_surfWritten[nSurfWritten++] = root; }
                }
                if (root->surf && root->zeroCopy && !root->displayScan && !root->rtSeedTiled && !root->rtVramTwin &&
                    (!root->usage_ || (root->usage_ & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite))) &&
                    !(root->rtVisitFlags & RN_RTV_ZWRITE)) {
                    root->rtVisitFlags |= RN_RTV_ZWRITE;
                    if (nSurfZeroWritten < RN_RT_SCAN_CAP) s_surfZeroWritten[nSurfZeroWritten++] = root;
                }
                if (root->surf && (root->rtSeedTiled || root->rtVramTwin)) {
                    if (!(root->rtVisitFlags & RN_RTV_SEED)) { root->rtVisitFlags |= RN_RTV_SEED; if (nSurfSeedCheck < RN_RT_SCAN_CAP) s_surfSeedCheck[nSurfSeedCheck++] = root; }
                    if (root->rtSeedTiled) root->rtVisitFlags |= RN_RTV_DWRITE;
                }
                if (root->rtBufOwner) {
                    __unsafe_unretained RNRTBufBox *bx = (__bridge RNRTBufBox *)(__bridge void *)root->rtBufOwner;
                    BOOL dup = NO;
                    for (unsigned bi = 0; bi < writtenBoxCount; bi++) if (s_writtenBoxes[bi] == bx) { dup = YES; break; }
                    if (!dup && writtenBoxCount < 64) s_writtenBoxes[writtenBoxCount++] = bx;
                }
            }
        } else if (rcls == s_clsBlit) {
            RNBlit *b = rec;
            if (b->sb && b->sb->userPtr && b->sb->rtBuf && !b->sb->rtZeroCopy && b->sb->rtBufEpoch != epoch) {
                b->sb->rtBufEpoch = epoch;
                if (nNoCopy < RN_RT_SCAN_CAP) s_noCopy[nNoCopy++] = b->sb;
            }
            if (b->db && b->db->userPtr && b->db->rtBuf && !b->db->rtZeroCopy && b->db->rtBufEpoch != epoch) {
                b->db->rtBufEpoch = epoch;
                if (nNoCopy < RN_RT_SCAN_CAP) s_noCopy[nNoCopy++] = b->db;
            }
            RedNaviMTLTexture *bts[2] = { b->st, b->dt };
            for (int ti = 0; ti < 2; ti++) {
                RedNaviMTLTexture *t = bts[ti];
                if (!t) continue;
                const BOOL wr = (ti == 1);
                if (t->parent) {
                    if (t->rtVisitEpoch != epoch) { t->rtVisitEpoch = epoch; t->rtVisitFlags = 0; }
                    if (!(t->rtVisitFlags & RN_RTV_VIEW)) { t->rtVisitFlags |= RN_RTV_VIEW; if (nRtViews < RN_RT_SCAN_CAP) s_rtViews[nRtViews++] = t; }
                }
                RedNaviMTLTexture *root = t->parent ? t->parent : t;
                if (root->srcBuf && root->srcBuf->userPtr && root->srcBuf->rtBuf && !root->srcBuf->rtZeroCopy && root->srcBuf->rtBufEpoch != epoch) {
                    root->srcBuf->rtBufEpoch = epoch;
                    if (nNoCopy < RN_RT_SCAN_CAP) s_noCopy[nNoCopy++] = root->srcBuf;
                }
                if (root->rtVisitEpoch != epoch) { root->rtVisitEpoch = epoch; root->rtVisitFlags = 0; }
                if ((root->surf && !root->zeroCopy) || root->srcRaw || (root->srcBuf && root->rtFallbackBufCopy)) {
                    if (!(root->rtVisitFlags & RN_RTV_USE)) { root->rtVisitFlags |= RN_RTV_USE; if (nSurfUsed < RN_RT_SCAN_CAP) s_surfUsed[nSurfUsed++] = root; }
                    if (wr && root->surf && !root->zeroCopy && !(root->rtVisitFlags & RN_RTV_WRITE)) { root->rtVisitFlags |= RN_RTV_WRITE; if (nSurfWritten < RN_RT_SCAN_CAP) s_surfWritten[nSurfWritten++] = root; }
                }
                if (wr && root->surf && root->zeroCopy && !root->displayScan && !root->rtSeedTiled && !root->rtVramTwin &&
                    !(root->rtVisitFlags & RN_RTV_ZWRITE)) {
                    root->rtVisitFlags |= RN_RTV_ZWRITE;
                    if (nSurfZeroWritten < RN_RT_SCAN_CAP) s_surfZeroWritten[nSurfZeroWritten++] = root;
                }
                if (root->surf && (root->rtSeedTiled || root->rtVramTwin)) {
                    if (!(root->rtVisitFlags & RN_RTV_SEED)) { root->rtVisitFlags |= RN_RTV_SEED; if (nSurfSeedCheck < RN_RT_SCAN_CAP) s_surfSeedCheck[nSurfSeedCheck++] = root; }
                    if (wr && root->rtSeedTiled) root->rtVisitFlags |= RN_RTV_DWRITE;
                }
                if (wr && root->rtBufOwner) {
                    __unsafe_unretained RNRTBufBox *bx = (__bridge RNRTBufBox *)(__bridge void *)root->rtBufOwner;
                    BOOL dup = NO;
                    for (unsigned bi = 0; bi < writtenBoxCount; bi++) if (s_writtenBoxes[bi] == bx) { dup = YES; break; }
                    if (!dup && writtenBoxCount < 64) s_writtenBoxes[writtenBoxCount++] = bx;
                }
            }
        }
    }

    BOOL drainedAsync = NO;
    if (nNoCopy) {
        const uint64_t tDr0 = mach_absolute_time();
        rn_rt_async_drain(0);
        atomic_fetch_add(&g_rt_drain_count, 1);
        __atomic_fetch_add(&rn_vk_fence_ticks, mach_absolute_time() - tDr0, __ATOMIC_RELAXED);
        drainedAsync = YES;
    }

    if (nNoCopy) {
        const uint64_t tNc = mach_absolute_time();
        for (unsigned i = 0; i < nNoCopy; i++) {
            RedNaviMTLBuffer *bf = s_noCopy[i];
            void *dst = api->buffer_contents(bf->rtBuf);
            if (dst && bf->userPtr && bf->len) (void)rn_copy_from_caller(dst, bf->userPtr, bf->len);
        }
        rn_ph(4, tNc);
    }
    if (nSurfUsed || nSurfSeedCheck) {
        const uint64_t tSi = mach_absolute_time();
        const int selfQ = cb->queuedTex ? 1 : 0;
        for (unsigned i = 0; i < nSurfUsed; i++) {
            RedNaviMTLTexture *t = s_surfUsed[i];
            if (t->surf && !t->zeroCopy) rn_rt_sync_iosurface_in(t, &drainedAsync, selfQ);
            if (t->srcRaw || (t->srcBuf && t->rtFallbackBufCopy)) rn_rt_sync_srcraw_in(t, &drainedAsync, selfQ);
        }
        for (unsigned i = 0; i < nSurfSeedCheck; i++) {
            RedNaviMTLTexture *t = s_surfSeedCheck[i];
            BOOL demote = (t->rtVisitEpoch == epoch && (t->rtVisitFlags & RN_RTV_DWRITE) != 0);
            if (!demote && t->rtBufOwner && writtenBoxCount) {
                __unsafe_unretained RNRTBufBox *bx = (__bridge RNRTBufBox *)(__bridge void *)t->rtBufOwner;
                for (unsigned bi = 0; bi < writtenBoxCount; bi++) {
                    if (s_writtenBoxes[bi] == bx) { demote = YES; break; }
                }
            }
            if (t->rtVramTwin) {
                rn_rt_vram_check_or_fallback(api, rtdev, t);
            } else if (demote) {
                if (!drainedAsync) {
                    const uint64_t tDr0 = mach_absolute_time();
                    rn_rt_async_drain(0);
                    atomic_fetch_add(&g_rt_drain_count, 1);
                    __atomic_fetch_add(&rn_vk_fence_ticks, mach_absolute_time() - tDr0, __ATOMIC_RELAXED);
                    drainedAsync = YES;
                }
                rn_rt_demote(api, rtdev, t);
            } else {
                if (t->rtSeedTiled && t->surf && IOSurfaceGetPlaneCount(t->surf) == 2 &&
                    rn_rt_vram_try_promote(api, rtdev, t)) {
                    // Promoted cached tiled YCbCr texture to producer-published VRAM twin.
                } else {
                    rn_rt_iosurf_check_seed(api, t);
                }
            }
        }
        rn_ph(3, tSi);
    }
    if (nRtViews) {
        for (unsigned i = 0; i < nRtViews; i++) {
            rn_rt_refresh_view(api, rtdev, s_rtViews[i]);
        }
    }
    if (rn_is_ws()) [cb publishScheduled];

    char err[512] = "";
    rn_m2v_rt_cb *rcb = api->cb_create(rtdev, err, sizeof(err));
    if (!rcb) {
        [cb fail:[NSString stringWithFormat:@"m2v-rt cb_create: %s", err]];
        rn_rt_finish_cb(cb);
        return;
    }

    rn_m2v_rt_comp_enc *cenc = NULL;
    rn_m2v_rt_blit_enc *benc = NULL;
    NSMutableArray<RNEventOp *> *postSignals = nil;
    rn_m2v_rt_texture *scanSrc = NULL;
    RNRTTexBox *scanOwner = nil;
    MTLPixelFormat scanSrcPf = MTLPixelFormatBGRA8Unorm;
    size_t scanW = 0, scanH = 0;
    uint32_t scanId = 0;
    RNRTScanSet *scanSetRef = NULL;
    BOOL scanStaged = NO, scanDirectCopy = NO;
    uint32_t scanSlot = 0, scanHead = 0;
    uint64_t passCount = 0;
    const uint64_t tEnc0 = mach_absolute_time();

    // Per-compute-encoder state cache (reset whenever cenc is opened).
    rn_m2v_rt_compute_pso *cLastPso = NULL;
    uint32_t cCurEncId = 0;
    uint8_t cCurConc = 0;
    uint32_t prevCBufMask = 0, prevCTexMask = 0, prevCSampMask = 0;
    rn_m2v_rt_vft *cLastVft[RN_MTL_SLOTS] = {0};
    rn_m2v_rt_buffer *cLastBuf[RN_MTL_SLOTS] = {0};
    uint64_t cLastOff[RN_MTL_SLOTS] = {0};
    const void *cLastBytesPtr[RN_MTL_SLOTS] = {0};
    size_t cLastBytesLen[RN_MTL_SLOTS] = {0};
    rn_m2v_rt_texture *cLastTex[RN_MTL_SLOTS] = {0};
    rn_m2v_rt_sampler *cLastSamp[16] = {0};
    uint32_t cLastTgLen[RN_TG_SLOTS] = {0};

    cb->hostStart = rn_media_time();
    cb->gpuStart = cb->hostStart;

    for (id rec in cb->records) {
        if (cb->st == MTLCommandBufferStatusError) break;

        const Class ecls = object_getClass(rec);
        if (ecls == s_clsDisp) {
            if (benc) { api->blit_end(benc); benc = NULL; }
            RNDispatch *d = rec;
            if (!d->pso || !d->pso->rtPso) { [cb fail:@"m2v-rt: dispatch without runtime compute PSO"]; break; }
            if (cenc && (d->encId != cCurEncId || d->concurrent != cCurConc)) {
                api->comp_end(cenc);
                cenc = NULL;
            }
            if (!cenc) {
                cenc = api->comp_begin_type
                    ? api->comp_begin_type(rcb, d->concurrent ? 1u : 0u, err, sizeof(err))
                    : api->comp_begin(rcb, err, sizeof(err));
                if (!cenc) { [cb fail:[NSString stringWithFormat:@"m2v-rt comp_begin: %s", err]]; break; }
                cCurEncId = d->encId;
                cCurConc = d->concurrent;
                cLastPso = NULL;
                prevCBufMask = prevCTexMask = prevCSampMask = 0;
                memset(cLastVft, 0, sizeof(cLastVft));
                memset(cLastBuf, 0, sizeof(cLastBuf));
                memset(cLastOff, 0, sizeof(cLastOff));
                memset(cLastBytesPtr, 0, sizeof(cLastBytesPtr));
                memset(cLastBytesLen, 0, sizeof(cLastBytesLen));
                memset(cLastTex, 0, sizeof(cLastTex));
                memset(cLastSamp, 0, sizeof(cLastSamp));
                memset(cLastTgLen, 0, sizeof(cLastTgLen));
            }
            if (d->pso->rtPso != cLastPso) {
                if (api->comp_set_pso(cenc, d->pso->rtPso, err, sizeof(err)) != 0) {
                    [cb fail:[NSString stringWithFormat:@"m2v-rt comp_set_pso: %s", err]]; break;
                }
                cLastPso = d->pso->rtPso;
            }
            uint32_t curCBuf = 0, curCTex = 0, curCSamp = 0;
            uint32_t cbm = d->vftMask | d->bufMask | d->bytesMask;
            while (cbm) {
                const unsigned i = (unsigned)__builtin_ctz(cbm); cbm &= cbm - 1u;
                const uint32_t bit = 1u << i;
                if ((d->vftMask & bit) && d->vfts[i] && d->vfts[i]->rtVft) curCBuf |= bit;
                else if ((d->bufMask & bit) && d->bufs[i] && d->bufs[i]->rtBuf) curCBuf |= bit;
                else if ((d->bytesMask & bit) && (d->bytesLen[i] || d->bytesAt[i])) curCBuf |= bit;
            }
            uint32_t ctm = d->texMask;
            while (ctm) {
                const unsigned i = (unsigned)__builtin_ctz(ctm); ctm &= ctm - 1u;
                if (d->texs[i] && d->texs[i]->rtTex) curCTex |= (1u << i);
            }
            uint32_t csm = d->sampMask & 0xFFFFu;
            while (csm) {
                const unsigned i = (unsigned)__builtin_ctz(csm); csm &= csm - 1u;
                if (d->samps[i] && d->samps[i]->rtSamp) curCSamp |= (1u << i);
            }
            uint32_t btodo = curCBuf | prevCBufMask;
            while (btodo) {
                const unsigned i = (unsigned)__builtin_ctz(btodo);
                btodo &= btodo - 1u;
                const uint32_t bit = 1u << i;
                if (curCBuf & bit) {
                    if ((d->vftMask & bit) && d->vfts[i] && d->vfts[i]->rtVft) {
                        rn_m2v_rt_vft *vf = d->vfts[i]->rtVft;
                        if (vf != cLastVft[i]) {
                            api->comp_set_vft(cenc, vf, i, err, sizeof(err));
                            cLastVft[i] = vf; cLastBuf[i] = NULL; cLastBytesPtr[i] = NULL; cLastBytesLen[i] = 0;
                        }
                    } else if ((d->bufMask & bit) && d->bufs[i] && d->bufs[i]->rtBuf) {
                        rn_m2v_rt_buffer *bf = d->bufs[i]->rtBuf;
                        const uint64_t off = d->offs[i];
                        if (bf != cLastBuf[i] || off != cLastOff[i] || cLastVft[i] || cLastBytesPtr[i]) {
                            api->comp_set_buffer(cenc, bf, off, i, err, sizeof(err));
                            cLastBuf[i] = bf; cLastOff[i] = off; cLastVft[i] = NULL; cLastBytesPtr[i] = NULL; cLastBytesLen[i] = 0;
                        }
                    } else if ((d->bytesMask & bit) && (d->bytesLen[i] || d->bytesAt[i])) {
                        const void *bp = d->bytesLen[i] ? (cb->inlineBuf + d->bytesOff[i]) : d->bytesAt[i].bytes;
                        const size_t bl = d->bytesLen[i] ? d->bytesLen[i] : d->bytesAt[i].length;
                        const BOOL same = (cLastBytesPtr[i] && bl == cLastBytesLen[i] &&
                                           (bp == cLastBytesPtr[i] || (bl <= 256 && memcmp(bp, cLastBytesPtr[i], bl) == 0)));
                        if (!same || cLastVft[i] || cLastBuf[i]) {
                            api->comp_set_bytes(cenc, bp, bl, i, err, sizeof(err));
                            cLastBytesPtr[i] = bp; cLastBytesLen[i] = bl; cLastVft[i] = NULL; cLastBuf[i] = NULL; cLastOff[i] = 0;
                        }
                    }
                } else {
                    api->comp_set_buffer(cenc, NULL, 0, i, err, sizeof(err));
                    cLastVft[i] = NULL; cLastBuf[i] = NULL; cLastOff[i] = 0; cLastBytesPtr[i] = NULL; cLastBytesLen[i] = 0;
                }
            }
            uint32_t ttodo = curCTex | prevCTexMask;
            while (ttodo) {
                const unsigned i = (unsigned)__builtin_ctz(ttodo);
                ttodo &= ttodo - 1u;
                const uint32_t bit = 1u << i;
                rn_m2v_rt_texture *tx = (curCTex & bit) ? d->texs[i]->rtTex : NULL;
                if (tx != cLastTex[i]) {
                    api->comp_set_texture(cenc, tx, i, err, sizeof(err));
                    cLastTex[i] = tx;
                }
            }
            uint32_t stodo = curCSamp | prevCSampMask;
            while (stodo) {
                const unsigned i = (unsigned)__builtin_ctz(stodo);
                stodo &= stodo - 1u;
                const uint32_t bit = 1u << i;
                rn_m2v_rt_sampler *sp = (curCSamp & bit) ? d->samps[i]->rtSamp : NULL;
                if (sp != cLastSamp[i]) {
                    api->comp_set_sampler(cenc, sp, i, err, sizeof(err));
                    cLastSamp[i] = sp;
                }
            }
            prevCBufMask = curCBuf;
            prevCTexMask = curCTex;
            prevCSampMask = curCSamp;
            uint8_t tgm = d->tgMask;
            while (tgm) {
                const unsigned i = (unsigned)__builtin_ctz(tgm); tgm &= (uint8_t)(tgm - 1u);
                if (d->tgLen[i] && d->tgLen[i] != cLastTgLen[i]) {
                    api->comp_set_tg_len(cenc, d->tgLen[i], i, err, sizeof(err));
                    cLastTgLen[i] = d->tgLen[i];
                }
            }
            const uint32_t tpt[3] = {
                (uint32_t)MAX((NSUInteger)1, d->tpt.width),
                (uint32_t)MAX((NSUInteger)1, d->tpt.height),
                (uint32_t)MAX((NSUInteger)1, d->tpt.depth),
            };
            int rc;
            if (d->useThreads) {
                const uint32_t th[3] = {
                    (uint32_t)MAX((NSUInteger)1, d->threads.width),
                    (uint32_t)MAX((NSUInteger)1, d->threads.height),
                    (uint32_t)MAX((NSUInteger)1, d->threads.depth),
                };
                rc = api->comp_dispatch_threads(cenc, th, tpt, err, sizeof(err));
            } else {
                const uint32_t gr[3] = {
                    (uint32_t)MAX((NSUInteger)1, d->groups.width),
                    (uint32_t)MAX((NSUInteger)1, d->groups.height),
                    (uint32_t)MAX((NSUInteger)1, d->groups.depth),
                };
                rc = api->comp_dispatch_threadgroups(cenc, gr, tpt, err, sizeof(err));
            }
            if (rc != 0) { [cb fail:[NSString stringWithFormat:@"m2v-rt dispatch: %s", err]]; break; }

        } else if (ecls == s_clsRP) {
            passCount++;
            if (cenc) { api->comp_end(cenc); cenc = NULL; }
            if (benc) { api->blit_end(benc); benc = NULL; }
            RNRenderPass *rp = rec;
            rn_m2v_rt_pass_desc pd;
            memset(&pd, 0, sizeof(pd));
            pd.ncolor = rp->nt;
            pd.render_target_width = rp->areaW;
            pd.render_target_height = rp->areaH;
            BOOL checkedScissorPartial = NO;
            BOOL hasPartialScissor = NO;
            for (unsigned i = 0; i < rp->nt && i < 8; i++) {
                if (!rp->tex[i] || !rp->tex[i]->rtTex) continue;
                RedNaviMTLTexture *ri = rp->tex[i]->parent ? rp->tex[i]->parent : rp->tex[i];
                pd.colors[i].texture = rp->tex[i]->rtTex;
                const BOOL doColorRes = (rp->rtStore[i] == 2u || rp->rtStore[i] == 3u);
                pd.colors[i].resolve_texture = (doColorRes && rp->resolve[i] && rp->resolve[i]->rtTex) ? rp->resolve[i]->rtTex : NULL;
                pd.colors[i].level = rp->rtLevel[i];
                pd.colors[i].slice = rp->rtSlice[i];
                pd.colors[i].depth_plane = rp->rtDepthPlane[i];
                pd.colors[i].resolve_level = rp->rtResolveLevel[i];
                pd.colors[i].resolve_slice = rp->rtResolveSlice[i];
                pd.colors[i].resolve_depth_plane = rp->rtResolveDepthPlane[i];
                uint32_t la = rp->rtLoad[i];
                if (la == 0u) {
                    if (ri->displayScan) {
                        la = 1u;
                    } else if (rn_is_ws() && ri->surf != NULL) {
                        BOOL isPartial = (rp->areaW > 0 && rp->areaW < (uint32_t)ri->w) ||
                                         (rp->areaH > 0 && rp->areaH < (uint32_t)ri->h);
                        if (!isPartial && !checkedScissorPartial) {
                            checkedScissorPartial = YES;
                            for (RNDraw *dk in rp->draws) {
                                if (dk->hasScissor && (dk->scissor[0] > 0 || dk->scissor[1] > 0 ||
                                                       dk->scissor[2] < (uint32_t)ri->w || dk->scissor[3] < (uint32_t)ri->h)) {
                                    hasPartialScissor = YES;
                                    break;
                                }
                            }
                        }
                        if (isPartial || hasPartialScissor) la = 1u;
                    }
                }
                pd.colors[i].load_action = la;
                pd.colors[i].store_action = rp->rtStore[i];
                for (int c = 0; c < 4; c++) pd.colors[i].clear_rgba[c] = rp->clearColor[i][c];
            }
            if (rp->depthTex && rp->depthTex->rtTex) {
                pd.depth_texture = rp->depthTex->rtTex;
                pd.depth_level = rp->rtDepthLevel;
                pd.depth_slice = rp->rtDepthSlice;
                pd.depth_load = rp->rtDepthLoad;
                pd.depth_store = rp->rtDepthStore;
                pd.clear_depth = rp->depthValue;
                if ((rp->rtDepthStore == 2u || rp->rtDepthStore == 3u) && rp->rtDepthResolveTex && rp->rtDepthResolveTex->rtTex) {
                    pd.depth_resolve_tex = rp->rtDepthResolveTex->rtTex;
                    pd.depth_resolve_level = rp->rtDepthResolveLevel;
                    pd.depth_resolve_slice = rp->rtDepthResolveSlice;
                    pd.depth_resolve_depth_plane = rp->rtDepthResolveDepthPlane;
                    pd.depth_resolve_filter = rp->rtDepthResolveFilter;
                }
            }
            if (rp->rtStencilTex && rp->rtStencilTex->rtTex) {
                pd.stencil_texture = rp->rtStencilTex->rtTex;
                pd.stencil_level = rp->rtStencilLevel;
                pd.stencil_slice = rp->rtStencilSlice;
                pd.stencil_load = rp->rtStencilLoad;
                pd.stencil_store = rp->rtStencilStore;
                pd.clear_stencil = rp->stencilValue;
                if ((rp->rtStencilStore == 2u || rp->rtStencilStore == 3u) && rp->rtStencilResolveTex && rp->rtStencilResolveTex->rtTex) {
                    pd.stencil_resolve_tex = rp->rtStencilResolveTex->rtTex;
                    pd.stencil_resolve_level = rp->rtStencilResolveLevel;
                    pd.stencil_resolve_slice = rp->rtStencilResolveSlice;
                    pd.stencil_resolve_depth_plane = rp->rtStencilResolveDepthPlane;
                    pd.stencil_resolve_filter = rp->rtStencilResolveFilter;
                }
            }
            BOOL useOpenGLMode = rp->rtOpenGLMode;
            if (!useOpenGLMode) {
                for (RNDraw *dk in rp->draws) {
                    if (dk->pso && dk->pso->openglClip) { useOpenGLMode = YES; break; }
                }
            }
            pd.open_gl_mode = useOpenGLMode ? 1u : 0u;
            if (rp->draws.count == 0) {
                BOOL keepPass = (pd.depth_texture && pd.depth_load == 2u) ||
                                (pd.stencil_texture && pd.stencil_load == 2u);
                for (unsigned i = 0; !keepPass && i < rp->nt && i < 8; i++) {
                    if (!pd.colors[i].texture) continue;
                    RedNaviMTLTexture *ri = rp->tex[i]->parent ? rp->tex[i]->parent : rp->tex[i];
                    if (pd.colors[i].load_action == 2u || pd.colors[i].resolve_texture || ri->displayScan) keepPass = YES;
                }
                if (!keepPass) {
                    atomic_fetch_add(&g_rt_pass_noop, 1);
                    continue;
                }
            }
            // Pre-read any indirect draw arguments before rend_begin (if any draw uses indirectBuf).
            BOOL hasAnyIndirect = NO;
            for (RNDraw *dk in rp->draws) {
                if (dk->indirectBuf && dk->indirectBuf->rtBuf) { hasAnyIndirect = YES; break; }
            }
            uint32_t indArgsBuf[32][5];
            uint8_t  indArgsValid[32];
            memset(indArgsValid, 0, sizeof(indArgsValid));
            if (hasAnyIndirect) {
                // Flush any prior compute/blit encoders recorded in this CB so Private indirect writes are visible.
                if (cenc || benc) {
                    if (cenc) { api->comp_end(cenc); cenc = NULL; }
                    if (benc) { api->blit_end(benc); benc = NULL; }
                    if (api->cb_commit_and_wait(rcb, err, sizeof(err)) != 0) {
                        [cb fail:[NSString stringWithFormat:@"m2v-rt pre-indirect flush: %s", err]];
                        break;
                    }
                    api->cb_destroy(rcb);
                    rcb = api->cb_create(rtdev, err, sizeof(err));
                    if (!rcb) { [cb fail:[NSString stringWithFormat:@"m2v-rt pre-indirect cb_create: %s", err]]; break; }
                    drainedAsync = YES;
                }
                unsigned di = 0;
                for (RNDraw *dk in rp->draws) {
                    if (di < 32u && dk->indirectBuf && dk->indirectBuf->rtBuf) {
                        const size_t nb = dk->indexBuf ? 20u : 16u;
                        if (rn_rt_read_indirect_args(api, rtdev, dk->indirectBuf->rtBuf, dk->indirectOffset, nb, indArgsBuf[di], &drainedAsync)) {
                            indArgsValid[di] = 1u;
                        }
                    }
                    di++;
                }
            }
            unsigned rpDrawIdx = 0;
            rn_m2v_rt_rend_enc *renc = api->rend_begin(rcb, &pd, err, sizeof(err));
            if (!renc) { [cb fail:[NSString stringWithFormat:@"m2v-rt rend_begin: %s", err]]; break; }
            for (RNFenceOp *fo in rp->preFences) {
                if (!fo->fence || !fo->fence->rtFence) continue;
                int frc = fo->isWait
                    ? api->rend_wait_fence(renc, fo->fence->rtFence, fo->stages, err, sizeof(err))
                    : api->rend_update_fence(renc, fo->fence->rtFence, fo->stages, err, sizeof(err));
                if (frc != 0) rn_log("m2v-rt rend pre-fence(%d) failed: %s", (int)fo->isWait, err);
            }

            // Per-render-encoder state-delta cache.
            uint32_t lastPrimMode = UINT32_MAX, lastPrimIdx = 0;
            BOOL hasLastDbias = NO; float lastDbias[3] = {0};
            BOOL hasLastDclip = NO; uint32_t lastDclip = 0;
            BOOL hasLastFill = NO; uint32_t lastFill = 0;
            BOOL hasLastProv = NO; uint32_t lastProv = 0;
            BOOL hasLastLw = NO; float lastLw = 1.0f;
            uint32_t lastVpCount = 0; double lastVps[16][6];
            uint32_t lastScCount = 0; uint32_t lastScs[16][4];
            uint32_t lastVStrideMask = 0; uint64_t lastVStrides[RN_MTL_SLOTS] = {0};
            uint32_t lastSampLodMask[2] = {0, 0};
            rn_m2v_rt_render_pso *lastPso = NULL;
            BOOL hasLastDs = NO; rn_m2v_rt_ds *lastDs = NULL;
            BOOL hasLastCull = NO; uint32_t lastCull = 0;
            BOOL hasLastWind = NO; uint32_t lastWind = 0;
            BOOL lastHasVp = NO; double lastVp[6] = {0};
            BOOL lastHasSc = NO; uint32_t lastSc[4] = {0};
            BOOL lastHasBlend = NO; float lastBlend[4] = {0};
            BOOL hasLastSref = NO; uint32_t lastSref[2] = {0};
            uint32_t prevBufMask[2] = {0, 0}, prevTexMask[2] = {0, 0}, prevSampMask[2] = {0, 0};
            uint32_t hasBuf[2] = {0, 0}, hasBytes[2] = {0, 0}, hasTex[2] = {0, 0}, hasSamp[2] = {0, 0};
            rn_m2v_rt_buffer *lastBuf[2][RN_MTL_SLOTS];
            uint64_t lastOff[2][RN_MTL_SLOTS];
            const void *lastBytesPtr[2][RN_MTL_SLOTS];
            size_t lastBytesLen[2][RN_MTL_SLOTS];
            rn_m2v_rt_texture *lastTex[2][RN_MTL_SLOTS];
            rn_m2v_rt_sampler *lastSamp[2][16];

            uint32_t defScW = 0u, defScH = 0u;
            for (unsigned i = 0; i < rp->nt && i < 8; i++) {
                if (rp->tex[i]) {
                    defScW = (uint32_t)MAX((NSUInteger)1, rp->tex[i]->w >> rp->rtLevel[i]);
                    defScH = (uint32_t)MAX((NSUInteger)1, rp->tex[i]->h >> rp->rtLevel[i]);
                    break;
                }
            }
            if (!defScW && !defScH && rp->depthTex) {
                defScW = (uint32_t)MAX((NSUInteger)1, rp->depthTex->w >> rp->rtDepthLevel);
                defScH = (uint32_t)MAX((NSUInteger)1, rp->depthTex->h >> rp->rtDepthLevel);
            }
            if (!defScW && !defScH && rp->rtStencilTex) {
                defScW = (uint32_t)MAX((NSUInteger)1, rp->rtStencilTex->w >> rp->rtStencilLevel);
                defScH = (uint32_t)MAX((NSUInteger)1, rp->rtStencilTex->h >> rp->rtStencilLevel);
            }

            for (RNDraw *dw in rp->draws) {
                if (!dw->pso || dw->pso->discard) continue;
                if (!dw->pso->rtPso) { [cb fail:@"m2v-rt: draw without runtime render PSO"]; break; }
                if (dw->barrierBefore && api->rend_texture_barrier) {
                    if (api->rend_texture_barrier(renc, err, sizeof(err)) != 0)
                        rn_log("m2v-rt texture_barrier failed: %s", err);
                }
                if (dw->pso->rtPso != lastPso) {
                    if (api->rend_set_pso(renc, dw->pso->rtPso, err, sizeof(err)) != 0) {
                        [cb fail:[NSString stringWithFormat:@"m2v-rt rend_set_pso: %s", err]]; break;
                    }
                    lastPso = dw->pso->rtPso;
                }
                rn_m2v_rt_ds *curDs = (dw->dsObj && dw->dsObj->rtDs) ? dw->dsObj->rtDs : NULL;
                if (!hasLastDs || curDs != lastDs) {
                    api->rend_set_ds(renc, curDs);
                    hasLastDs = YES; lastDs = curDs;
                }
                if (!hasLastCull || dw->cull != lastCull) {
                    api->rend_set_cull(renc, dw->cull);
                    hasLastCull = YES; lastCull = dw->cull;
                }
                const uint32_t curWind = dw->clockwise ? 1u : 0u;
                if (!hasLastWind || curWind != lastWind) {
                    api->rend_set_winding(renc, curWind);
                    hasLastWind = YES; lastWind = curWind;
                }
                {
                    const BOOL canListRestart = useOpenGLMode && ((devCaps & RN_M2V_CAP_PRIM_RESTART_IN_LISTS) != 0);
                    uint32_t prMode = canListRestart ? RN_M2V_PRIM_RESTART_ALL_ONES_IN_LISTS : RN_M2V_PRIM_RESTART_ALL_ONES;
                    uint32_t prIdx = 0xFFFFFFFFu;
                    if (dw->primRestartState == 1u) {
                        prMode = RN_M2V_PRIM_RESTART_NEVER;
                    } else if (dw->primRestartState == 2u) {
                        prMode = canListRestart ? RN_M2V_PRIM_RESTART_ALL_ONES_IN_LISTS : RN_M2V_PRIM_RESTART_ALL_ONES;
                    } else if (dw->primRestartState == 3u) {
                        prMode = canListRestart ? RN_M2V_PRIM_RESTART_INDEX_IN_LISTS : RN_M2V_PRIM_RESTART_INDEX;
                        prIdx = dw->primRestartIndex;
                    }
                    if (api->rend_set_primitive_restart && (prMode != lastPrimMode || prIdx != lastPrimIdx)) {
                        if (api->rend_set_primitive_restart(renc, prMode, prIdx, err, sizeof(err)) != 0)
                            rn_log("m2v-rt set_primitive_restart(%u, 0x%x) failed: %s", prMode, prIdx, err);
                        lastPrimMode = prMode; lastPrimIdx = prIdx;
                    }
                }
                if (dw->hasDepthBias) {
                    if (!hasLastDbias || memcmp(dw->depthBias, lastDbias, sizeof(lastDbias)) != 0) {
                        api->rend_set_depth_bias(renc, dw->depthBias[0], dw->depthBias[1], dw->depthBias[2]);
                        hasLastDbias = YES;
                        memcpy(lastDbias, dw->depthBias, sizeof(lastDbias));
                    }
                } else if (hasLastDbias && (lastDbias[0] != 0.0f || lastDbias[1] != 0.0f || lastDbias[2] != 0.0f)) {
                    api->rend_set_depth_bias(renc, 0.0f, 0.0f, 0.0f);
                    lastDbias[0] = lastDbias[1] = lastDbias[2] = 0.0f;
                }
                {
                    const uint32_t dcm = (dw->hasDepthClip && dw->depthClipClamp) ? 1u : 0u;
                    if ((!hasLastDclip && dcm != 0u) || (hasLastDclip && dcm != lastDclip)) {
                        if (api->rend_set_depth_clip_mode(renc, dcm, err, sizeof(err)) != 0)
                            rn_log("m2v-rt set_depth_clip_mode(%u) failed: %s", dcm, err);
                        hasLastDclip = YES; lastDclip = dcm;
                    }
                }
                {
                    const uint32_t fm = dw->hasFillMode ? (uint32_t)dw->fillMode : 0u;
                    if ((!hasLastFill && fm != 0u) || (hasLastFill && fm != lastFill)) {
                        if (api->rend_set_triangle_fill_mode(renc, fm, err, sizeof(err)) != 0)
                            rn_log("m2v-rt set_triangle_fill_mode(%u) failed: %s", fm, err);
                        hasLastFill = YES; lastFill = fm;
                    }
                }
                if (dw->hasProvoking) {
                    const uint32_t pv = dw->provokingLast ? 1u : 0u;
                    if (!hasLastProv || pv != lastProv) {
                        if (api->rend_set_provoking_vertex(renc, pv, err, sizeof(err)) != 0)
                            rn_log("m2v-rt set_provoking_vertex(%u) failed: %s", pv, err);
                        hasLastProv = YES; lastProv = pv;
                    }
                }
                if (dw->hasLineWidth && (!hasLastLw || dw->lineWidth != lastLw)) {
                    api->rend_set_line_width(renc, dw->lineWidth);
                    hasLastLw = YES; lastLw = dw->lineWidth;
                }
                if (dw->vpCount > 1u && api->rend_set_viewports) {
                    if (lastVpCount != dw->vpCount || memcmp(dw->viewports, lastVps, sizeof(lastVps[0]) * dw->vpCount) != 0) {
                        rn_m2v_rt_viewport vps[16];
                        for (uint32_t vi = 0; vi < dw->vpCount && vi < 16u; vi++) {
                            vps[vi].origin_x = dw->viewports[vi][0];
                            vps[vi].origin_y = dw->viewports[vi][1];
                            vps[vi].width    = dw->viewports[vi][2];
                            vps[vi].height   = dw->viewports[vi][3];
                            vps[vi].znear    = useOpenGLMode ? 0.5 * (dw->viewports[vi][4] + dw->viewports[vi][5]) : dw->viewports[vi][4];
                            vps[vi].zfar     = dw->viewports[vi][5];
                        }
                        if (api->rend_set_viewports(renc, vps, dw->vpCount, err, sizeof(err)) != 0)
                            rn_log("m2v-rt set_viewports failed: %s", err);
                        lastVpCount = dw->vpCount;
                        memcpy(lastVps, dw->viewports, sizeof(lastVps[0]) * dw->vpCount);
                        lastHasVp = NO;
                    }
                } else if (dw->hasViewport) {
                    if (!lastHasVp || lastVpCount > 1u || memcmp(dw->viewport, lastVp, sizeof(lastVp)) != 0) {
                        const double vpNear = useOpenGLMode
                            ? 0.5 * (dw->viewport[4] + dw->viewport[5])
                            : dw->viewport[4];
                        if (api->rend_set_viewport(renc, dw->viewport[0], dw->viewport[1], dw->viewport[2],
                                                   dw->viewport[3], vpNear, dw->viewport[5], err, sizeof(err)) != 0)
                            rn_log("m2v-rt set_viewport failed: %s", err);
                        lastHasVp = YES; lastVpCount = 1u;
                        memcpy(lastVp, dw->viewport, sizeof(lastVp));
                    }
                } else if (useOpenGLMode && defScW > 0u && defScH > 0u) {
                    const double defVp[6] = { 0.0, 0.0, (double)defScW, (double)defScH, 0.5, 1.0 };
                    if (!lastHasVp || lastVpCount > 1u || memcmp(defVp, lastVp, sizeof(lastVp)) != 0) {
                        if (api->rend_set_viewport(renc, defVp[0], defVp[1], defVp[2],
                                                   defVp[3], defVp[4], defVp[5], err, sizeof(err)) != 0)
                            rn_log("m2v-rt default GL viewport failed: %s", err);
                        lastHasVp = YES; lastVpCount = 1u;
                        memcpy(lastVp, defVp, sizeof(lastVp));
                    }
                }
                if (dw->scCount > 1u && api->rend_set_scissors) {
                    if (lastScCount != dw->scCount || memcmp(dw->scissors, lastScs, sizeof(lastScs[0]) * dw->scCount) != 0) {
                        rn_m2v_rt_scissor scs[16];
                        for (uint32_t si = 0; si < dw->scCount && si < 16u; si++) {
                            scs[si].x = dw->scissors[si][0]; scs[si].y = dw->scissors[si][1];
                            scs[si].width = dw->scissors[si][2]; scs[si].height = dw->scissors[si][3];
                        }
                        if (api->rend_set_scissors(renc, scs, dw->scCount, err, sizeof(err)) != 0)
                            rn_log("m2v-rt set_scissors failed: %s", err);
                        lastScCount = dw->scCount;
                        memcpy(lastScs, dw->scissors, sizeof(lastScs[0]) * dw->scCount);
                        lastHasSc = NO;
                    }
                } else if (dw->hasScissor) {
                    if (!lastHasSc || lastScCount > 1u || memcmp(dw->scissor, lastSc, sizeof(lastSc)) != 0) {
                        api->rend_set_scissor(renc, dw->scissor[0], dw->scissor[1], dw->scissor[2], dw->scissor[3]);
                        lastHasSc = YES; lastScCount = 1u;
                        memcpy(lastSc, dw->scissor, sizeof(lastSc));
                    }
                } else if (defScW || defScH) {
                    const uint32_t ds[4] = { 0u, 0u, defScW, defScH };
                    if (!lastHasSc || lastScCount > 1u || memcmp(ds, lastSc, sizeof(lastSc)) != 0) {
                        api->rend_set_scissor(renc, ds[0], ds[1], ds[2], ds[3]);
                        lastHasSc = YES; lastScCount = 1u;
                        memcpy(lastSc, ds, sizeof(lastSc));
                    }
                }
                if (dw->hasBlendColor) {
                    if (!lastHasBlend || memcmp(dw->blendColor, lastBlend, sizeof(lastBlend)) != 0) {
                        api->rend_set_blend_color(renc, dw->blendColor[0], dw->blendColor[1], dw->blendColor[2], dw->blendColor[3]);
                        lastHasBlend = YES;
                        memcpy(lastBlend, dw->blendColor, sizeof(lastBlend));
                    }
                }
                if (!hasLastSref || dw->ds.front.ref != lastSref[0] || dw->ds.back.ref != lastSref[1]) {
                    api->rend_set_stencil_ref(renc, dw->ds.front.ref, dw->ds.back.ref);
                    hasLastSref = YES;
                    lastSref[0] = dw->ds.front.ref;
                    lastSref[1] = dw->ds.back.ref;
                }

                for (unsigned st = 0; st < 2; st++) {
                    uint32_t newBuf = 0, newTex = 0, newSamp = 0;
                    uint32_t btodo = dw->bufMask[st] | prevBufMask[st];
                    while (btodo) {
                        const unsigned i = (unsigned)__builtin_ctz(btodo);
                        btodo &= btodo - 1u;
                        const uint32_t bit = 1u << i;
                        const BOOL inBufMask = (dw->bufMask[st] & bit) != 0;
                        if (inBufMask && (dw->bytesMask[st] & bit)) {
                            const void *bp = cb->inlineBuf + dw->bytesOff[st][i];
                            const size_t bl = (size_t)dw->bytesLen[st][i];
                            const BOOL hasStr = (st == 0) && ((dw->vStrideMask & bit) != 0);
                            const uint64_t str = hasStr ? dw->vStrides[i] : 0;
                            const BOOL strChg = (st == 0) && (hasStr != ((lastVStrideMask & bit) != 0) || (hasStr && str != lastVStrides[i]));
                            const BOOL same = ((hasBytes[st] & bit) && bl == lastBytesLen[st][i] &&
                                               (bp == lastBytesPtr[st][i] || (bl <= 256 && memcmp(bp, lastBytesPtr[st][i], bl) == 0)));
                            if (!same || (hasBuf[st] & bit) || strChg) {
                                if (hasStr && api->rend_set_vertex_bytes_stride) {
                                    api->rend_set_vertex_bytes_stride(renc, i, bp, bl, str, err, sizeof(err));
                                    lastVStrideMask |= bit; lastVStrides[i] = str;
                                } else {
                                    api->rend_set_bytes(renc, st, bp, bl, i, err, sizeof(err));
                                    if (st == 0) lastVStrideMask &= ~bit;
                                }
                                lastBytesPtr[st][i] = bp; lastBytesLen[st][i] = bl;
                                hasBytes[st] |= bit; hasBuf[st] &= ~bit;
                            }
                            newBuf |= bit;
                        } else if (inBufMask && dw->bufs[st][i] && dw->bufs[st][i]->rtBuf) {
                            rn_m2v_rt_buffer *bf = dw->bufs[st][i]->rtBuf;
                            const uint64_t off = dw->offs[st][i];
                            const BOOL hasStr = (st == 0) && ((dw->vStrideMask & bit) != 0);
                            const uint64_t str = hasStr ? dw->vStrides[i] : 0;
                            const BOOL strChg = (st == 0) && (hasStr != ((lastVStrideMask & bit) != 0) || (hasStr && str != lastVStrides[i]));
                            if (!(hasBuf[st] & bit) || bf != lastBuf[st][i] || off != lastOff[st][i] || (hasBytes[st] & bit) || strChg) {
                                if (hasStr && api->rend_set_vertex_buffer_stride) {
                                    api->rend_set_vertex_buffer_stride(renc, i, bf, off, str, err, sizeof(err));
                                    lastVStrideMask |= bit; lastVStrides[i] = str;
                                } else {
                                    api->rend_set_buffer(renc, st, bf, off, i, err, sizeof(err));
                                    if (st == 0) lastVStrideMask &= ~bit;
                                }
                                lastBuf[st][i] = bf; lastOff[st][i] = off;
                                hasBuf[st] |= bit; hasBytes[st] &= ~bit;
                            }
                            newBuf |= bit;
                        } else if (inBufMask && dw->bytesAt[st][i]) {
                            const void *bp = dw->bytesAt[st][i].bytes;
                            const size_t bl = dw->bytesAt[st][i].length;
                            const BOOL hasStr = (st == 0) && ((dw->vStrideMask & bit) != 0);
                            const uint64_t str = hasStr ? dw->vStrides[i] : 0;
                            const BOOL strChg = (st == 0) && (hasStr != ((lastVStrideMask & bit) != 0) || (hasStr && str != lastVStrides[i]));
                            const BOOL same = ((hasBytes[st] & bit) && bl == lastBytesLen[st][i] &&
                                               (bp == lastBytesPtr[st][i] || (bl <= 256 && memcmp(bp, lastBytesPtr[st][i], bl) == 0)));
                            if (!same || (hasBuf[st] & bit) || strChg) {
                                if (hasStr && api->rend_set_vertex_bytes_stride) {
                                    api->rend_set_vertex_bytes_stride(renc, i, bp, bl, str, err, sizeof(err));
                                    lastVStrideMask |= bit; lastVStrides[i] = str;
                                } else {
                                    api->rend_set_bytes(renc, st, bp, bl, i, err, sizeof(err));
                                    if (st == 0) lastVStrideMask &= ~bit;
                                }
                                lastBytesPtr[st][i] = bp; lastBytesLen[st][i] = bl;
                                hasBytes[st] |= bit; hasBuf[st] &= ~bit;
                            }
                            newBuf |= bit;
                        } else if (prevBufMask[st] & bit) {
                            api->rend_set_buffer(renc, st, NULL, 0, i, err, sizeof(err));
                            hasBuf[st] &= ~bit; hasBytes[st] &= ~bit;
                        }
                    }
                    uint32_t ttodo = dw->texMask[st] | prevTexMask[st];
                    while (ttodo) {
                        const unsigned i = (unsigned)__builtin_ctz(ttodo);
                        ttodo &= ttodo - 1u;
                        const uint32_t bit = 1u << i;
                        rn_m2v_rt_texture *tx = ((dw->texMask[st] & bit) && dw->texs[st][i] && dw->texs[st][i]->rtTex) ? dw->texs[st][i]->rtTex : NULL;
                        if (tx) newTex |= bit;
                        if (!(hasTex[st] & bit) || tx != lastTex[st][i]) {
                            if (api->rend_set_texture(renc, st, tx, i, err, sizeof(err)) != 0 && tx)
                                rn_log("m2v-rt set_texture(%u,%u) failed: %s", st, i, err);
                            lastTex[st][i] = tx;
                            hasTex[st] |= bit;
                        }
                    }
                    uint32_t stodo = dw->sampMask[st] | prevSampMask[st];
                    while (stodo) {
                        const unsigned i = (unsigned)__builtin_ctz(stodo);
                        stodo &= stodo - 1u;
                        const uint32_t bit = 1u << i;
                        rn_m2v_rt_sampler *sp = (i < 16 && (dw->sampMask[st] & bit) && dw->samps[st][i] && dw->samps[st][i]->rtSamp) ? dw->samps[st][i]->rtSamp : NULL;
                        if (sp) newSamp |= bit;
                        if (i < 16) {
                            const BOOL hasLod = (dw->sampLodMask[st] & bit) != 0;
                            if (hasLod && api->rend_set_sampler_lod) {
                                api->rend_set_sampler_lod(renc, st, i, sp, dw->sampLodMin[st][i], dw->sampLodMax[st][i], err, sizeof(err));
                                lastSamp[st][i] = sp;
                                hasSamp[st] |= bit;
                                lastSampLodMask[st] |= bit;
                            } else if (!(hasSamp[st] & bit) || sp != lastSamp[st][i] || (lastSampLodMask[st] & bit)) {
                                api->rend_set_sampler(renc, st, sp, i, err, sizeof(err));
                                lastSamp[st][i] = sp;
                                hasSamp[st] |= bit;
                                lastSampLodMask[st] &= ~bit;
                            }
                        }
                    }
                    prevBufMask[st] = newBuf;
                    prevTexMask[st] = newTex;
                    prevSampMask[st] = newSamp;
                }

                const unsigned curDrawIdx = rpDrawIdx++;
                int rc = 0;
                if (dw->indirectBuf && dw->indirectBuf->rtBuf) {
                    uint32_t tmpArgs[5] = {0};
                    const uint32_t *ia = NULL;
                    if (curDrawIdx < 32u && indArgsValid[curDrawIdx]) {
                        ia = indArgsBuf[curDrawIdx];
                    } else if (rn_rt_read_indirect_args(api, rtdev, dw->indirectBuf->rtBuf, dw->indirectOffset, dw->indexBuf ? 20u : 16u, tmpArgs, &drainedAsync)) {
                        ia = tmpArgs;
                    }
                    if (ia && ia[0] > 0u && ia[1] > 0u) {
                        if (dw->indexBuf && dw->indexBuf->rtBuf) {
                            const uint64_t idxOff = dw->indexOffset + (uint64_t)ia[2] * (dw->index32 ? 4u : 2u);
                            rc = api->rend_draw_indexed(renc, dw->prim, ia[0], dw->index32 ? 1u : 0u,
                                                        dw->indexBuf->rtBuf, idxOff,
                                                        ia[1], (int32_t)ia[3], ia[4], err, sizeof(err));
                        } else {
                            rc = api->rend_draw(renc, dw->prim, ia[2], ia[0], ia[1], ia[3], err, sizeof(err));
                        }
                    }
                } else if (dw->indexBuf && dw->indexBuf->rtBuf) {
                    rc = api->rend_draw_indexed(renc, dw->prim, dw->vertexCount, dw->index32 ? 1u : 0u,
                                                dw->indexBuf->rtBuf, dw->indexOffset,
                                                dw->instanceCount ? dw->instanceCount : 1u,
                                                dw->baseVertex, dw->baseInstance, err, sizeof(err));
                } else {
                    rc = api->rend_draw(renc, dw->prim, dw->vertexStart, dw->vertexCount,
                                        dw->instanceCount ? dw->instanceCount : 1u,
                                        dw->baseInstance, err, sizeof(err));
                }
                if (rc != 0) { [cb fail:[NSString stringWithFormat:@"m2v-rt draw: %s", err]]; break; }
            }
            if (rp->nt > 0 && rp->tex[0]) {
                RedNaviMTLTexture *r0 = rp->tex[0]->parent ? rp->tex[0]->parent : rp->tex[0];
                if (r0->displayScan && r0->rtScanRoot) {
                    // Match legacy compute.m: a 0-draw Clear pass or a pass containing only ColorFill draws
                    // is CoreDisplay clearing a surface before drawing into it, NOT a finished frame to flip.
                    BOOL onlyFills = (rp->draws.count > 0 ? YES : (rp->rtLoad[0] == 2u));
                    for (RNDraw *dk in rp->draws) {
                        if (!dk->pso || !dk->pso->names[1] || ![dk->pso->names[1] hasPrefix:@"ColorFill"]) {
                            onlyFills = NO;
                            break;
                        }
                    }
                    if (!onlyFills) {
                        scanSrc = r0->rtScanRoot;
                        scanOwner = (RNRTTexBox *)r0->rtScanRootOwner;
                        scanSrcPf = (r0->pf == MTLPixelFormatBGRA8Unorm_sRGB) ? MTLPixelFormatBGRA8Unorm : r0->pf;
                        scanW = r0->w;
                        scanH = r0->h;
                        scanId = r0->surf ? (uint32_t)IOSurfaceGetID(r0->surf) : 0u;
                    }
                    static atomic_int scanTrace;
                    if (rn_is_ws() && atomic_fetch_add(&scanTrace, 1) < 25) {
                        RNDraw *d0 = rp->draws.count ? rp->draws[0] : nil;
                        rn_log("m2v-rt scanpass: sid=%u %lux%lu pf=%lu load=%u area=%ux%u draws=%lu first=%s onlyFills=%d",
                               r0->surf ? (unsigned)IOSurfaceGetID(r0->surf) : 0u, (unsigned long)r0->w, (unsigned long)r0->h,
                               (unsigned long)r0->pf, rp->rtLoad[0], rp->areaW, rp->areaH, (unsigned long)rp->draws.count,
                               (d0 && d0->pso && d0->pso->names[1]) ? d0->pso->names[1].UTF8String : "-", (int)onlyFills);
                    }
                }
            }
            for (RNFenceOp *fo in rp->postFences) {
                if (!fo->fence || !fo->fence->rtFence) continue;
                int frc = fo->isWait
                    ? api->rend_wait_fence(renc, fo->fence->rtFence, fo->stages, err, sizeof(err))
                    : api->rend_update_fence(renc, fo->fence->rtFence, fo->stages, err, sizeof(err));
                if (frc != 0) rn_log("m2v-rt rend post-fence(%d) failed: %s", (int)fo->isWait, err);
            }
            api->rend_end(renc);

        } else if (ecls == s_clsBlit) {
            if (cenc) { api->comp_end(cenc); cenc = NULL; }
            RNBlit *b = rec;
            if (!benc) {
                benc = api->blit_begin(rcb, err, sizeof(err));
                if (!benc) { [cb fail:[NSString stringWithFormat:@"m2v-rt blit_begin: %s", err]]; break; }
            }
            int rc = 0;
            switch (b->kind) {
            case 0: // buffer to texture
                if (b->sb && b->sb->rtBuf && b->dt && b->dt->rtTex) {
                    if (b->blitOpt && api->blit_copy_buf_to_tex_opt) {
                        rc = api->blit_copy_buf_to_tex_opt(benc, b->sb->rtBuf, b->soff, b->sbpr, b->sbpi,
                            (uint32_t)b->sz.width, (uint32_t)b->sz.height, (uint32_t)MAX((NSUInteger)1, b->sz.depth),
                            b->dt->rtTex, (uint32_t)b->dslice, (uint32_t)b->dlevel,
                            (uint32_t)b->dorg.x, (uint32_t)b->dorg.y, (uint32_t)b->dorg.z,
                            b->blitOpt, err, sizeof(err));
                    } else {
                        rc = api->blit_copy_buf_to_tex(benc, b->sb->rtBuf, b->soff, b->sbpr, b->sbpi,
                            (uint32_t)b->sz.width, (uint32_t)b->sz.height, (uint32_t)MAX((NSUInteger)1, b->sz.depth),
                            b->dt->rtTex, (uint32_t)b->dslice, (uint32_t)b->dlevel,
                            (uint32_t)b->dorg.x, (uint32_t)b->dorg.y, (uint32_t)b->dorg.z, err, sizeof(err));
                    }
                }
                break;
            case 1: // texture to buffer
                if (b->st && b->st->rtTex && b->db && b->db->rtBuf) {
                    if (b->blitOpt && api->blit_copy_tex_to_buf_opt) {
                        rc = api->blit_copy_tex_to_buf_opt(benc, b->st->rtTex, (uint32_t)b->sslice, (uint32_t)b->slevel,
                            (uint32_t)b->so.x, (uint32_t)b->so.y, (uint32_t)b->so.z,
                            (uint32_t)b->sz.width, (uint32_t)b->sz.height, (uint32_t)MAX((NSUInteger)1, b->sz.depth),
                            b->db->rtBuf, b->doff, b->dbpr, b->dbpi,
                            b->blitOpt, err, sizeof(err));
                    } else {
                        rc = api->blit_copy_tex_to_buf(benc, b->st->rtTex, (uint32_t)b->sslice, (uint32_t)b->slevel,
                            (uint32_t)b->so.x, (uint32_t)b->so.y, (uint32_t)b->so.z,
                            (uint32_t)b->sz.width, (uint32_t)b->sz.height, (uint32_t)MAX((NSUInteger)1, b->sz.depth),
                            b->db->rtBuf, b->doff, b->dbpr, b->dbpi, err, sizeof(err));
                    }
                }
                break;
            case 2: // texture to texture
                if (b->st && b->st->rtTex && b->dt && b->dt->rtTex) {
                    rc = api->blit_copy_tex(benc, b->st->rtTex, (uint32_t)b->sslice, (uint32_t)b->slevel,
                        (uint32_t)b->so.x, (uint32_t)b->so.y, (uint32_t)b->so.z,
                        (uint32_t)b->sz.width, (uint32_t)b->sz.height, (uint32_t)MAX((NSUInteger)1, b->sz.depth),
                        b->dt->rtTex, (uint32_t)b->dslice, (uint32_t)b->dlevel,
                        (uint32_t)b->dorg.x, (uint32_t)b->dorg.y, (uint32_t)b->dorg.z, err, sizeof(err));
                }
                break;
            case 3: // buffer to buffer
                if (b->sb && b->sb->rtBuf && b->db && b->db->rtBuf) {
                    rc = api->blit_copy_buf(benc, b->sb->rtBuf, b->soff, b->db->rtBuf, b->doff, b->size, err, sizeof(err));
                }
                break;
            case 4: // fill buffer
                if (b->db && b->db->rtBuf) {
                    rc = api->blit_fill_buf(benc, b->db->rtBuf, b->doff, b->size, b->value, err, sizeof(err));
                }
                break;
            case 5: // generate mipmaps
                if (b->dt && b->dt->rtTex) {
                    rc = api->blit_gen_mips(benc, b->dt->rtTex, err, sizeof(err));
                }
                break;
            case 6: // synchronizeResource
                if (b->db && b->db->rtBuf) {
                    rc = api->blit_sync_buf(benc, b->db->rtBuf, err, sizeof(err));
                } else if (b->dt && b->dt->rtTex) {
                    rc = api->blit_sync_tex(benc, b->dt->rtTex, err, sizeof(err));
                }
                break;
            default: break;
            }
            if (rc != 0) { [cb fail:[NSString stringWithFormat:@"m2v-rt blit(%d): %s", b->kind, err]]; break; }

        } else if (ecls == s_clsBar) {
            RNBarrierOp *bo = rec;
            if (benc) { api->blit_end(benc); benc = NULL; }
            if (cenc && (bo->encId != cCurEncId || bo->concurrent != cCurConc)) {
                api->comp_end(cenc); cenc = NULL;
            }
            if (cenc && api->comp_memory_barrier) api->comp_memory_barrier(cenc);
        } else if (ecls == s_clsFence) {
            RNFenceOp *fo = rec;
            if (fo->fence && fo->fence->rtFence) {
                int frc = 0;
                if (fo->encKind == 1) {
                    if (cenc) { api->comp_end(cenc); cenc = NULL; }
                    if (!benc) benc = api->blit_begin(rcb, err, sizeof(err));
                    if (benc) frc = fo->isWait
                        ? api->blit_wait_fence(benc, fo->fence->rtFence, err, sizeof(err))
                        : api->blit_update_fence(benc, fo->fence->rtFence, err, sizeof(err));
                } else {
                    if (benc) { api->blit_end(benc); benc = NULL; }
                    if (cenc && (fo->encId != cCurEncId || fo->concurrent != cCurConc)) {
                        api->comp_end(cenc); cenc = NULL;
                    }
                    if (!cenc) {
                        cenc = api->comp_begin_type
                            ? api->comp_begin_type(rcb, fo->concurrent ? 1u : 0u, err, sizeof(err))
                            : api->comp_begin(rcb, err, sizeof(err));
                        if (cenc) { cCurEncId = fo->encId; cCurConc = fo->concurrent; cLastPso = NULL; }
                    }
                    if (cenc) frc = fo->isWait
                        ? api->comp_wait_fence(cenc, fo->fence->rtFence, err, sizeof(err))
                        : api->comp_update_fence(cenc, fo->fence->rtFence, err, sizeof(err));
                }
                if (frc != 0) rn_log("m2v-rt fence(%d,%d) failed: %s", fo->encKind, (int)fo->isWait, err);
            }
        } else if (ecls == s_clsEv) {
            RNEventOp *ev = rec;
            if (ev->wait) {
                BOOL sameCbSatisfied = NO;
                if (ev->event && postSignals) {
                    for (RNEventOp *ps in postSignals) {
                        if (ps->event == ev->event && ps->value >= ev->value) { sameCbSatisfied = YES; break; }
                    }
                }
                if (ev->event && !sameCbSatisfied) {
                    const uint64_t t0 = mach_absolute_time();
                    while (ev->event.signaledValue < ev->value && mach_absolute_time() - t0 < 5000000000ull) usleep(100);
                }
            } else {
                if (!postSignals) postSignals = [NSMutableArray array];
                [postSignals addObject:ev];
            }
        }
    }

    if (cenc) { api->comp_end(cenc); cenc = NULL; }
    if (passCount) atomic_fetch_add(&g_passes, passCount);

    // Zero-latency split-frame scanout coalescing: if a newer scanout CB for the EXACT same
    // IOSurfaceID is already queued right behind this CB on rn_commit_queue(), skip this
    // half-frame scanout convert/flip (the final CB renders on top with Load and flips once).
    if (scanSrc && cb->st != MTLCommandBufferStatusError && scanId &&
        cb->rtScanGen && cb->rtScanGenId == scanId &&
        cb->rtScanGen != rn_rt_scan_gen_cur(cb->rtScanGenHead, scanId)) {
        scanSrc = NULL;
    }

    // Direct scanout: copy rendered VRAM frame into the leased RedNaviAccel2 display slot
    // inside the same command buffer submission (zero extra submit / fence).
    // Match legacy compute.m: skip scanout lease/copy for compositor intermediate surfaces
    // never presented by RedNaviAccel2::performTransaction, and NEVER overwrite slot 0 on
    // multi-buffered staged heads when a lease is unavailable.
    if (scanSrc && cb->st != MTLCommandBufferStatusError && scanId) {
        RNRTScanSet *preSet = rn_rt_scan_set(scanId, scanW, scanH);
        if (!preSet || !rn_rt_surf_should_present(scanId, preSet->head)) scanSrc = NULL;
    }
    BOOL forceSyncScan = NO;
    if (scanSrc && cb->st != MTLCommandBufferStatusError && !rn_rt_scanout_dryrun() && scanId) {
        unsigned gateHead = rn_rt_scan_head_for(scanId, scanW, scanH, NULL);
        if (gateHead < 2u && atomic_load(&g_rt_scan_inflight[gateHead]) > 0) {
            const uint64_t tGate0 = mach_absolute_time();
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 100000000L; // 100 ms cap against lost device hang
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec += 1; ts.tv_nsec -= 1000000000L; }
            pthread_mutex_lock(&g_rt_async_mu);
            while (atomic_load(&g_rt_scan_inflight[gateHead]) > 0) {
                if (pthread_cond_timedwait(&g_rt_async_cv, &g_rt_async_mu, &ts) != 0) {
                    forceSyncScan = YES;
                    break;
                }
            }
            pthread_mutex_unlock(&g_rt_async_mu);
            const uint64_t gWait = mach_absolute_time() - tGate0;
            atomic_fetch_add(&g_rt_gate_wait_ticks, gWait);
            __atomic_fetch_add(&rn_vk_fence_ticks, gWait, __ATOMIC_RELAXED);
        }
        RNRTScanSet *leased = rn_rt_stage_lease(scanId, scanW, scanH, &scanSlot, &scanHead);
        rn_m2v_rt_buffer *dstBuf = NULL;
        uint64_t dstBpr = 0;
        if (leased && scanSlot < leased->n && leased->buf[scanSlot]) {
            scanSetRef = leased;
            dstBuf = leased->buf[scanSlot];
            dstBpr = (uint64_t)leased->pitch[scanSlot];
            scanStaged = YES;
        } else {
            RNRTScanSet *ss = rn_rt_scan_set(scanId, scanW, scanH);
            const BOOL nostage = rn_rt_nostage();
            if (ss && ss->n && ss->buf[0] && (ss->n < 2 || nostage)) {
                scanSetRef = ss;
                dstBuf = ss->buf[0];
                dstBpr = (uint64_t)ss->pitch[0];
                scanSlot = 0;
                scanHead = ss->head < 2u ? ss->head : 0u;
                scanDirectCopy = YES;
            }
        }
        if (dstBuf && dstBpr) {
            rn_m2v_rt_texture *srcForBuf = scanSrc;
            BOOL okCvt = YES;
            if (scanSrcPf != MTLPixelFormatBGRA8Unorm) {
                if (benc) { api->blit_end(benc); benc = NULL; }
                rn_m2v_rt_texture *cvt = rn_rt_scan_cvt(api, rtdev, scanSetRef);
                if (!cvt || rn_rt_encode_scanout_convert(api, cb->dev, rcb, scanSrc, cvt, MTLPixelFormatBGRA8Unorm, (uint32_t)scanW, (uint32_t)scanH, err, sizeof(err)) != 0) {
                    rn_log("m2v-rt direct scanout: format convert (%lu -> BGRA8, %zux%zu) failed: %s", (unsigned long)scanSrcPf, scanW, scanH, err);
                    okCvt = NO;
                    scanStaged = NO;
                    scanDirectCopy = NO;
                } else {
                    srcForBuf = cvt;
                }
            }
            if (okCvt) {
                if (!benc) benc = api->blit_begin(rcb, err, sizeof(err));
                if (benc) {
                    if (api->blit_copy_tex_to_buf(benc, srcForBuf, 0, 0, 0, 0, 0,
                                                  (uint32_t)scanW, (uint32_t)scanH, 1,
                                                  dstBuf, 0, dstBpr, dstBpr * (uint64_t)scanH,
                                                  err, sizeof(err)) != 0) {
                        rn_log("m2v-rt direct scanout: blit_copy_tex_to_buf(%zux%zu) failed: %s", scanW, scanH, err);
                        scanStaged = NO;
                        scanDirectCopy = NO;
                    }
                }
            }
        }
    }

    if (benc) { api->blit_end(benc); benc = NULL; }
    rn_ph(0, tEnc0);

    // Async pipelining for GPU-only intermediate CBs via ABI v7 cb_commit_async (completion
    // handler hops onto rednavi.rt.tail with no ObjC locks on the runtime thread).
    static int noAsyncRt = -1;
    static unsigned asyncChkN;
    if (noAsyncRt < 0 || (asyncChkN++ & 63u) == 0) {
        noAsyncRt = (access("/Users/Shared/rednavi-noasyncrt", F_OK) == 0 || getenv("RN_M2V_SYNC_CB") != NULL) ? 1 : 0;
    }
    const BOOL zeroOk = (nSurfZeroWritten <= 16u);
    const BOOL waitedNoInflight = (atomic_load_explicit(&cb->waiterWaiting, memory_order_acquire) != 0 &&
                                   atomic_load(&g_rt_async_out) == 0);
    const BOOL canAsyncPipe = (!waitedNoInflight &&
                               cb->st != MTLCommandBufferStatusError &&
                               (cb->asyncIntermediate_ || cb->rtAsyncPipeOnly) &&
                               api->cb_commit_async != NULL &&
                               !noAsyncRt &&
                               !nNoCopy && !nSurfWritten &&
                               zeroOk && !scanSrc &&
                               !cb->presents.count);
    const BOOL canAsyncScan = (!forceSyncScan && !noAsyncRt && !rn_rt_no_async_scan() &&
                               scanSrc && scanStaged && !scanDirectCopy && scanHead < 2u &&
                               cb->st != MTLCommandBufferStatusError &&
                               api->cb_commit_async != NULL &&
                               !nNoCopy && !nSurfWritten && zeroOk &&
                               !cb->presents.count);
    if (canAsyncPipe) {
        if (atomic_load(&g_rt_async_out) >= 16) {
            const uint64_t tBp0 = mach_absolute_time();
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 100000000L; // 100 ms cap
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec += 1; ts.tv_nsec -= 1000000000L; }
            pthread_mutex_lock(&g_rt_async_mu);
            while (atomic_load(&g_rt_async_out) >= 16) {
                if (pthread_cond_timedwait(&g_rt_async_cv, &g_rt_async_mu, &ts) != 0) break;
            }
            pthread_mutex_unlock(&g_rt_async_mu);
            const uint64_t bpW = mach_absolute_time() - tBp0;
            atomic_fetch_add(&g_rt_gate_wait_ticks, bpW);
            __atomic_fetch_add(&rn_vk_fence_ticks, bpW, __ATOMIC_RELAXED);
        }
        RNRTAsyncDone *doneCtx = (RNRTAsyncDone *)calloc(1, sizeof(*doneCtx));
        if (doneCtx) {
            doneCtx->cbRef = (__bridge_retained void *)cb;
            doneCtx->rcb = rcb;
            if (postSignals.count) doneCtx->postSignalsRef = CFBridgingRetain(postSignals);
            for (unsigned zi = 0; zi < nSurfZeroWritten; zi++) {
                RedNaviMTLTexture *zt = s_surfZeroWritten[zi];
                if (zt->zeroCopy && zt->surf) doneCtx->zeroSurfs[doneCtx->nZeroSurfs++] = (IOSurfaceRef)CFRetain(zt->surf);
            }
            BOOL hasCh = NO;
            @synchronized (cb->completed) { hasCh = (cb->completed.count > 0); }
            doneCtx->fastSignal = (!hasCh && !postSignals.count && doneCtx->nZeroSurfs == 0);
            os_unfair_lock_lock(&g_rt_send_mu);
            cb->rtCbForSend = rcb;
            os_unfair_lock_unlock(&g_rt_send_mu);
            cb->rtAsync = YES;
            atomic_fetch_add(&g_rt_async_out, 1);
            if (api->cb_commit_async(rcb, rn_rt_async_done, doneCtx, err, sizeof(err)) == 0) {
                atomic_fetch_add(&g_rt_path_pipe, 1);
                if (doneCtx->nZeroSurfs == 0) rn_rt_publish_scheduled(cb);
                if (atomic_load_explicit(&cb->waiterWaiting, memory_order_acquire) != 0) {
                    rn_rt_cb_send_now_safe(cb);
                }
                return;
            }
            os_unfair_lock_lock(&g_rt_send_mu);
            cb->rtCbForSend = NULL;
            os_unfair_lock_unlock(&g_rt_send_mu);
            cb->rtAsync = NO;
            pthread_mutex_lock(&g_rt_async_mu);
            atomic_fetch_sub(&g_rt_async_out, 1);
            pthread_cond_broadcast(&g_rt_async_cv);
            pthread_mutex_unlock(&g_rt_async_mu);
            for (unsigned zi = 0; zi < doneCtx->nZeroSurfs; zi++) if (doneCtx->zeroSurfs[zi]) CFRelease(doneCtx->zeroSurfs[zi]);
            if (doneCtx->postSignalsRef) CFRelease(doneCtx->postSignalsRef);
            CFRelease(doneCtx->cbRef);
            free(doneCtx);
            [cb fail:[NSString stringWithFormat:@"m2v-rt cb_commit_async: %s", err]];
        }
    } else if (canAsyncScan) {
        RNRTAsyncDone *doneCtx = (RNRTAsyncDone *)calloc(1, sizeof(*doneCtx));
        if (doneCtx) {
            doneCtx->cbRef = (__bridge_retained void *)cb;
            doneCtx->rcb = rcb;
            doneCtx->isScanout = YES;
            doneCtx->scanHead = scanHead;
            doneCtx->scanId = scanId;
            doneCtx->scanSlot = scanSlot;
            doneCtx->scanSetRef = scanSetRef;
            doneCtx->scanOwnerRef = scanOwner ? CFBridgingRetain(scanOwner) : NULL;
            doneCtx->scanW = scanW;
            doneCtx->scanH = scanH;
            doneCtx->scanSrcPf = scanSrcPf;
            if (postSignals.count) doneCtx->postSignalsRef = CFBridgingRetain(postSignals);
            for (unsigned zi = 0; zi < nSurfZeroWritten; zi++) {
                RedNaviMTLTexture *zt = s_surfZeroWritten[zi];
                if (zt->zeroCopy && zt->surf) doneCtx->zeroSurfs[doneCtx->nZeroSurfs++] = (IOSurfaceRef)CFRetain(zt->surf);
            }
            cb->rtAsync = YES;
            atomic_fetch_add(&g_rt_scan_inflight[scanHead], 1);
            if (api->cb_commit_async(rcb, rn_rt_async_done, doneCtx, err, sizeof(err)) == 0) {
                atomic_fetch_add(&g_rt_path_scan, 1);
                rn_rt_publish_scheduled(cb);
                return;
            }
            cb->rtAsync = NO;
            pthread_mutex_lock(&g_rt_async_mu);
            atomic_fetch_sub(&g_rt_scan_inflight[scanHead], 1);
            pthread_cond_broadcast(&g_rt_async_cv);
            pthread_mutex_unlock(&g_rt_async_mu);
            for (unsigned zi = 0; zi < doneCtx->nZeroSurfs; zi++) if (doneCtx->zeroSurfs[zi]) CFRelease(doneCtx->zeroSurfs[zi]);
            if (doneCtx->postSignalsRef) CFRelease(doneCtx->postSignalsRef);
            if (doneCtx->scanOwnerRef) CFRelease(doneCtx->scanOwnerRef);
            CFRelease(doneCtx->cbRef);
            free(doneCtx);
            [cb fail:[NSString stringWithFormat:@"m2v-rt cb_commit_async(scan): %s", err]];
        }
    }

    atomic_fetch_add(&g_rt_path_sync, 1);
    if (nNoCopy) atomic_fetch_add(&g_rt_sync_nc, 1);
    else if (nSurfWritten) atomic_fetch_add(&g_rt_sync_sw, 1);
    else if (nSurfZeroWritten > 16u) atomic_fetch_add(&g_rt_sync_szw, 1);
    else if (cb->presents.count) atomic_fetch_add(&g_rt_sync_pres, 1);
    else if (cb->st == MTLCommandBufferStatusError) atomic_fetch_add(&g_rt_sync_err, 1);
    else if (scanSrc && (!scanStaged || scanDirectCopy || forceSyncScan || rn_rt_no_async_scan())) atomic_fetch_add(&g_rt_sync_noscan, 1);
    else {
        const uint64_t soN = atomic_fetch_add(&g_rt_sync_other, 1);
        if (soN < 5) {
            unsigned evW = 0, bKinds = 0, nRP = 0, nDP = 0;
            char dname[64] = "-";
            for (id rec in cb->records) {
                if ([rec isKindOfClass:[RNRenderPass class]]) nRP++;
                else if ([rec isKindOfClass:[RNEventOp class]]) { if (((RNEventOp *)rec)->wait) evW++; }
                else if ([rec isKindOfClass:[RNBlit class]]) { const int bk = ((RNBlit *)rec)->kind; if (bk >= 0 && bk < 31) bKinds |= (1u << bk); }
                else if ([rec isKindOfClass:[RNDispatch class]]) {
                    nDP++;
                    RNDispatch *dp = (RNDispatch *)rec;
                    if (dname[0] == '-' && dp->pso && dp->pso->fname) snprintf(dname, sizeof(dname), "%s", dp->pso->fname.UTF8String);
                }
            }
            rn_log("m2v-rt sync_other #%llu: recs=%lu rp=%u dp=%u(%s) evWait=%u bKinds=0x%x ai=%d po=%d noA=%d scan=%d nc=%u sw=%u szw=%u",
                   (unsigned long long)soN, (unsigned long)cb->records.count, nRP, nDP, dname, evW, bKinds,
                   (int)cb->asyncIntermediate_, (int)cb->rtAsyncPipeOnly, noAsyncRt, (int)(scanSrc != NULL),
                   nNoCopy, nSurfWritten, nSurfZeroWritten);
        }
    }

    if (cb->st != MTLCommandBufferStatusError) {
        const uint64_t tWait0 = mach_absolute_time();
        if (api->cb_commit_and_wait(rcb, err, sizeof(err)) != 0) {
            [cb fail:[NSString stringWithFormat:@"m2v-rt cb_commit_and_wait: %s", err]];
        }
        __atomic_fetch_add(&rn_vk_fence_ticks, mach_absolute_time() - tWait0, __ATOMIC_RELAXED);
    }
    api->cb_destroy(rcb);
    cb->gpuEnd = rn_media_time();
    cb->bodyEndT = cb->gpuEnd;

    if (cb->st != MTLCommandBufferStatusError) {
        if (nNoCopy) {
            const uint64_t tNcOut = mach_absolute_time();
            for (unsigned i = 0; i < nNoCopy; i++) {
                RedNaviMTLBuffer *bf = s_noCopy[i];
                const void *src = api->buffer_contents(bf->rtBuf);
                if (src && bf->userPtr && bf->len) (void)rn_copy_to_caller(bf->userPtr, src, bf->len);
            }
            rn_ph(4, tNcOut);
        }
        for (unsigned i = 0; i < nSurfWritten; i++) {
            rn_rt_sync_iosurface_out(s_surfWritten[i]);
        }
        for (unsigned i = 0; i < nSurfZeroWritten; i++) {
            RedNaviMTLTexture *t = s_surfZeroWritten[i];
            if (t->zeroCopy && t->surf && IOSurfaceLock(t->surf, 0, NULL) == kIOReturnSuccess) IOSurfaceUnlock(t->surf, 0, NULL);
        }
        if (scanSrc && (scanStaged || scanDirectCopy)) {
            BOOL presented = YES;
            if (scanStaged) presented = (rn_rt_stage_commit(scanHead, scanId, scanSlot) == 0);
            if (presented) {
                if (scanSetRef) {
                    pthread_mutex_lock(&g_rt_stage_mu);
                    scanSetRef->front = (int)scanSlot;
                    pthread_mutex_unlock(&g_rt_stage_mu);
                }
                rn_rt_frame_done();
                rn_frame_note(scanSrc);
                @synchronized ([RedNaviMTLTexture class]) {
                    if (scanHead < 2u) {
                        g_rt_last_shown[scanHead] = scanOwner;
                        g_rt_last_shown_w[scanHead] = scanW;
                        g_rt_last_shown_h[scanHead] = scanH;
                        g_rt_last_shown_pf[scanHead] = scanSrcPf;
                    }
                }
            }
        }
        for (RNEventOp *ev in postSignals) {
            if (ev->event) ev->event.signaledValue = ev->value;
        }
    }

    rn_rt_async_drain(50);
    const uint64_t tHand0 = mach_absolute_time();
    rn_rt_finish_cb(cb);
    rn_ph(6, tHand0);
}
