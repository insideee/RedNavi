// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// In-process metal2vulkan-runtime backend bridge (opt-in via RN_M2V_RT=1).
// Included by RedNaviMTL/compute.m; keeps the default legacy path untouched.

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

static uint64_t rn_rt_region_byte_span(MTLRegion r, NSUInteger bpr, NSUInteger bpi, unsigned texel) {
    const uint64_t t = texel ? (uint64_t)texel : 4ull;
    const uint64_t row_bytes = r.size.width * t;
    const uint64_t eff_bpr = bpr ? (uint64_t)bpr : row_bytes;
    const uint64_t h = MAX((uint64_t)1, (uint64_t)r.size.height);
    const uint64_t d = MAX((uint64_t)1, (uint64_t)r.size.depth);
    const uint64_t slice_span = (h > 1) ? ((h - 1) * eff_bpr + row_bytes) : row_bytes;
    if (d <= 1) return slice_span;
    const uint64_t eff_bpi = bpi ? (uint64_t)bpi : (eff_bpr * h);
    return (d - 1) * eff_bpi + slice_span;
}

static void rn_rt_sync_iosurface_in(RedNaviMTLTexture *t) {
    if (!t || !t->surf || !t->rtTex || t->zeroCopy) return;
    const uint32_t seed = IOSurfaceGetSeed(t->surf);
    if (t->cardValid && t->surfSeed == seed) return;
    const rn_m2v_rt_api *api = rn_m2v_rt_get_api();
    if (!api) return;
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

static void rn_rt_sync_srcraw_in(RedNaviMTLTexture *t) {
    if (!t || !t->rtTex || t->zeroCopy) return;
    const rn_m2v_rt_api *api = rn_m2v_rt_get_api();
    if (!api) return;
    const uint64_t row = (uint64_t)t->w * (t->texel ? (uint64_t)t->texel : 4ull);
    const uint64_t total = (t->h > 1 ? (uint64_t)(t->h - 1) * (uint64_t)t->srcBpr : 0ull) + row;
    if (!row || !total) return;

    const void *uploadPtr = NULL;
    static pthread_mutex_t scratchMu = PTHREAD_MUTEX_INITIALIZER;
    static uint8_t *scratchBuf = NULL;
    static size_t scratchCap = 0;
    BOOL lockedScratch = NO;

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
        uploadPtr = scratchBuf;
    } else if (t->srcBuf && t->srcBuf->rtBuf) {
        const uint8_t *bp = (const uint8_t *)api->buffer_contents(t->srcBuf->rtBuf);
        if (bp) uploadPtr = bp + t->srcOff;
    }
    if (!uploadPtr) {
        if (lockedScratch) pthread_mutex_unlock(&scratchMu);
        return;
    }

    char err[256] = "";
    const int rc = api->texture_replace_region(t->rtTex, 0, 0, 0, (uint32_t)t->w, (uint32_t)t->h, 1,
                                               0, 0, uploadPtr, total, (uint64_t)t->srcBpr, 0, err, sizeof(err));
    if (lockedScratch) pthread_mutex_unlock(&scratchMu);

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
            if ((now - cache[i].ts) * tb.numer / tb.denom < 4000000ull) {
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
        if (found >= 0) cache[found].id = 0;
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
    rn_m2v_rt_texture *tex[3];
} RNRTScanSet;

static rn_m2v_rt_texture *rn_rt_import_scanout_slot(const rn_m2v_rt_api *api, rn_m2v_rt_device *rtdev,
                                                    uint32_t sw, uint32_t sh, uint32_t sp, void *cpu, size_t len) {
    rn_m2v_rt_tex_desc td;
    memset(&td, 0, sizeof(td));
    td.texture_type = MTLTextureType2D;
    td.pixel_format = MTLPixelFormatBGRA8Unorm;
    td.width = sw;
    td.height = sh;
    td.depth = 1;
    td.mipmap_levels = 1;
    td.sample_count = 1;
    td.array_length = 1;
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
    td.storage_mode = 0;
    char err[256] = "";
    rn_m2v_rt_texture *t = api->texture_import_host(rtdev, cpu, (uint64_t)len, 0, (uint64_t)sp, &td, err, sizeof(err));
    if (!t) rn_log("m2v-rt direct scanout: texture_import_host(%ux%u pitch=%u) failed: %s", sw, sh, sp, err);
    return t;
}

static RNRTScanSet *rn_rt_scan_set(uint32_t surfId, size_t w, size_t h) {
    static RNRTScanSet sets[32];
    static unsigned count;
    static RNRTScanSet *cur0, *cur1;
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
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
    pthread_mutex_lock(&mu);
    RNRTScanSet *r = NULL;
    uint32_t bw0 = 0, bh0 = 0, bp0 = 0, n0 = 0;
    const bool have0 = (info(&bw0, &bh0, &bp0, &n0) == 0 && bp0 >= bw0 * 4 && bw0 && bh0);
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
        pthread_mutex_unlock(&mu);
        const int knownHead = surfId ? rn_rt_query_surf_head(surfId) : -1;
        pthread_mutex_lock(&mu);
        targetHead = (knownHead == 0 || knownHead == 1) ? knownHead : -1;
    }

    if (targetHead == 0) {
        const unsigned wantN = n0 > 3 ? 3 : n0;
        if (cur0 && cur0->w == w && cur0->h == h && cur0->n == wantN) r = cur0;
        for (unsigned i = 0; i < count && !r; i++)
            if (sets[i].head == 0 && sets[i].w == w && sets[i].h == h && sets[i].n == wantN) r = &sets[i];
        if (!r && count < 32) {
            r = &sets[count++];
            r->w = w; r->h = h; r->head = 0; r->n = 0;
            for (unsigned i = 0; i < wantN; i++) {
                uint32_t sw = 0, sh = 0, sp = 0; void *cpu = NULL; size_t len = 0;
                if (scan(i, &sw, &sh, &sp, &cpu, &len) || !cpu || sw != w || sh != h) break;
                rn_m2v_rt_texture *st = rn_rt_import_scanout_slot(api, rtdev, sw, sh, sp, cpu, len);
                if (!st) break;
                r->tex[r->n++] = st;
            }
            if (r->n) rn_log("m2v-rt direct scanout: imported %u display surfaces of %zux%zu (pipe 0)", r->n, w, h);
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
                r->w = w; r->h = h; r->head = 1; r->n = 0;
                rn_m2v_rt_texture *st0 = rn_rt_import_scanout_slot(api, rtdev, bw1, bh1, bp1, cpu1, len1);
                if (st0) {
                    r->tex[r->n++] = st0;
                    for (unsigned i = 1; i < 3; i++) {
                        uint32_t sw = 0, sh = 0, sp = 0; void *cpu = NULL; size_t len = 0;
                        if (scan(3u + i, &sw, &sh, &sp, &cpu, &len) || !cpu || sw != w || sh != h) break;
                        rn_m2v_rt_texture *st = rn_rt_import_scanout_slot(api, rtdev, sw, sh, sp, cpu, len);
                        if (!st) break;
                        r->tex[r->n++] = st;
                    }
                    rn_log("m2v-rt direct scanout: imported %u display surface(s) of %zux%zu (pipe 1)", r->n, w, h);
                }
            }
        }
        if (r) cur1 = r;
    }
    pthread_mutex_unlock(&mu);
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

