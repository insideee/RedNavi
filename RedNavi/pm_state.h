// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Power-management state machine, GPU submit gate, and per-head DPMS
// quarantine guard (pure C++17, zero IOKit headers, host-testable).
//
// Synchronization contract:
//  - All mutators must be called with RedNaviProbe::pmLock held.
//  - Lock-free readers (systemState(), isHeadAwake(), stagedQuarantineGuard(),
//    isSuspendedOrFailed()) use __atomic_load_n(__ATOMIC_ACQUIRE) and may be
//    called safely while holding modeLock or without pmLock.
#ifndef REDNAVI_PM_STATE_H
#define REDNAVI_PM_STATE_H

#include <stdint.h>

namespace rn_pm {

constexpr uint32_t kMaxHeads = 2u;

enum class SystemState : uint8_t {
    Running   = 0,
    Quiescing = 1,
    Suspended = 2,
    Resuming  = 3,
    Failed    = 4,
};

enum class SubmitGate : uint8_t {
    Allow         = 0, // GPU is Running: caller entered (activeSubmits incremented)
    WaitForResume = 1, // Quiescing / Suspended / Resuming: caller must sleep on pmWaitEvent
    RejectFailed  = 2, // Resume failed: fail-fast with kIOReturnNotReady / kIOReturnDeviceError
};

struct Stats {
    uint32_t suspendStarts {0};
    uint32_t suspendCompletes {0};
    uint32_t quiesceAborts {0};
    uint32_t resumeStarts {0};
    uint32_t resumeCompletes {0};
    uint32_t resumeFailures {0};
    uint32_t dpmsSleepCount[kMaxHeads] {0, 0};
    uint32_t dpmsWakeCount[kMaxHeads] {0, 0};
    uint32_t submitWaits {0};
    uint32_t quarantineGuardHits[kMaxHeads] {0, 0};
};

class Controller {
    uint8_t state_ {static_cast<uint8_t>(SystemState::Running)};
    uint8_t headAwake_[kMaxHeads] {1u, 1u};
    uint32_t activeSubmits_ {0};
    uint32_t waitingSubmits_ {0};
    Stats stats_ {};

    void storeState(SystemState s) {
        __atomic_store_n(&state_, static_cast<uint8_t>(s), __ATOMIC_RELEASE);
    }

public:
    // --- Lock-free readers (safe under modeLock or without pmLock) ---

    SystemState systemState() const {
        return static_cast<SystemState>(__atomic_load_n(&state_, __ATOMIC_ACQUIRE));
    }

    bool isHeadAwake(uint32_t head) const {
        if (head >= kMaxHeads) return false;
        return __atomic_load_n(&headAwake_[head], __ATOMIC_ACQUIRE) != 0u;
    }

    // Trap A guard: returns true whenever a display head's OTG/HUBP may be
    // stopped (DPMS sleep or system non-Running), telling presentStaged* and
    // RN_PRESENT_LEASE* NOT to poll flipLatched() or increment stagedExpiries.
    bool stagedQuarantineGuard(uint32_t head) const {
        if (systemState() != SystemState::Running) return true;
        return !isHeadAwake(head);
    }

    bool isRunning() const { return systemState() == SystemState::Running; }
    bool isSuspendedOrFailed() const {
        const SystemState s = systemState();
        return s == SystemState::Suspended || s == SystemState::Failed;
    }

    // --- Readers under pmLock ---

    uint32_t activeSubmits() const { return activeSubmits_; }
    uint32_t waitingSubmits() const { return waitingSubmits_; }
    const Stats &stats() const { return stats_; }

    // --- Client submit gate (call under pmLock) ---

    SubmitGate tryEnterSubmit() {
        const SystemState s = systemState();
        if (s == SystemState::Running) {
            activeSubmits_++;
            return SubmitGate::Allow;
        }
        if (s == SystemState::Failed) {
            return SubmitGate::RejectFailed;
        }
        stats_.submitWaits++;
        return SubmitGate::WaitForResume;
    }

    // Returns true when activeSubmits drops to 0 during Quiescing (caller should
    // wake the suspend thread via IOLockWakeup).
    bool exitSubmit() {
        if (activeSubmits_ > 0u) activeSubmits_--;
        return activeSubmits_ == 0u && systemState() == SystemState::Quiescing;
    }

    void noteWaiterEnter() { waitingSubmits_++; }
    void noteWaiterExit() {
        if (waitingSubmits_ > 0u) waitingSubmits_--;
    }

    // --- System S3 lifecycle transitions (call under pmLock) ---

    // Running -> Quiescing. Returns false if not currently Running.
    bool beginQuiesce() {
        if (systemState() != SystemState::Running) return false;
        storeState(SystemState::Quiescing);
        stats_.suspendStarts++;
        return true;
    }

    bool canCompleteQuiesce() const {
        return systemState() == SystemState::Quiescing && activeSubmits_ == 0u;
    }

    // Roll back a timed-out or aborted suspend cleanly (Quiescing -> Running).
    // Caller must wake waitingSubmits_ after unlocking/signaling pmLock.
    bool abortQuiesce() {
        if (systemState() != SystemState::Quiescing) return false;
        storeState(SystemState::Running);
        stats_.quiesceAborts++;
        return true;
    }

    // Quiescing -> Suspended (requires activeSubmits_ == 0 unless forced on
    // timeout after engine reset/drain).
    bool markSuspended(bool forceAfterDrainTimeout = false) {
        if (systemState() != SystemState::Quiescing) return false;
        if (!forceAfterDrainTimeout && activeSubmits_ != 0u) return false;
        storeState(SystemState::Suspended);
        stats_.suspendCompletes++;
        return true;
    }

    // Suspended -> Resuming (also accepts Quiescing if wake raced suspend).
    bool beginResume() {
        const SystemState s = systemState();
        if (s != SystemState::Suspended && s != SystemState::Quiescing) return false;
        storeState(SystemState::Resuming);
        stats_.resumeStarts++;
        return true;
    }

    // Resuming -> Running. Caller must broadcast-wake waitingSubmits_.
    bool markRunning() {
        if (systemState() != SystemState::Resuming) return false;
        storeState(SystemState::Running);
        stats_.resumeCompletes++;
        return true;
    }

    // Any non-Running state (or fatal hardware error) -> Failed.
    // Caller must broadcast-wake waitingSubmits_ so blocked threads fail fast.
    void markFailed() {
        storeState(SystemState::Failed);
        stats_.resumeFailures++;
    }

    // --- Per-head DPMS state (call under pmLock, or serialized with modeLock) ---

    void setHeadAwake(uint32_t head, bool awake) {
        if (head >= kMaxHeads) return;
        const bool prev = __atomic_load_n(&headAwake_[head], __ATOMIC_RELAXED) != 0u;
        __atomic_store_n(&headAwake_[head], awake ? 1u : 0u, __ATOMIC_RELEASE);
        if (prev && !awake) stats_.dpmsSleepCount[head]++;
        else if (!prev && awake) stats_.dpmsWakeCount[head]++;
    }

    void recordQuarantineGuardHit(uint32_t head) {
        if (head < kMaxHeads) __atomic_add_fetch(&stats_.quarantineGuardHits[head], 1u, __ATOMIC_RELAXED);
    }
};

} // namespace rn_pm

#endif
