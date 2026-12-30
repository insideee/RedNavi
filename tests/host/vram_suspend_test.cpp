// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7 and RedNavi contributors
#include "vram_suspend.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

static int g_fails = 0;

#define CHECK(cond, msg)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg);\
            g_fails++;                                                     \
        }                                                                  \
    } while (0)

struct MockGpuCb {
    std::vector<uint8_t> vram;
    std::vector<uint8_t> stage;
    uint32_t liveAllocs {0};
    uint32_t failAllocAt {0};
    uint32_t allocSeq {0};
    uint32_t failReadChunkAt {0};
    uint32_t failWriteChunkAt {0};
    uint32_t readChunks {0};
    uint32_t writeChunks {0};
    uint32_t maxChunkSeen {0};

    explicit MockGpuCb(size_t stageBytes = rn_pm::kVramChunkBytes) : stage(stageBytes, 0xCC) {}

    void *allocHost(uint64_t bytes, uint8_t **outCpu) {
        allocSeq++;
        if (failAllocAt && allocSeq == failAllocAt) return nullptr;
        uint8_t *p = static_cast<uint8_t *>(malloc(static_cast<size_t>(bytes)));
        if (!p) return nullptr;
        liveAllocs++;
        *outCpu = p;
        return p;
    }

    void freeHost(void *handle) {
        if (!handle) return;
        liveAllocs--;
        free(handle);
    }

    uint8_t *stageCpu() { return stage.empty() ? nullptr : stage.data(); }

    bool copyVramToStage(uint64_t vramOff, uint32_t bytes) {
        readChunks++;
        if (bytes > maxChunkSeen) maxChunkSeen = bytes;
        if (bytes > stage.size()) return false;
        if (failReadChunkAt && readChunks == failReadChunkAt) return false;
        if (vramOff + bytes > vram.size()) return false;
        memcpy(stage.data(), vram.data() + vramOff, bytes);
        return true;
    }

    bool copyStageToVram(uint64_t vramOff, uint32_t bytes) {
        writeChunks++;
        if (bytes > maxChunkSeen) maxChunkSeen = bytes;
        if (bytes > stage.size()) return false;
        if (failWriteChunkAt && writeChunks == failWriteChunkAt) return false;
        if (vramOff + bytes > vram.size()) return false;
        memcpy(vram.data() + vramOff, stage.data(), bytes);
        return true;
    }
};

static void testFullNonZeroRoundTrip() {
    MockGpuCb cb(8192);
    cb.vram.resize(128 * 1024);
    for (size_t i = 0; i < cb.vram.size(); i++) cb.vram[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xffu);
    const std::vector<uint8_t> golden = cb.vram;

    rn_pm::RegionDesc regions[4] = {
        {4096, 20480, 0, rn_pm::RegionKind::BoVram},
        {32768, 0, 1, rn_pm::RegionKind::BoVram},
        {40960, 12288, 2, rn_pm::RegionKind::VmPageRun},
        {65536, 4096, 0, rn_pm::RegionKind::Cursor},
    };
    rn_pm::SavedRegion slots[8] {};
    rn_pm::VramSuspendStore store;
    store.configure(slots, 8, 8192, 64 * 1024, 1024);

    CHECK(store.saveAll(regions, 4, cb), "saveAll succeeds");
    CHECK(store.savedCount() == 6u, "6 piece slots saved");
    CHECK(cb.liveAllocs == 6u, "6 host buffers alive");
    CHECK(store.stats().allocBytes == 36864u, "36 KiB allocated");
    CHECK(store.stats().zeroSkippedBytes == 0u, "0 zero bytes skipped");

    memset(cb.vram.data(), 0xAA, cb.vram.size());
    CHECK(store.restoreAll(cb), "restoreAll succeeds");
    CHECK(cb.liveAllocs == 0u && store.savedCount() == 0u, "zero leaks");
    CHECK(memcmp(cb.vram.data() + 4096, golden.data() + 4096, 20480) == 0, "region 0 exact");
    CHECK(memcmp(cb.vram.data() + 40960, golden.data() + 40960, 12288) == 0, "region 2 exact");
    CHECK(memcmp(cb.vram.data() + 65536, golden.data() + 65536, 4096) == 0, "region 3 exact");
    CHECK(cb.vram[0] == 0xAA && cb.vram[32768] == 0xAA, "unsaved regions untouched");
}

