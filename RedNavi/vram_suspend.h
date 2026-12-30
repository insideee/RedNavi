// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Chunked SDMA0-backed VRAM suspend/resume state manager with sparse 64 KiB
// zero-chunk skipping (pure C++17, zero IOKit headers, host-testable via mock
// callbacks).
#ifndef REDNAVI_VRAM_SUSPEND_H
#define REDNAVI_VRAM_SUSPEND_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace rn_pm {

constexpr uint32_t kVramChunkBytes = 4u << 20;            // 4 MiB SDMA0 GART staging window
constexpr uint32_t kSparseSubChunkBytes = 64u << 10;      // 64 KiB sparse unit (64 bits per 4 MiB chunk)
constexpr uint64_t kVramSaveCapBytes = 6ull << 30;        // 6 GiB safety ceiling

enum class RegionKind : uint8_t {
    BoVram    = 0, // bos[idx] with dom != 0 (RN_BO_VRAM / RN_BO_VRAM_VISIBLE)
    VmPageRun = 1, // coalesced run of allocated 4 KB pages in vmPool[]
    Cursor    = 2, // 64 KB cursor plane surface
    Scanout   = 3, // active front scanout surface
};

struct RegionDesc {
    uint64_t vramOff {0};
    uint64_t size {0};
    uint32_t tag {0}; // bo index, head index, or start page
    RegionKind kind {RegionKind::BoVram};
};

struct SavedRegion {
    RegionDesc desc {};
    void *hostHandle {nullptr}; // opaque IOBufferMemoryDescriptor* (null when nonZeroMask == 0)
    uint8_t *hostCpu {nullptr}; // compact non-zero sub-chunks (nonZeroBytes bytes)
    uint64_t nonZeroMask {0};   // bit k set iff sub-chunk k contains any non-zero byte
    uint32_t nonZeroBytes {0};  // sum of lengths of set-bit sub-chunks (<= chunkBytes)
};

struct VramSuspendStats {
    uint32_t regionsAttempted {0};
    uint32_t regionsSaved {0};
    uint32_t regionsRestored {0};
    uint32_t chunksCopied {0};
    uint64_t bytesSaved {0};
    uint64_t allocBytes {0};
    uint64_t zeroSkippedBytes {0};
    uint64_t bytesRestored {0};
    uint32_t zeroSubChunks {0};
    uint32_t nonZeroSubChunks {0};
    bool capExceeded {false};
    bool ioFailed {false};
    bool allocFailed {false};
};

// Coalesce set bits in vmPool[] (1 bit per 4 KB page) into contiguous RegionDesc runs.
// Returns number of runs written (up to maxOut). If more runs exist than maxOut,
// returns > maxOut (caller detects truncation).
static inline uint32_t coalesceVmPoolRuns(const uint32_t *vmPool,
                                          uint32_t totalPages,
                                          uint64_t vmTablesVramBase,
                                          RegionDesc *out,
                                          uint32_t maxOut) {
    uint32_t count = 0;
    uint32_t p = 0;
    while (p < totalPages) {
        const uint32_t word = vmPool[p / 32u];
        if (word == 0u && (p & 31u) == 0u) {
            p += 32u;
            continue;
        }
        if (((word >> (p & 31u)) & 1u) == 0u) {
            p++;
            continue;
        }
        const uint32_t start = p;
        while (p < totalPages && ((vmPool[p / 32u] >> (p & 31u)) & 1u) != 0u) {
            p++;
        }
        if (count < maxOut) {
            out[count].vramOff = vmTablesVramBase + static_cast<uint64_t>(start) * 4096ull;
            out[count].size = static_cast<uint64_t>(p - start) * 4096ull;
            out[count].tag = start;
            out[count].kind = RegionKind::VmPageRun;
        }
        count++;
    }
    return count;
}

static inline bool subChunkIsZero(const uint8_t *ptr, uint32_t len) {
    uint32_t off = 0;
    while (off + 8u <= len) {
        uint64_t w = 0;
        memcpy(&w, ptr + off, 8u);
        if (w != 0ull) return false;
        off += 8u;
    }
    while (off < len) {
        if (ptr[off] != 0u) return false;
        off++;
    }
    return true;
}