#define RN_RT_TILED_SLOTS 6
typedef struct {
    NSUInteger plane;
    uint32_t pf;
    uint32_t w, h;
    uint32_t swizzleKey;
    __strong RNRTTexBox *texBox;
    uint32_t lastSeed;
} RNRTTiledSlot;

@interface RNRTBufBox : NSObject {
@public
    rn_m2v_rt_buffer *buf;
    IOSurfaceRef surf;
    BOOL localWrite;
    unsigned tiledCount;
    RNRTTiledSlot tiled[RN_RT_TILED_SLOTS];
}
@end
@implementation RNRTBufBox
- (void)dealloc {
    for (unsigned i = 0; i < tiledCount; i++) tiled[i].texBox = nil;
    tiledCount = 0;
    if (buf && rn_m2v_rt_get_api()) rn_m2v_rt_get_api()->buffer_destroy(buf);
    buf = NULL;
    if (surf) { CFRelease(surf); surf = NULL; }
}
@end

#define RN_RT_IOSURF_BUF_CAP 256
typedef struct {
    uint32_t sid;
    void *base;
    size_t allocSz;
    __strong RNRTBufBox *box;
} RNRTIoSurfBufEntry;

static RNRTIoSurfBufEntry g_rt_iobufs[RN_RT_IOSURF_BUF_CAP];
static unsigned g_rt_iobuf_count;

// Cache host-imported rt::Buffer per IOSurface so multiple MTLTexture wrappers share the
// exact same BlockId in metal2vulkan-runtime's over.rs. For read-only IOSurfaces (!localWrite),
// also cache a seed-gated Form::Tiled texture in optimal VRAM so unchanged frames cost 0 PCIe DMA.
static RNRTBufBox *rn_rt_iosurf_buf_locked(const rn_m2v_rt_api *api, rn_m2v_rt_device *rtdev,
                                           IOSurfaceRef io, void *base, size_t allocSz,
                                           char *err, size_t errlen) {
    const uint32_t sid = (uint32_t)IOSurfaceGetID(io);
    if (!sid) return nil;
    for (unsigned i = 0; i < g_rt_iobuf_count; i++) {
        if (g_rt_iobufs[i].sid == sid && g_rt_iobufs[i].base == base && g_rt_iobufs[i].allocSz == allocSz) {
            RNRTIoSurfBufEntry hit = g_rt_iobufs[i];
            if (i + 1 < g_rt_iobuf_count) {
                for (unsigned j = i; j + 1 < g_rt_iobuf_count; j++) g_rt_iobufs[j] = g_rt_iobufs[j + 1];
                g_rt_iobufs[g_rt_iobuf_count - 1] = hit;
            }
            return hit.box;
        }
    }
    for (unsigned i = 0; i < g_rt_iobuf_count; ) {
        if (g_rt_iobufs[i].sid == sid || g_rt_iobufs[i].base == base) {
            for (unsigned j = i; j + 1 < g_rt_iobuf_count; j++) g_rt_iobufs[j] = g_rt_iobufs[j + 1];
            g_rt_iobufs[g_rt_iobuf_count - 1].box = nil;
            g_rt_iobuf_count--;
        } else {
            i++;
        }
    }
    rn_m2v_rt_buffer *rb = api->buffer_import_host(rtdev, base, (uint64_t)allocSz, err, errlen);
    if (!rb) return nil;
    RNRTBufBox *box = [RNRTBufBox new];
    box->buf = rb;
    box->surf = (IOSurfaceRef)CFRetain(io);
    if (g_rt_iobuf_count >= RN_RT_IOSURF_BUF_CAP) {
        for (unsigned j = 0; j + 1 < g_rt_iobuf_count; j++) g_rt_iobufs[j] = g_rt_iobufs[j + 1];
        g_rt_iobufs[g_rt_iobuf_count - 1].box = nil;
        g_rt_iobuf_count--;
    }
    g_rt_iobufs[g_rt_iobuf_count++] = (RNRTIoSurfBufEntry){ sid, base, allocSz, box };
    return box;
}

