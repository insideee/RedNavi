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
               getenv("RN_M2V_RT_CACHE") ? getenv("RN_M2V_RT_CACHE") : "(none)");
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
    const void *base = IOSurfaceGetBaseAddressOfPlane(t->surf, t->surfPlane);
    const size_t bpr = IOSurfaceGetBytesPerRowOfPlane(t->surf, t->surfPlane);
    const size_t h = IOSurfaceGetHeightOfPlane(t->surf, t->surfPlane);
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
    void *base = IOSurfaceGetBaseAddressOfPlane(t->surf, t->surfPlane);
    const size_t bpr = IOSurfaceGetBytesPerRowOfPlane(t->surf, t->surfPlane);
    const size_t h = IOSurfaceGetHeightOfPlane(t->surf, t->surfPlane);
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
    if (!t || !t->srcRaw || !t->rtTex) return;
    const rn_m2v_rt_api *api = rn_m2v_rt_get_api();
    if (!api) return;
    char err[256] = "";
    const uint64_t total = (t->h > 1 ? (t->h - 1) * t->srcBpr : 0) + t->w * (t->texel ? t->texel : 4);
    api->texture_replace_region(t->rtTex, 0, 0, 0, (uint32_t)t->w, (uint32_t)t->h, 1,
                                0, 0, t->srcRaw, total, (uint64_t)t->srcBpr, 0, err, sizeof(err));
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
    NSMutableSet<RedNaviMTLBuffer *> *noCopyUsed = [NSMutableSet set];
    NSMutableOrderedSet<RedNaviMTLTexture *> *surfUsed = [NSMutableOrderedSet orderedSet];
    NSMutableOrderedSet<RedNaviMTLTexture *> *surfWritten = [NSMutableOrderedSet orderedSet];

    void (^noteBuf)(RedNaviMTLBuffer *) = ^(RedNaviMTLBuffer *bf) {
        if (bf && bf->userPtr && bf->rtBuf && !bf->rtZeroCopy) [noCopyUsed addObject:bf];
    };
    void (^noteTex)(RedNaviMTLTexture *, BOOL) = ^(RedNaviMTLTexture *t, BOOL written) {
        if (!t) return;
        RedNaviMTLTexture *root = t->parent ? t->parent : t;
        if ((root->surf && !root->zeroCopy) || root->srcRaw) {
            [surfUsed addObject:root];
            if (written && root->surf && !root->zeroCopy) [surfWritten addObject:root];
        }
    };

    for (id rec in cb->records) {
        if ([rec isKindOfClass:[RNDispatch class]]) {
            RNDispatch *d = rec;
            for (int i = 0; i < RN_MTL_SLOTS; i++) {
                noteBuf(d->bufs[i]);
                noteTex(d->texs[i], YES);
            }
        } else if ([rec isKindOfClass:[RNRenderPass class]]) {
            RNRenderPass *rp = rec;
            for (unsigned i = 0; i < rp->nt; i++) { noteTex(rp->tex[i], YES); noteTex(rp->resolve[i], YES); }
            for (RNDraw *dw in rp->draws) {
                if (dw->indexBuf) noteBuf(dw->indexBuf);
                for (int st = 0; st < 2; st++) for (int i = 0; i < RN_MTL_SLOTS; i++) {
                    noteBuf(dw->bufs[st][i]);
                    noteTex(dw->texs[st][i], NO);
                }
            }
        } else if ([rec isKindOfClass:[RNBlit class]]) {
            RNBlit *b = rec;
            noteBuf(b->sb); noteBuf(b->db);
            noteTex(b->st, NO); noteTex(b->dt, YES);
        }
    }

    for (RedNaviMTLBuffer *bf in noCopyUsed) {
        void *dst = api->buffer_contents(bf->rtBuf);
        if (dst && bf->userPtr && bf->len) memcpy(dst, bf->userPtr, bf->len);
    }
    for (RedNaviMTLTexture *t in surfUsed) {
        if (t->surf) rn_rt_sync_iosurface_in(t);
        if (t->srcRaw) rn_rt_sync_srcraw_in(t);
    }

    char err[512] = "";
    rn_m2v_rt_cb *rcb = api->cb_create(rtdev, err, sizeof(err));
    if (!rcb) {
        [cb fail:[NSString stringWithFormat:@"m2v-rt cb_create: %s", err]];
        rn_rt_finish_cb(cb);
        return;
    }

    rn_m2v_rt_comp_enc *cenc = NULL;
    rn_m2v_rt_blit_enc *benc = NULL;
    NSMutableArray<RNEventOp *> *postSignals = [NSMutableArray array];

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
                pd.colors[i].texture = rp->tex[i]->rtTex;
                pd.colors[i].resolve_texture = (rp->resolve[i] && rp->resolve[i]->rtTex) ? rp->resolve[i]->rtTex : NULL;
                pd.colors[i].level = rp->rtLevel[i];
                pd.colors[i].slice = rp->rtSlice[i];
                pd.colors[i].load_action = rp->rtLoad[i];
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
                }
                if (dw->hasBlendColor) {
                    api->rend_set_blend_color(renc, dw->blendColor[0], dw->blendColor[1], dw->blendColor[2], dw->blendColor[3]);
                }
                api->rend_set_stencil_ref(renc, dw->ds.front.ref, dw->ds.back.ref);

                for (unsigned st = 0; st < 2; st++) {
                    for (unsigned i = 0; i < RN_MTL_SLOTS; i++) {
                        if (dw->bufs[st][i] && dw->bufs[st][i]->rtBuf) {
                            api->rend_set_buffer(renc, st, dw->bufs[st][i]->rtBuf, dw->offs[st][i], i, err, sizeof(err));
                        } else if (dw->bytesAt[st][i]) {
                            api->rend_set_bytes(renc, st, dw->bytesAt[st][i].bytes, dw->bytesAt[st][i].length, i, err, sizeof(err));
                        } else {
                            api->rend_set_buffer(renc, st, NULL, 0, i, err, sizeof(err));
                        }
                        if (dw->texs[st][i] && dw->texs[st][i]->rtTex) {
                            if (api->rend_set_texture(renc, st, dw->texs[st][i]->rtTex, i, err, sizeof(err)) != 0)
                                rn_log("m2v-rt set_texture(%u,%u) failed: %s", st, i, err);
                        } else {
                            api->rend_set_texture(renc, st, NULL, i, err, sizeof(err));
                        }
                        if (i < 16) {
                            if (dw->samps[st][i] && dw->samps[st][i]->rtSamp) {
                                api->rend_set_sampler(renc, st, dw->samps[st][i]->rtSamp, i, err, sizeof(err));
                            } else {
                                api->rend_set_sampler(renc, st, NULL, i, err, sizeof(err));
                            }
                        }
                    }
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
                [postSignals addObject:ev];
            }
        }
    }

    if (cenc) { api->comp_end(cenc); cenc = NULL; }
    if (benc) { api->blit_end(benc); benc = NULL; }

    if (cb->st != MTLCommandBufferStatusError) {
        if (api->cb_commit_and_wait(rcb, err, sizeof(err)) != 0) {
            [cb fail:[NSString stringWithFormat:@"m2v-rt cb_commit_and_wait: %s", err]];
        }
    }
    api->cb_destroy(rcb);
    cb->gpuEnd = rn_media_time();
    cb->bodyEndT = cb->gpuEnd;

    if (cb->st != MTLCommandBufferStatusError) {
        for (RedNaviMTLBuffer *bf in noCopyUsed) {
            const void *src = api->buffer_contents(bf->rtBuf);
            if (src && bf->userPtr && bf->len) memcpy(bf->userPtr, src, bf->len);
        }
        for (RedNaviMTLTexture *t in surfWritten) {
            rn_rt_sync_iosurface_out(t);
        }
        for (RNEventOp *ev in postSignals) {
            if (ev->event) ev->event.signaledValue = ev->value;
        }
    }

    rn_rt_finish_cb(cb);
}