// Callbacks concept:
//   struct Callbacks {
//       void    *allocHost(uint64_t bytes, uint8_t **outCpu);
//       void     freeHost(void *handle);
//       uint8_t *stageCpu();
//       bool     copyVramToStage(uint64_t vramOff, uint32_t bytes);
//       bool     copyStageToVram(uint64_t vramOff, uint32_t bytes);
//   };
class VramSuspendStore {
    SavedRegion *slots_ {nullptr};
    uint32_t capacity_ {0};
    uint32_t count_ {0};
    uint32_t chunkBytes_ {kVramChunkBytes};
    uint32_t subChunkBytes_ {kSparseSubChunkBytes};
    uint64_t maxTotalBytes_ {kVramSaveCapBytes};
    VramSuspendStats stats_ {};

public:
    void configure(SavedRegion *backingSlots,
                   uint32_t capacity,
                   uint32_t chunkBytes = kVramChunkBytes,
                   uint64_t maxTotalBytes = kVramSaveCapBytes,
                   uint32_t subChunkBytes = kSparseSubChunkBytes) {
        slots_ = backingSlots;
        capacity_ = capacity;
        count_ = 0;
        subChunkBytes_ = subChunkBytes ? subChunkBytes : kSparseSubChunkBytes;
        chunkBytes_ = chunkBytes ? chunkBytes : kVramChunkBytes;
        const uint64_t maxChunk = static_cast<uint64_t>(subChunkBytes_) * 64ull;
        if (chunkBytes_ > maxChunk) chunkBytes_ = static_cast<uint32_t>(maxChunk);
        maxTotalBytes_ = maxTotalBytes;
        stats_ = {};
    }

    uint32_t savedCount() const { return count_; }
    const SavedRegion *savedAt(uint32_t i) const { return i < count_ ? &slots_[i] : nullptr; }
    const VramSuspendStats &stats() const { return stats_; }

    template <typename Callbacks>
    void discardAll(Callbacks &cb) {
        for (uint32_t i = 0; i < count_; i++) {
            if (slots_[i].hostHandle) {
                cb.freeHost(slots_[i].hostHandle);
                slots_[i].hostHandle = nullptr;
                slots_[i].hostCpu = nullptr;
            }
            slots_[i].nonZeroMask = 0ull;
            slots_[i].nonZeroBytes = 0u;
        }
        count_ = 0;
    }

    // Save one <= chunkBytes_ piece already loaded in stage, compacting non-zero
    // subChunkBytes_ sub-chunks. Allocates 0 host bytes if all sub-chunks are zero.
    template <typename Callbacks>
    bool savePiece(const RegionDesc &pieceDesc, uint8_t *stage, Callbacks &cb) {
        if (count_ >= capacity_ || !stage || pieceDesc.size == 0u || pieceDesc.size > chunkBytes_) {
            stats_.allocFailed = true;
            return false;
        }
        const uint32_t pieceLen = static_cast<uint32_t>(pieceDesc.size);
        const uint32_t numSub = (pieceLen + subChunkBytes_ - 1u) / subChunkBytes_;
        uint64_t mask = 0ull;
        uint32_t nzBytes = 0u;
        for (uint32_t k = 0; k < numSub; k++) {
            const uint32_t subOff = k * subChunkBytes_;
            const uint32_t subLen = (pieceLen - subOff > subChunkBytes_) ? subChunkBytes_ : (pieceLen - subOff);
            if (subChunkIsZero(stage + subOff, subLen)) {
                stats_.zeroSubChunks++;
            } else {
                mask |= (1ull << k);
                nzBytes += subLen;
                stats_.nonZeroSubChunks++;
            }
        }

        SavedRegion &slot = slots_[count_++];
        slot.desc = pieceDesc;
        slot.hostHandle = nullptr;
        slot.hostCpu = nullptr;
        slot.nonZeroMask = mask;
        slot.nonZeroBytes = nzBytes;

        if (mask == 0ull) {
            stats_.zeroSkippedBytes += pieceLen;
            return true;
        }

        uint8_t *cpu = nullptr;
        void *handle = cb.allocHost(nzBytes, &cpu);
        if (!handle || !cpu) {
            if (handle) cb.freeHost(handle);
            stats_.allocFailed = true;
            return false;
        }
        slot.hostHandle = handle;
        slot.hostCpu = cpu;

        uint32_t dstOff = 0u;
        for (uint32_t k = 0; k < numSub; k++) {
            if (((mask >> k) & 1ull) == 0ull) continue;
            const uint32_t subOff = k * subChunkBytes_;
            const uint32_t subLen = (pieceLen - subOff > subChunkBytes_) ? subChunkBytes_ : (pieceLen - subOff);
            memcpy(cpu + dstOff, stage + subOff, subLen);
            dstOff += subLen;
        }
        stats_.allocBytes += nzBytes;
        stats_.zeroSkippedBytes += (pieceLen - nzBytes);
        return true;
    }