static BOOL rn_rt_iosurf_acquire_tex(const rn_m2v_rt_api *api, rn_m2v_rt_device *rtdev,
                                     IOSurfaceRef io, NSUInteger plane, void *base, size_t allocSz,
                                     uint64_t poff, uint64_t pbpr, const rn_m2v_rt_tex_desc *td,
                                     rn_m2v_rt_texture **outTex, __strong id *outTexOwner,
                                     __strong id *outBufOwner, BOOL *outBorrowed, BOOL *outSeedTiled,
                                     uint32_t *outSeed, char *err, size_t errlen) {
    static int noTiledIo = -1;
    if (noTiledIo < 0) noTiledIo = (getenv("RN_M2V_NO_TILED_IO") != NULL || access("/Users/Shared/rednavi-notiledio", F_OK) == 0) ? 1 : 0;
    if (!api || !rtdev || !io || !base || !allocSz || !td) return NO;
    const BOOL isWritable = (td->usage & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite)) != 0;
    const uint32_t swzKey = (uint32_t)td->swizzle[0] | ((uint32_t)td->swizzle[1] << 8) |
                            ((uint32_t)td->swizzle[2] << 16) | ((uint32_t)td->swizzle[3] << 24);
    @synchronized ([RNRTBufBox class]) {
        RNRTBufBox *box = rn_rt_iosurf_buf_locked(api, rtdev, io, base, allocSz, err, errlen);
        if (!box || !box->buf) return NO;
        if (isWritable) {
            box->localWrite = YES;
            for (unsigned i = 0; i < box->tiledCount; i++) box->tiled[i].texBox = nil;
            box->tiledCount = 0;
        }
        if (!noTiledIo && !isWritable && !box->localWrite &&
            td->texture_type == MTLTextureType2D && td->mipmap_levels <= 1 && td->sample_count <= 1) {
            const uint32_t curSeed = IOSurfaceGetSeed(io);
            for (unsigned i = 0; i < box->tiledCount; i++) {
                RNRTTiledSlot *sl = &box->tiled[i];
                if (sl->plane == plane && sl->pf == td->pixel_format &&
                    sl->w == td->width && sl->h == td->height && sl->swizzleKey == swzKey && sl->texBox) {
                    if (curSeed != sl->lastSeed) {
                        char derr[128] = "";
                        (void)api->texture_did_modify_data(sl->texBox->tex, derr, sizeof(derr));
                        sl->lastSeed = curSeed;
                    }
                    *outTex = sl->texBox->tex;
                    if (outTexOwner) *outTexOwner = sl->texBox;
                    if (outBufOwner) *outBufOwner = box;
                    if (outBorrowed) *outBorrowed = YES;
                    if (outSeedTiled) *outSeedTiled = YES;
                    if (outSeed) *outSeed = curSeed;
                    return YES;
                }
            }
            rn_m2v_rt_texture *tt = api->texture_create_tiled_over_buffer(rtdev, box->buf, td, poff, pbpr, err, errlen);
            if (tt) {
                RNRTTexBox *tb = [RNRTTexBox boxWithTexture:tt];
                if (box->tiledCount >= RN_RT_TILED_SLOTS) {
                    for (unsigned j = 0; j + 1 < box->tiledCount; j++) box->tiled[j] = box->tiled[j + 1];
                    box->tiled[box->tiledCount - 1].texBox = nil;
                    box->tiledCount--;
                }
                box->tiled[box->tiledCount++] = (RNRTTiledSlot){ plane, td->pixel_format, td->width, td->height, swzKey, tb, curSeed };
                *outTex = tb->tex;
                if (outTexOwner) *outTexOwner = tb;
                if (outBufOwner) *outBufOwner = box;
                if (outBorrowed) *outBorrowed = YES;
                if (outSeedTiled) *outSeedTiled = YES;
                if (outSeed) *outSeed = curSeed;
                return YES;
            }
        }
        rn_m2v_rt_texture *rt = api->texture_create_over_buffer(rtdev, box->buf, td, poff, pbpr, err, errlen);
        if (!rt) return NO;
        *outTex = rt;
        if (outTexOwner) *outTexOwner = nil;
        if (outBufOwner) *outBufOwner = box;
        if (outBorrowed) *outBorrowed = NO;
        if (outSeedTiled) *outSeedTiled = NO;
        if (outSeed) *outSeed = IOSurfaceGetSeed(io);
        return YES;
    }
}

static void rn_rt_iosurf_check_seed(const rn_m2v_rt_api *api, RedNaviMTLTexture *root) {
    if (!api || !root || !root->surf || !root->rtSeedTiled || !root->rtTex) return;
    RNRTBufBox *box = (RNRTBufBox *)root->rtBufOwner;
    if (!box) return;
    const uint32_t curSeed = IOSurfaceGetSeed(root->surf);
    @synchronized ([RNRTBufBox class]) {
        if (box->localWrite) {
            char derr[128] = "";
            (void)api->texture_did_modify_data(root->rtTex, derr, sizeof(derr));
            root->surfSeed = curSeed;
            return;
        }
        for (unsigned i = 0; i < box->tiledCount; i++) {
            RNRTTiledSlot *sl = &box->tiled[i];
            if (sl->texBox && sl->texBox->tex == root->rtTex) {
                if (curSeed != sl->lastSeed) {
                    char derr[128] = "";
                    (void)api->texture_did_modify_data(root->rtTex, derr, sizeof(derr));
                    sl->lastSeed = curSeed;
                }
                root->surfSeed = curSeed;
                return;
            }
        }
        if (curSeed != root->surfSeed) {
            char derr[128] = "";
            (void)api->texture_did_modify_data(root->rtTex, derr, sizeof(derr));
            root->surfSeed = curSeed;
        }
    }
}