static void testAllZero16MiBSlab() {
    const uint32_t kSlab = 16u << 20;
    MockGpuCb cb(rn_pm::kVramChunkBytes);
    cb.vram.assign(kSlab, 0u);

    rn_pm::RegionDesc regions[1] = {{0, kSlab, 0, rn_pm::RegionKind::BoVram}};
    rn_pm::SavedRegion slots[8] {};
    rn_pm::VramSuspendStore store;
    store.configure(slots, 8, rn_pm::kVramChunkBytes, 64u << 20);

    CHECK(store.saveAll(regions, 1, cb), "all-zero 16 MiB saveAll succeeds");
    CHECK(store.savedCount() == 4u, "4 all-zero 4 MiB slots");
    CHECK(store.stats().allocBytes == 0u, "0 bytes allocated");
    CHECK(store.stats().zeroSkippedBytes == kSlab, "16 MiB zero skipped");
    CHECK(store.stats().zeroSubChunks == 256u && store.stats().nonZeroSubChunks == 0u, "sub-chunk accounting");
    CHECK(cb.liveAllocs == 0u && cb.allocSeq == 0u, "zero host alloc calls");

    const uint32_t poison = 0xDEADBEEFu;
    for (uint32_t off = 0; off < kSlab; off += 4u) memcpy(cb.vram.data() + off, &poison, 4u);

    CHECK(store.restoreAll(cb), "all-zero 16 MiB restoreAll succeeds");
    CHECK(store.stats().bytesRestored == kSlab, "16 MiB restored");
    bool allZero = true;
    for (uint32_t off = 0; off < kSlab; off += 8u) {
        uint64_t w = 0;
        memcpy(&w, cb.vram.data() + off, 8u);
        if (w != 0ull) { allZero = false; break; }
    }
    CHECK(allZero, "poisoned 16 MiB VRAM 100% zeroed after restore");
}

static void testPartialZeroAndNonAlignedTail() {
    const uint32_t kSize = 140u << 10;
    MockGpuCb cb(rn_pm::kVramChunkBytes);
    cb.vram.assign(256u << 10, 0u);
    const uint32_t kBase = 4096u;
    for (uint32_t i = 0; i < (64u << 10); i++) cb.vram[kBase + i] = static_cast<uint8_t>((i * 19u + 7u) | 1u);
    cb.vram[kBase + (128u << 10) + (12u << 10) - 1u] = 0x5Au;
    const std::vector<uint8_t> golden = cb.vram;

    rn_pm::RegionDesc regions[1] = {{kBase, kSize, 7, rn_pm::RegionKind::BoVram}};
    rn_pm::SavedRegion slots[4] {};
    rn_pm::VramSuspendStore store;
    store.configure(slots, 4, rn_pm::kVramChunkBytes, rn_pm::kVramSaveCapBytes);

    CHECK(store.saveAll(regions, 1, cb), "sparse 140 KiB saveAll succeeds");
    CHECK(slots[0].nonZeroMask == ((1ull << 0) | (1ull << 2)), "bits 0 and 2 set");
    CHECK(slots[0].nonZeroBytes == (76u << 10), "64K + 12K compact");
    CHECK(store.stats().allocBytes == (76u << 10), "allocBytes == 76 KiB");
    CHECK(store.stats().zeroSkippedBytes == (64u << 10), "zeroSkippedBytes == 64 KiB");

    memset(cb.vram.data(), 0xA5, cb.vram.size());
    CHECK(store.restoreAll(cb), "sparse 140 KiB restoreAll succeeds");
    CHECK(memcmp(cb.vram.data() + kBase, golden.data() + kBase, kSize) == 0, "exact byte-for-byte match");
    CHECK(cb.vram[0] == 0xA5 && cb.vram[kBase + kSize] == 0xA5, "neighbors untouched");
}