    // Save all non-empty regions in <= chunkBytes_ slots, skipping all-zero
    // subChunkBytes_ sub-chunks. On ANY failure (cap exceeded, OOM, or SDMA error),
    // immediately discards all already-saved host buffers (zero leaks) and returns false.
    template <typename Callbacks>
    bool saveAll(const RegionDesc *regions, uint32_t regionCount, Callbacks &cb) {
        discardAll(cb);
        stats_ = {};
        if (!slots_ && regionCount > 0u) return false;

        // Pass 1: validate alignment, total footprint, and <= chunkBytes_ piece slot count.
        uint64_t plannedBytes = 0;
        uint32_t activePieces = 0;
        for (uint32_t i = 0; i < regionCount; i++) {
            if (regions[i].size == 0u) continue;
            if ((regions[i].vramOff & 3ull) != 0ull || (regions[i].size & 3ull) != 0ull) {
                stats_.ioFailed = true;
                return false;
            }
            if (plannedBytes > maxTotalBytes_ || regions[i].size > maxTotalBytes_ - plannedBytes) {
                stats_.capExceeded = true;
                return false;
            }
            const uint64_t pieces = (regions[i].size + chunkBytes_ - 1ull) / chunkBytes_;
            if (pieces > static_cast<uint64_t>(capacity_ - activePieces)) {
                stats_.allocFailed = true;
                return false;
            }
            plannedBytes += regions[i].size;
            activePieces += static_cast<uint32_t>(pieces);
        }
        if (activePieces == 0u) return true;

        uint8_t *const stage = cb.stageCpu();
        if (!stage) {
            stats_.allocFailed = true;
            return false;
        }

        // Pass 2: stream VRAM -> staging window and call savePiece() per <= chunkBytes_ slice.
        for (uint32_t i = 0; i < regionCount; i++) {
            const RegionDesc &r = regions[i];
            if (r.size == 0u) continue;
            stats_.regionsAttempted++;

            uint64_t off = 0;
            while (off < r.size) {
                const uint64_t rem = r.size - off;
                const uint32_t pieceLen = rem > chunkBytes_ ? chunkBytes_ : static_cast<uint32_t>(rem);
                if (!cb.copyVramToStage(r.vramOff + off, pieceLen)) {
                    stats_.ioFailed = true;
                    discardAll(cb);
                    return false;
                }
                stats_.chunksCopied++;
                const RegionDesc piece = {r.vramOff + off, pieceLen, r.tag, r.kind};
                if (!savePiece(piece, stage, cb)) {
                    discardAll(cb);
                    return false;
                }
                off += pieceLen;
            }

            stats_.regionsSaved++;
            stats_.bytesSaved += r.size;
        }
        return true;
    }

    // Restore all saved piece slots to their exact original vramOff (explicitly zero-filling
    // skipped sub-chunks because GDDR6 contents are undefined after D3cold), then release
    // every host backing buffer (even on partial failure, so host memory never leaks).
    template <typename Callbacks>
    bool restoreAll(Callbacks &cb) {
        bool ok = true;
        stats_.regionsRestored = 0;
        stats_.bytesRestored = 0;

        if (count_ == 0u) return true;
        uint8_t *const stage = cb.stageCpu();
        if (!stage) {
            stats_.ioFailed = true;
            discardAll(cb);
            return false;
        }

        bool stageAllZero = false;
        for (uint32_t i = 0; i < count_; i++) {
            const SavedRegion &slot = slots_[i];
            const RegionDesc &r = slot.desc;
            if (r.size == 0u) continue;
            const uint32_t pieceLen = static_cast<uint32_t>(r.size);

            if (slot.nonZeroMask == 0ull) {
                if (!stageAllZero) {
                    memset(stage, 0, chunkBytes_);
                    stageAllZero = true;
                }
            } else {
                if (!slot.hostHandle || !slot.hostCpu) {
                    stats_.ioFailed = true;
                    ok = false;
                    break;
                }
                stageAllZero = false;
                const uint32_t numSub = (pieceLen + subChunkBytes_ - 1u) / subChunkBytes_;
                uint32_t srcOff = 0u;
                for (uint32_t k = 0; k < numSub; k++) {
                    const uint32_t subOff = k * subChunkBytes_;
                    const uint32_t subLen = (pieceLen - subOff > subChunkBytes_) ? subChunkBytes_ : (pieceLen - subOff);
                    if (((slot.nonZeroMask >> k) & 1ull) != 0ull) {
                        memcpy(stage + subOff, slot.hostCpu + srcOff, subLen);
                        srcOff += subLen;
                    } else {
                        memset(stage + subOff, 0, subLen);
                    }
                }
            }

            if (!cb.copyStageToVram(r.vramOff, pieceLen)) {
                stats_.ioFailed = true;
                ok = false;
                break;
            }
            stats_.chunksCopied++;
            stats_.regionsRestored++;
            stats_.bytesRestored += pieceLen;
        }

        discardAll(cb);
        return ok;
    }
};

} // namespace rn_pm

#endif