typedef struct { uint32_t sid; uint64_t gen; } RNRTScanGenEntry;
static RNRTScanGenEntry g_rt_scan_gens[64];
static unsigned g_rt_scan_gen_count;
static os_unfair_lock g_rt_scan_gen_mu = OS_UNFAIR_LOCK_INIT;

static uint64_t rn_rt_scan_gen_bump(uint32_t sid) {
    if (!sid) return 0;
    os_unfair_lock_lock(&g_rt_scan_gen_mu);
    for (unsigned i = 0; i < g_rt_scan_gen_count; i++) {
        if (g_rt_scan_gens[i].sid == sid) {
            uint64_t g = ++g_rt_scan_gens[i].gen;
            os_unfair_lock_unlock(&g_rt_scan_gen_mu);
            return g;
        }
    }
    const unsigned idx = (g_rt_scan_gen_count < 64) ? g_rt_scan_gen_count++ : (sid & 63u);
    g_rt_scan_gens[idx] = (RNRTScanGenEntry){ sid, 1u };
    os_unfair_lock_unlock(&g_rt_scan_gen_mu);
    return 1u;
}

static uint64_t rn_rt_scan_gen_cur(uint32_t sid) {
    if (!sid) return 0;
    os_unfair_lock_lock(&g_rt_scan_gen_mu);
    uint64_t g = 0;
    for (unsigned i = 0; i < g_rt_scan_gen_count; i++) {
        if (g_rt_scan_gens[i].sid == sid) { g = g_rt_scan_gens[i].gen; break; }
    }
    os_unfair_lock_unlock(&g_rt_scan_gen_mu);
    return g;
}