static void testStageAllZeroReuseAcrossTransitions() {
    const uint32_t kTotal = 16u << 20;
    MockGpuCb cb(rn_pm::kVramChunkBytes);
    cb.vram.assign(kTotal, 0u);
    cb.vram[(8u << 20) + (64u << 10) + 123u] = 0xE7u;
    const std::vector<uint8_t> golden = cb.vram;

    rn_pm::RegionDesc regions[1] = {{0, kTotal, 3, rn_pm::RegionKind::BoVram}};
    rn_pm::SavedRegion slots[8] {};
    rn_pm::VramSuspendStore store;
    store.configure(slots, 8, rn_pm::kVramChunkBytes, 64u << 20);

    CHECK(store.saveAll(regions, 1, cb), "mixed transition saveAll succeeds");
    CHECK(store.stats().allocBytes == rn_pm::kSparseSubChunkBytes, "only 64 KiB allocated");
    CHECK(cb.liveAllocs == 1u, "only 1 buffer allocated");

    memset(cb.vram.data(), 0x77, cb.vram.size());
    memset(cb.stage.data(), 0x99, cb.stage.size());
    CHECK(store.restoreAll(cb), "mixed transition restoreAll succeeds");
    CHECK(cb.liveAllocs == 0u, "zero leaks");
    CHECK(memcmp(cb.vram.data(), golden.data(), kTotal) == 0, "all 4 chunks match golden");
}

static void testPartialFailureRollbackNoLeaks() {
    MockGpuCb cb(8192);
    cb.vram.resize(64 * 1024, 0x55);
    rn_pm::RegionDesc regions[3] = {
        {0, 8192, 0, rn_pm::RegionKind::BoVram},
        {8192, 16384, 1, rn_pm::RegionKind::BoVram},
        {24576, 8192, 2, rn_pm::RegionKind::BoVram},
    };
    rn_pm::SavedRegion slots[8] {};
    rn_pm::VramSuspendStore store;
    store.configure(slots, 8, 8192, 64 * 1024, 1024);

    cb.failAllocAt = 2;
    CHECK(!store.saveAll(regions, 3, cb), "OOM fails");
    CHECK(store.stats().allocFailed && cb.liveAllocs == 0u && store.savedCount() == 0u, "zero leaks on OOM");

    cb.failAllocAt = 0;
    cb.failReadChunkAt = 3;
    CHECK(!store.saveAll(regions, 3, cb), "read error fails");
    CHECK(store.stats().ioFailed && cb.liveAllocs == 0u && store.savedCount() == 0u, "zero leaks on read error");

    cb.failReadChunkAt = 0;
    cb.allocSeq = 0;
    store.configure(slots, 8, 8192, 16384, 1024);
    CHECK(!store.saveAll(regions, 3, cb), "cap exceeded fails");
    CHECK(store.stats().capExceeded && cb.allocSeq == 0u, "zero allocs on cap exceeded");

    store.configure(slots, 3, 8192, 64 * 1024, 1024);
    CHECK(!store.saveAll(regions, 3, cb), "slot capacity exceeded fails");
    CHECK(store.stats().allocFailed && cb.allocSeq == 0u, "zero allocs on slot overflow");

    store.configure(slots, 8, 8192, 64 * 1024, 1024);
    CHECK(store.saveAll(regions, 3, cb), "save succeeds before restore error");
    cb.failWriteChunkAt = 2;
    CHECK(!store.restoreAll(cb), "restore fails on write error");
    CHECK(store.stats().ioFailed && cb.liveAllocs == 0u && store.savedCount() == 0u, "zero leaks on restore failure");
}

static void testVmPoolCoalescing() {
    uint32_t pool[4] = {0, 0, 0, 0};
    pool[0] = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 31);
    pool[1] = (1u << 0) | (1u << 1);
    pool[3] = (1u << 4);
    rn_pm::RegionDesc runs[8] {};
    const uint32_t n = rn_pm::coalesceVmPoolRuns(pool, 128, 0x60000000ull, runs, 8);
    CHECK(n == 3u, "3 coalesced runs");
    CHECK(runs[0].vramOff == 0x60000000ull && runs[0].size == 3u * 4096u, "run 0");
    CHECK(runs[1].vramOff == 0x60000000ull + 31u * 4096u && runs[1].size == 3u * 4096u, "run 1 crosses word boundary");
    CHECK(runs[2].vramOff == 0x60000000ull + 100u * 4096u && runs[2].size == 4096u, "run 2");
}

int main() {
    testFullNonZeroRoundTrip();
    testAllZero16MiBSlab();
    testPartialZeroAndNonAlignedTail();
    testStageAllZeroReuseAcrossTransitions();
    testPartialFailureRollbackNoLeaks();
    testVmPoolCoalescing();
    if (g_fails == 0) {
        printf("vram_suspend_test: ALL PASS\n");
        return 0;
    }
    fprintf(stderr, "vram_suspend_test: %d FAILURE(S)\n", g_fails);
    return 1;
}