static dispatch_queue_t rn_rt_reap_queue(void) {
    static dispatch_queue_t q;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_queue_attr_t a = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
        q = dispatch_queue_create("rednavi.rt.reap", a);
    });
    return q;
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
            rn_m2v_rt_texture *seed = (g_rt_last_shown[head] && g_rt_last_shown[head]->tex &&
                                       g_rt_last_shown_w[head] == w && g_rt_last_shown_h[head] == h)
                ? g_rt_last_shown[head]->tex : ss->tex[0];
            const MTLPixelFormat seedPf = (g_rt_last_shown[head] && seed == g_rt_last_shown[head]->tex)
                ? g_rt_last_shown_pf[head] : MTLPixelFormatBGRA8Unorm;
            if (seed && !getenv("RN_M2V_SCANOUT_DRYRUN")) {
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

static rn_m2v_rt_texture *rn_rt_stage_lease(uint32_t id, size_t w, size_t h, uint32_t *slot, uint32_t *headOut) {
    static int nostage = -1;
    if (nostage < 0) nostage = access("/Users/Shared/rednavi-nostage", F_OK) == 0;
    if (nostage || !id) return NULL;
    rn_rt_present_fn present = rn_rt_present_sym();
    RNRTScanSet *set = present ? rn_rt_scan_set(id, w, h) : NULL;
    if (!set || (set->head != 0u && set->head != 1u) || set->n != 3u) return NULL;
    const uint32_t leaseCmd = set->head == 1u ? 0xFFFF0210u : 0xFFFF0200u;
    pthread_mutex_lock(&g_rt_stage_mu);
    rn_rt_stage_id_locked(present, id);
    int r = present(leaseCmd, 0);
    pthread_mutex_unlock(&g_rt_stage_mu);
    if (r < 0 || r > 2) return NULL;
    *slot = (uint32_t)r;
    if (headOut) *headOut = set->head;
    return set->tex[r];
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
    rn_m2v_rt_compute_pso *rpso = api->compute_pso_create(
        rtdev, fn->bitcode.bytes, fn->bitcode.length, fn->name.UTF8String,
        nc ? cbuf : NULL, nc, nl ? larr : NULL, nl, &comp_us, err, sizeof(err));
    if (!rpso) {
        rn_log("m2v-rt: compute PSO %s failed: %s", fn->name.UTF8String, err);
        if (error) *error = [NSError errorWithDomain:@"RedNavi" code:3 userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"m2v-rt compute PSO %@: %s", fn->name, err]}];
        return nil;
    }
    if (getenv("RN_LOG_V2")) {
        rn_log("m2v-rt: compute PSO %s compiled in %.2f ms (fcs=%u linked=%u)", fn->name.UTF8String, comp_us / 1000.0, nc, nl);
    }
    RedNaviMTLComputePipelineState *p = [RedNaviMTLComputePipelineState new];
    p->rtPso = rpso;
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
    RedNaviMTLFunction *vfn = [desc.vertexFunction isKindOfClass:[RedNaviMTLFunction class]]
        ? (RedNaviMTLFunction *)desc.vertexFunction : rn_source_function(desc.vertexFunction, dev);
    RedNaviMTLFunction *ffn = nil;
    if (desc.fragmentFunction) {
        ffn = [desc.fragmentFunction isKindOfClass:[RedNaviMTLFunction class]]
            ? (RedNaviMTLFunction *)desc.fragmentFunction : rn_source_function(desc.fragmentFunction, dev);
    }
    if (!vfn || !vfn->bitcode.length) {
        if (error) *error = [NSError errorWithDomain:@"RedNavi" code:2 userInfo:@{NSLocalizedDescriptionKey: @"m2v-rt: vertex function has no AIR bitcode"}];
        return nil;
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
    rn_m2v_rt_render_pso *rpso = api->render_pso_create(
        rtdev,
        vfn->bitcode.bytes, vfn->bitcode.length, vfn->name.UTF8String, vs_nc ? vs_c : NULL, vs_nc,
        ffn ? ffn->bitcode.bytes : NULL, ffn ? ffn->bitcode.length : 0, ffn ? ffn->name.UTF8String : NULL, fs_nc ? fs_c : NULL, fs_nc,
        &rd, &comp_us, err, sizeof(err));
    if (!rpso) {
        rn_log("m2v-rt: render PSO %s / %s failed: %s", vfn->name.UTF8String, ffn ? ffn->name.UTF8String : "-", err);
        if (error) *error = [NSError errorWithDomain:@"RedNavi" code:3 userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"m2v-rt render PSO %@/%@: %s", vfn->name, ffn ? ffn->name : @"-", err]}];
        return nil;
    }
    if (getenv("RN_LOG_V2")) {
        rn_log("m2v-rt: render PSO %s / %s compiled in %.2f ms (vs_fc=%u fs_fc=%u vattr=%u)",
               vfn->name.UTF8String, ffn ? ffn->name.UTF8String : "-", comp_us / 1000.0, vs_nc, fs_nc, rd.nvattr);
    }
    RedNaviMTLRenderPipelineState *p = [RedNaviMTLRenderPipelineState new];
    p->rtPso = rpso;
    p->dev = dev;
    p->discard = !desc.rasterizationEnabled;
    p->names[0] = vfn->name;
    p->names[1] = ffn ? ffn->name : nil;
    return p;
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
    @synchronized (cb->scheduled) {
        if (!cb->schedPublished) {
            cb->schedPublished = YES;
            NSArray *sh = [cb->scheduled copy];
            [cb->scheduled removeAllObjects];
            dispatch_semaphore_signal(cb->schedDone);
            for (MTLCommandBufferHandler h in sh) h((id<MTLCommandBuffer>)cb);
        }
    }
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
    atomic_store_explicit(&cb->signaled_, 1, memory_order_release);
    cb->sigT = rn_media_time();
    dispatch_semaphore_signal(cb->done);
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

    // Collect caller-memory (bytesNoCopy) buffers and IOSurface/srcRaw textures touched by this CB.
    // Lazy-allocate collections so common WindowServer CBs do zero heap churn here.
    __block NSMutableSet<RedNaviMTLBuffer *> *noCopyUsed = nil;
    __block NSMutableOrderedSet<RedNaviMTLTexture *> *surfUsed = nil;
    __block NSMutableOrderedSet<RedNaviMTLTexture *> *surfWritten = nil;
    __block NSMutableOrderedSet<RedNaviMTLTexture *> *surfZeroWritten = nil;
    __block NSMutableOrderedSet<RedNaviMTLTexture *> *surfSeedCheck = nil;

    void (^noteBuf)(RedNaviMTLBuffer *) = ^(RedNaviMTLBuffer *bf) {
        if (bf->userPtr && bf->rtBuf && !bf->rtZeroCopy) {
            if (!noCopyUsed) noCopyUsed = [NSMutableSet set];
            [noCopyUsed addObject:bf];
        }
    };
    void (^noteTex)(RedNaviMTLTexture *, BOOL) = ^(RedNaviMTLTexture *t, BOOL written) {
        RedNaviMTLTexture *root = t->parent ? t->parent : t;
        if (root->srcBuf) noteBuf(root->srcBuf);
        if ((root->surf && !root->zeroCopy) || root->srcRaw || (root->srcBuf && root->rtFallbackBufCopy)) {
            if (!surfUsed) surfUsed = [NSMutableOrderedSet orderedSet];
            [surfUsed addObject:root];
            if (written && root->surf && !root->zeroCopy) {
                if (!surfWritten) surfWritten = [NSMutableOrderedSet orderedSet];
                [surfWritten addObject:root];
            }
        }
        if (written && root->surf && root->zeroCopy && !root->displayScan && !root->rtSeedTiled &&
            (root->usage_ & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite))) {
            if (!surfZeroWritten) surfZeroWritten = [NSMutableOrderedSet orderedSet];
            [surfZeroWritten addObject:root];
        }
        if (root->surf && root->rtSeedTiled) {
            if (!surfSeedCheck) surfSeedCheck = [NSMutableOrderedSet orderedSet];
            [surfSeedCheck addObject:root];
        }
    };

    for (id rec in cb->records) {
        if ([rec isKindOfClass:[RNRenderPass class]]) {
            RNRenderPass *rp = rec;
            for (unsigned i = 0; i < rp->nt; i++) {
                if (rp->tex[i]) noteTex(rp->tex[i], YES);
                if (rp->resolve[i]) noteTex(rp->resolve[i], YES);
            }
            if (rp->depthTex) noteTex(rp->depthTex, YES);
            if (rp->rtStencilTex) noteTex(rp->rtStencilTex, YES);
            for (RNDraw *dw in rp->draws) {
                if (dw->indexBuf) noteBuf(dw->indexBuf);
                for (int st = 0; st < 2; st++) for (int i = 0; i < RN_MTL_SLOTS; i++) {
                    if (dw->bufs[st][i]) noteBuf(dw->bufs[st][i]);
                    if (dw->texs[st][i]) noteTex(dw->texs[st][i], NO);
                }
            }
        } else if ([rec isKindOfClass:[RNDispatch class]]) {
            RNDispatch *d = rec;
            for (int i = 0; i < RN_MTL_SLOTS; i++) {
                if (d->bufs[i]) noteBuf(d->bufs[i]);
                if (d->texs[i]) noteTex(d->texs[i], YES);
            }
        } else if ([rec isKindOfClass:[RNBlit class]]) {
            RNBlit *b = rec;
            if (b->sb) noteBuf(b->sb);
            if (b->db) noteBuf(b->db);
            if (b->st) noteTex(b->st, NO);
            if (b->dt) noteTex(b->dt, YES);
        }
    }

    if (noCopyUsed.count) {
        const uint64_t tNc = mach_absolute_time();
        for (RedNaviMTLBuffer *bf in noCopyUsed) {
            void *dst = api->buffer_contents(bf->rtBuf);
            if (dst && bf->userPtr && bf->len) (void)rn_copy_from_caller(dst, bf->userPtr, bf->len);
        }
        rn_ph(4, tNc);
    }
    if (surfUsed.count || surfSeedCheck.count) {
        const uint64_t tSi = mach_absolute_time();
        for (RedNaviMTLTexture *t in surfUsed) {
            if (t->surf && !t->zeroCopy) rn_rt_sync_iosurface_in(t);
            if (t->srcRaw || (t->srcBuf && t->rtFallbackBufCopy)) rn_rt_sync_srcraw_in(t);
        }
        for (RedNaviMTLTexture *t in surfSeedCheck) {
            rn_rt_iosurf_check_seed(api, t);
        }
        rn_ph(3, tSi);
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
    BOOL scanStaged = NO, scanDirectCopy = NO;
    uint32_t scanSlot = 0, scanHead = 0;
    uint64_t passCount = 0;
    const uint64_t tEnc0 = mach_absolute_time();

    cb->hostStart = rn_media_time();
    cb->gpuStart = cb->hostStart;

    for (id rec in cb->records) {
        if (cb->st == MTLCommandBufferStatusError) break;

        if ([rec isKindOfClass:[RNDispatch class]]) {
            if (benc) { api->blit_end(benc); benc = NULL; }
            RNDispatch *d = rec;
            if (!d->pso || !d->pso->rtPso) { [cb fail:@"m2v-rt: dispatch without runtime compute PSO"]; break; }
            if (!cenc) {
                cenc = api->comp_begin(rcb, err, sizeof(err));
                if (!cenc) { [cb fail:[NSString stringWithFormat:@"m2v-rt comp_begin: %s", err]]; break; }
            }
            if (api->comp_set_pso(cenc, d->pso->rtPso, err, sizeof(err)) != 0) {
                [cb fail:[NSString stringWithFormat:@"m2v-rt comp_set_pso: %s", err]]; break;
            }
            for (unsigned i = 0; i < RN_MTL_SLOTS; i++) {
                if (d->vfts[i] && d->vfts[i]->rtVft) {
                    api->comp_set_vft(cenc, d->vfts[i]->rtVft, i, err, sizeof(err));
                } else if (d->bufs[i] && d->bufs[i]->rtBuf) {
                    api->comp_set_buffer(cenc, d->bufs[i]->rtBuf, d->offs[i], i, err, sizeof(err));
                } else if (d->bytesAt[i]) {
                    api->comp_set_bytes(cenc, d->bytesAt[i].bytes, d->bytesAt[i].length, i, err, sizeof(err));
                } else {
                    api->comp_set_buffer(cenc, NULL, 0, i, err, sizeof(err));
                }
                if (d->texs[i] && d->texs[i]->rtTex) {
                    api->comp_set_texture(cenc, d->texs[i]->rtTex, i, err, sizeof(err));
                } else {
                    api->comp_set_texture(cenc, NULL, i, err, sizeof(err));
                }
                if (i < 16) {
                    if (d->samps[i] && d->samps[i]->rtSamp) {
                        api->comp_set_sampler(cenc, d->samps[i]->rtSamp, i, err, sizeof(err));
                    } else {
                        api->comp_set_sampler(cenc, NULL, i, err, sizeof(err));
                    }
                }
            }
            for (unsigned i = 0; i < RN_TG_SLOTS; i++) {
                if (d->tgLen[i]) api->comp_set_tg_len(cenc, d->tgLen[i], i, err, sizeof(err));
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

        } else if ([rec isKindOfClass:[RNRenderPass class]]) {
            passCount++;
            if (cenc) { api->comp_end(cenc); cenc = NULL; }
            if (benc) { api->blit_end(benc); benc = NULL; }
            RNRenderPass *rp = rec;
            rn_m2v_rt_pass_desc pd;
            memset(&pd, 0, sizeof(pd));
            pd.ncolor = rp->nt;
            pd.render_target_width = rp->areaW;
            pd.render_target_height = rp->areaH;
            for (unsigned i = 0; i < rp->nt && i < 8; i++) {
                if (!rp->tex[i] || !rp->tex[i]->rtTex) continue;
                RedNaviMTLTexture *ri = rp->tex[i]->parent ? rp->tex[i]->parent : rp->tex[i];
                pd.colors[i].texture = rp->tex[i]->rtTex;
                pd.colors[i].resolve_texture = (rp->resolve[i] && rp->resolve[i]->rtTex) ? rp->resolve[i]->rtTex : NULL;
                pd.colors[i].level = rp->rtLevel[i];
                pd.colors[i].slice = rp->rtSlice[i];
                // Preserve prior pixels on DontCare for displayScan (or WindowServer partial dirty-rect passes),
                // matching legacy rn_vk.c which always uses VK_ATTACHMENT_LOAD_OP_LOAD when not clearing.
                pd.colors[i].load_action = (rp->rtLoad[i] == 0u && (ri->displayScan || rn_is_ws())) ? 1u : rp->rtLoad[i];
                pd.colors[i].store_action = rp->rtStore[i];
                for (int c = 0; c < 4; c++) pd.colors[i].clear_rgba[c] = rp->clearColor[i][c];
            }
            if (rp->depthTex && rp->depthTex->rtTex) {
                pd.depth_texture = rp->depthTex->rtTex;
                pd.depth_load = rp->rtDepthLoad;
                pd.depth_store = rp->rtDepthStore;
                pd.clear_depth = rp->depthValue;
            }
            if (rp->rtStencilTex && rp->rtStencilTex->rtTex) {
                pd.stencil_texture = rp->rtStencilTex->rtTex;
                pd.stencil_load = rp->rtStencilLoad;
                pd.stencil_store = rp->rtStencilStore;
                pd.clear_stencil = rp->stencilValue;
            }
            rn_m2v_rt_rend_enc *renc = api->rend_begin(rcb, &pd, err, sizeof(err));
            if (!renc) { [cb fail:[NSString stringWithFormat:@"m2v-rt rend_begin: %s", err]]; break; }

            uint32_t prevBufMask[2] = {0, 0}, prevTexMask[2] = {0, 0}, prevSampMask[2] = {0, 0};
            for (RNDraw *dw in rp->draws) {
                if (!dw->pso || dw->pso->discard) continue;
                if (!dw->pso->rtPso) { [cb fail:@"m2v-rt: draw without runtime render PSO"]; break; }
                if (api->rend_set_pso(renc, dw->pso->rtPso, err, sizeof(err)) != 0) {
                    [cb fail:[NSString stringWithFormat:@"m2v-rt rend_set_pso: %s", err]]; break;
                }
                api->rend_set_ds(renc, (dw->dsObj && dw->dsObj->rtDs) ? dw->dsObj->rtDs : NULL);
                api->rend_set_cull(renc, dw->cull);
                api->rend_set_winding(renc, dw->clockwise ? 1u : 0u);
                if (dw->hasViewport) {
                    if (api->rend_set_viewport(renc, dw->viewport[0], dw->viewport[1], dw->viewport[2],
                                               dw->viewport[3], dw->viewport[4], dw->viewport[5], err, sizeof(err)) != 0)
                        rn_log("m2v-rt set_viewport failed: %s", err);
                }
                if (dw->hasScissor) {
                    api->rend_set_scissor(renc, dw->scissor[0], dw->scissor[1], dw->scissor[2], dw->scissor[3]);
                } else if (rp->nt > 0 && rp->tex[0]) {
                    api->rend_set_scissor(renc, 0, 0, (uint32_t)rp->tex[0]->w, (uint32_t)rp->tex[0]->h);
                }
                if (dw->hasBlendColor) {
                    api->rend_set_blend_color(renc, dw->blendColor[0], dw->blendColor[1], dw->blendColor[2], dw->blendColor[3]);
                }
                api->rend_set_stencil_ref(renc, dw->ds.front.ref, dw->ds.back.ref);

                for (unsigned st = 0; st < 2; st++) {
                    uint32_t newBuf = 0, newTex = 0, newSamp = 0;
                    for (unsigned i = 0; i < RN_MTL_SLOTS; i++) {
                        const uint32_t bit = 1u << i;
                        if (dw->bufs[st][i] && dw->bufs[st][i]->rtBuf) {
                            api->rend_set_buffer(renc, st, dw->bufs[st][i]->rtBuf, dw->offs[st][i], i, err, sizeof(err));
                            newBuf |= bit;
                        } else if (dw->bytesAt[st][i]) {
                            api->rend_set_bytes(renc, st, dw->bytesAt[st][i].bytes, dw->bytesAt[st][i].length, i, err, sizeof(err));
                            newBuf |= bit;
                        } else if (prevBufMask[st] & bit) {
                            api->rend_set_buffer(renc, st, NULL, 0, i, err, sizeof(err));
                        }
                        if (dw->texs[st][i] && dw->texs[st][i]->rtTex) {
                            if (api->rend_set_texture(renc, st, dw->texs[st][i]->rtTex, i, err, sizeof(err)) != 0)
                                rn_log("m2v-rt set_texture(%u,%u) failed: %s", st, i, err);
                            newTex |= bit;
                        } else if (prevTexMask[st] & bit) {
                            api->rend_set_texture(renc, st, NULL, i, err, sizeof(err));
                        }
                        if (i < 16) {
                            if (dw->samps[st][i] && dw->samps[st][i]->rtSamp) {
                                api->rend_set_sampler(renc, st, dw->samps[st][i]->rtSamp, i, err, sizeof(err));
                                newSamp |= bit;
                            } else if (prevSampMask[st] & bit) {
                                api->rend_set_sampler(renc, st, NULL, i, err, sizeof(err));
                            }
                        }
                    }
                    prevBufMask[st] = newBuf;
                    prevTexMask[st] = newTex;
                    prevSampMask[st] = newSamp;
                }

                int rc;
                if (dw->indexBuf && dw->indexBuf->rtBuf) {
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
            api->rend_end(renc);

        } else if ([rec isKindOfClass:[RNBlit class]]) {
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
                    rc = api->blit_copy_buf_to_tex(benc, b->sb->rtBuf, b->soff, b->sbpr, b->sbpi,
                        (uint32_t)b->sz.width, (uint32_t)b->sz.height, (uint32_t)MAX((NSUInteger)1, b->sz.depth),
                        b->dt->rtTex, (uint32_t)b->dslice, (uint32_t)b->dlevel,
                        (uint32_t)b->dorg.x, (uint32_t)b->dorg.y, (uint32_t)b->dorg.z, err, sizeof(err));
                }
                break;
            case 1: // texture to buffer
                if (b->st && b->st->rtTex && b->db && b->db->rtBuf) {
                    rc = api->blit_copy_tex_to_buf(benc, b->st->rtTex, (uint32_t)b->sslice, (uint32_t)b->slevel,
                        (uint32_t)b->so.x, (uint32_t)b->so.y, (uint32_t)b->so.z,
                        (uint32_t)b->sz.width, (uint32_t)b->sz.height, (uint32_t)MAX((NSUInteger)1, b->sz.depth),
                        b->db->rtBuf, b->doff, b->dbpr, b->dbpi, err, sizeof(err));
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

        } else if ([rec isKindOfClass:[RNEventOp class]]) {
            RNEventOp *ev = rec;
            if (ev->wait) {
                // Wait before submitting subsequent commands if needed.
                if (ev->event) {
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
        cb->rtScanGen && cb->rtScanGenId == scanId && cb->rtScanGen != rn_rt_scan_gen_cur(scanId)) {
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
    if (scanSrc && cb->st != MTLCommandBufferStatusError && !getenv("RN_M2V_SCANOUT_DRYRUN")) {
        rn_m2v_rt_texture *stageTex = rn_rt_stage_lease(scanId, scanW, scanH, &scanSlot, &scanHead);
        rn_m2v_rt_texture *copyDst = stageTex;
        if (stageTex) {
            scanStaged = YES;
        } else {
            RNRTScanSet *ss = rn_rt_scan_set(scanId, scanW, scanH);
            const BOOL nostage = (access("/Users/Shared/rednavi-nostage", F_OK) == 0);
            if (ss && ss->n && (ss->n < 2 || nostage)) {
                copyDst = ss->tex[0];
                scanHead = ss->head < 2u ? ss->head : 0u;
                scanDirectCopy = YES;
            }
        }
        if (copyDst) {
            if (scanSrcPf != MTLPixelFormatBGRA8Unorm) {
                if (benc) { api->blit_end(benc); benc = NULL; }
                if (rn_rt_encode_scanout_convert(api, cb->dev, rcb, scanSrc, copyDst, MTLPixelFormatBGRA8Unorm, (uint32_t)scanW, (uint32_t)scanH, err, sizeof(err)) != 0) {
                    rn_log("m2v-rt direct scanout: format convert (%lu -> BGRA8, %zux%zu) failed: %s", (unsigned long)scanSrcPf, scanW, scanH, err);
                    scanStaged = NO;
                    scanDirectCopy = NO;
                }
            } else {
                if (!benc) benc = api->blit_begin(rcb, err, sizeof(err));
                if (benc) {
                    if (api->blit_copy_tex(benc, scanSrc, 0, 0, 0, 0, 0, (uint32_t)scanW, (uint32_t)scanH, 1,
                                           copyDst, 0, 0, 0, 0, 0, err, sizeof(err)) != 0) {
                        rn_log("m2v-rt direct scanout: blit_copy_tex(%zux%zu) failed: %s", scanW, scanH, err);
                        scanStaged = NO;
                        scanDirectCopy = NO;
                    }
                }
            }
        }
    }

    if (benc) { api->blit_end(benc); benc = NULL; }
    rn_ph(0, tEnc0);

    // Async pipelining for GPU-only intermediate CBs (e.g. Liquid Glass 47-68-pass blur CB #2
    // or coalesced backdrop CB #1): submit without blocking rn_commit_queue() so CB #1/#2/#3
    // pipeline back-to-back on RADV, and reap completion/queuedTex/handlers in FIFO order.
    const BOOL canAsyncPipe = (cb->st != MTLCommandBufferStatusError &&
                               cb->asyncIntermediate_ &&
                               !noCopyUsed.count && !surfWritten.count &&
                               !surfZeroWritten.count && !scanSrc &&
                               !postSignals.count && !getenv("RN_M2V_SYNC_CB"));
    if (canAsyncPipe) {
        if (api->cb_commit(rcb, err, sizeof(err)) == 0) {
            dispatch_async(rn_rt_reap_queue(), ^{
                char werr[512] = "";
                if (api->cb_wait(rcb, werr, sizeof(werr)) != 0) {
                    [cb fail:[NSString stringWithFormat:@"m2v-rt cb_wait: %s", werr]];
                }
                api->cb_destroy(rcb);
                cb->gpuEnd = rn_media_time();
                cb->bodyEndT = cb->gpuEnd;
                rn_rt_finish_cb(cb);
            });
            return;
        }
        [cb fail:[NSString stringWithFormat:@"m2v-rt cb_commit: %s", err]];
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
        if (noCopyUsed.count) {
            const uint64_t tNcOut = mach_absolute_time();
            for (RedNaviMTLBuffer *bf in noCopyUsed) {
                const void *src = api->buffer_contents(bf->rtBuf);
                if (src && bf->userPtr && bf->len) (void)rn_copy_to_caller(bf->userPtr, src, bf->len);
            }
            rn_ph(4, tNcOut);
        }
        for (RedNaviMTLTexture *t in surfWritten) {
            rn_rt_sync_iosurface_out(t);
        }
        if (surfZeroWritten.count) rn_seed_bump(surfZeroWritten, nil);
        if (scanSrc && (scanStaged || scanDirectCopy)) {
            BOOL presented = YES;
            if (scanStaged) presented = (rn_rt_stage_commit(scanHead, scanId, scanSlot) == 0);
            if (presented) {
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

    const uint64_t tHand0 = mach_absolute_time();
    rn_rt_finish_cb(cb);
    rn_ph(6, tHand0);
}
