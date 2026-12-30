// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Phase 1 (dual-head Display Sleep / DPMS with B1/B2/B3 fixes) and Phase 2
// (opt-in IOPM S3 suspend/resume with SDMA0 WB VRAM backup, hardware reality
// probe, cold PSP-loaded DMCUB, and cold DCN 3.2.1 restore) orchestrator.
// Included by RedNavi/kern_probe.cpp after RedNaviProbe method definitions.
//
// Lock ordering (NEVER invert):
//   Level 0: IOKit PM / DisplayWrangler / WorkLoop callback
//   Level 1: pmLock     (leaf-short state/waiter lock; freed in free(), NOT stop())
//   Level 2: modeLock   (display pipes, DPMS, cursor, staged rings)
//   Level 3: queueLock  (GFX/Compute/VCN submission & reset)
//   Level 4: boLock     (bos[], shares[], vmSpace[]/vmSlot[], gartNextPage)
//   Level 5: vmPtLock   (vmPool[] bitmap)
//   Level 6: smuLock    (SMU13 mailbox)
#ifndef REDNAVI_PM_SEQUENCE_H
#define REDNAVI_PM_SEQUENCE_H

#include "mmhub_regs.h"

static IOPMPowerState kRNPowerStates[2] = {
    { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable,
      kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
};

static IOPMPowerState kRNHeadPowerStates[2] = {
    { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable,
      kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
};

static constexpr uint32_t kGartStageStart = 15360u; // top 1024 pages (4 MiB) reserved for SDMA0 S3 staging
static constexpr uint32_t kGartStagePages = 1024u;
static constexpr uint64_t kSdmaStageGartVa = 0x2000000000ull + static_cast<uint64_t>(kGartStageStart) * 4096ull;
static constexpr uint32_t kVramSuspendCap = 4096u;

// --- Submit & Cleanup Gates (called by IOAccelRedNaviClient BEFORE client->lock) ---

bool RedNaviProbe::pmEnterSubmit(uint32_t timeoutMs) {
    if (!s3Enabled || !pmLock) return true;
    IOLockLock(pmLock);
    for (;;) {
        const rn_pm::SubmitGate g = pmState.tryEnterSubmit();
        if (g == rn_pm::SubmitGate::Allow) {
            IOLockUnlock(pmLock);
            return true;
        }
        if (g == rn_pm::SubmitGate::RejectFailed) {
            IOLockUnlock(pmLock);
            return false;
        }
        pmState.noteWaiterEnter();
        AbsoluteTime dl;
        clock_interval_to_deadline(timeoutMs, kMillisecondScale, &dl);
        const int w = IOLockSleepDeadline(pmLock, &pmWaitEvent, dl, THREAD_ABORTSAFE);
        pmState.noteWaiterExit();
        if (w != THREAD_AWAKENED) {
            IOLockUnlock(pmLock);
            return false;
        }
    }
}

void RedNaviProbe::pmExitSubmit() {
    if (!s3Enabled || !pmLock) return;
    IOLockLock(pmLock);
    const bool wakeQuiesce = pmState.exitSubmit();
    if (wakeQuiesce) IOLockWakeup(pmLock, &pmQuiesceEvent, false);
    IOLockUnlock(pmLock);
}

// Uninterruptible cleanup gate for clientClose(): prevents a SIGKILLed process
// from issuing BAR5/VRAM MMIO while the GPU is in Quiescing/Suspended/Resuming.
// Returns true if entered as an active submit while Running (caller MUST call
// pmExitSubmit() on exit), or false if skipped (disabled or Failed).
bool RedNaviProbe::pmEnterCleanup() {
    if (!s3Enabled || !pmLock) return false;
    IOLockLock(pmLock);
    for (;;) {
        const rn_pm::SubmitGate g = pmState.tryEnterSubmit();
        if (g == rn_pm::SubmitGate::Allow) {
            IOLockUnlock(pmLock);
            return true;
        }
        if (g == rn_pm::SubmitGate::RejectFailed) {
            IOLockUnlock(pmLock);
            return false;
        }
        pmState.noteWaiterEnter();
        IOLockSleep(pmLock, &pmWaitEvent, THREAD_UNINT);
        pmState.noteWaiterExit();
    }
}

// --- Phase 1 Telemetry & IODisplayWrangler Notifications (B1 Dekker teardown) ---

void RedNaviProbe::publishDpmsTelemetry() {
    uint32_t v[10] {};
    if (modeLock) {
        IOLockLock(modeLock);
        v[0] = static_cast<uint32_t>(dpmsCtrl[0].state);
        v[1] = static_cast<uint32_t>(dpmsCtrl[1].state);
        v[2] = dpmsCtrl[0].sleepCount;
        v[3] = dpmsCtrl[0].wakeCount;
        v[4] = dpmsCtrl[1].sleepCount;
        v[5] = dpmsCtrl[1].wakeCount;
        v[6] = dpmsCtrl[0].failCount + dpmsCtrl[1].failCount;
        IOLockUnlock(modeLock);
    }
    v[7] = __atomic_load_n(&wranglerAttached, __ATOMIC_ACQUIRE) ? 1u : 0u;
    v[8] = __atomic_load_n(&pmState.stats().quarantineGuardHits[0], __ATOMIC_RELAXED);
    v[9] = __atomic_load_n(&pmState.stats().quarantineGuardHits[1], __ATOMIC_RELAXED);
    static const char *const names[10] = {
        "p0_state", "p1_state",
        "p0_sleeps", "p0_wakes",
        "p1_sleeps", "p1_wakes",
        "fails", "wrangler_attached",
        "p0_guard_hits", "p1_guard_hits",
    };
    rnPublish(this, "dcn321-dpms", names, v, 10);
}

bool RedNaviProbe::wranglerMatched(void *target, void *, IOService *svc, IONotifier *) {
    RedNaviProbe *const me = static_cast<RedNaviProbe *>(target);
    if (!me || !svc) return true;
    __atomic_add_fetch(&me->pmActiveCallbacks, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&me->pmStopping, __ATOMIC_SEQ_CST)) {
        __atomic_sub_fetch(&me->pmActiveCallbacks, 1u, __ATOMIC_SEQ_CST);
        return true;
    }

    IONotifier *n = svc->registerInterest(gIOGeneralInterest,
                                          &RedNaviProbe::wranglerPowerEvent,
                                          me, nullptr);
    bool kept = false;
    if (n && me->pmLock) {
        IOLockLock(me->pmLock);
        if (__atomic_load_n(&me->pmStopping, __ATOMIC_ACQUIRE) || me->wranglerInterest != nullptr) {
            IOLockUnlock(me->pmLock);
            n->remove();
        } else {
            me->wranglerInterest = n;
            __atomic_store_n(&me->wranglerAttached, true, __ATOMIC_RELEASE);
            kept = true;
            IOLockUnlock(me->pmLock);
        }
    } else if (n) {
        n->remove();
    }
    if (kept) me->publishDpmsTelemetry();
    IOLog("RedNavi: DPMS attached to IODisplayWrangler (%s)\n", kept ? "ok" : "skipped");
    __atomic_sub_fetch(&me->pmActiveCallbacks, 1u, __ATOMIC_SEQ_CST);
    return true;
}

IOReturn RedNaviProbe::wranglerPowerEvent(void *target, void *, UInt32 message,
                                          IOService *, void *, vm_size_t) {
    RedNaviProbe *const me = static_cast<RedNaviProbe *>(target);
    if (!me) return kIOReturnSuccess;
    __atomic_add_fetch(&me->pmActiveCallbacks, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&me->pmStopping, __ATOMIC_SEQ_CST) ||
        !me->navi33DpmsEnabled ||
        me->pmState.systemState() != rn_pm::SystemState::Running) {
        __atomic_sub_fetch(&me->pmActiveCallbacks, 1u, __ATOMIC_SEQ_CST);
        return kIOReturnSuccess;
    }

    if (message == kIOMessageDeviceWillPowerOff) {
        IOLog("RedNavi: DPMS display sleep (IODisplayWrangler)\n");
        me->dcn321DpmsSet(0u, false);
        if (me->dcn321Pipe1Active) me->dcn321DpmsSet(1u, false);
    } else if (message == kIOMessageDeviceHasPoweredOn) {
        IOLog("RedNavi: DPMS display wake (IODisplayWrangler)\n");
        me->dcn321DpmsSet(0u, true);
        if (me->dcn321Pipe1Active) me->dcn321DpmsSet(1u, true);
    }
    __atomic_sub_fetch(&me->pmActiveCallbacks, 1u, __ATOMIC_SEQ_CST);
    return kIOReturnSuccess;
}

void RedNaviProbe::pmStart() {
    if (!pmLock) pmLock = IOLockAlloc();
    __atomic_store_n(&pmStopping, false, __ATOMIC_SEQ_CST);
    if (asic != &kRNAsicNavi33 || !inheritPipe) return;

    if (navi33DpmsEnabled) {
        publishDpmsTelemetry();
        OSDictionary *match = serviceMatching("IODisplayWrangler");
        if (match) {
            wranglerMatch = addMatchingNotification(gIOPublishNotification, match,
                                                    &RedNaviProbe::wranglerMatched,
                                                    this, nullptr, 0);
            match->release();
        }
    }

    if (s3Enabled && pci) {
        if (!vbiosCopy) dumpVbios();
        dcn321CaptureColdSnapshot();
        PMinit();
        pci->joinPMtree(this);
        const IOReturn pr = registerPowerDriver(this, kRNPowerStates, 2);
        if (pr == kIOReturnSuccess) {
            makeUsable(); // P0-IOPM-1: assert device usable immediately after registerPowerDriver
            pmRegistered = true;
            if (headNub1 != nullptr && !headNub1PmRegistered) {
                headNub1->PMinit();
                this->joinPMtree(headNub1);
                if (headNub1->registerPowerDriver(headNub1, kRNHeadPowerStates, 2) == kIOReturnSuccess) {
                    headNub1->makeUsable();
                    headNub1PmRegistered = true;
                } else {
                    headNub1->PMstop();
                }
            }
            __atomic_store_n(&pmArmed, true, __ATOMIC_SEQ_CST);
        } else {
            IOLog("RedNavi: IOPM registerPowerDriver failed: 0x%x\n", static_cast<unsigned>(pr));
        }
        IOLog("RedNavi: IOPM S3 power driver registered (opt-in rednavi_s3=1)\n");
    }
}

void RedNaviProbe::pmStop() {
    // S3-B8 + P0-LOCK-1: mark Stopping + Failed and broadcast wake BEFORE draining;
    // pmLock itself is freed in RedNaviProbe::free() so late waiters never touch freed memory.
    __atomic_store_n(&pmStopping, true, __ATOMIC_SEQ_CST);
    if (pmLock) {
        IOLockLock(pmLock);
        pmState.markFailed();
        IOLockWakeup(pmLock, &pmWaitEvent, false);
        IOLockWakeup(pmLock, &pmQuiesceEvent, false);
        IOLockUnlock(pmLock);
    }

    if (wranglerMatch) {
        wranglerMatch->remove();
        wranglerMatch = nullptr;
    }
    IONotifier *interest = nullptr;
    if (pmLock) {
        IOLockLock(pmLock);
        interest = wranglerInterest;
        wranglerInterest = nullptr;
        __atomic_store_n(&wranglerAttached, false, __ATOMIC_RELEASE);
        IOLockUnlock(pmLock);
    }
    if (interest) interest->remove();

    for (uint32_t ms = 0; ms < 5000u; ms++) {
        bool busy = (__atomic_load_n(&pmActiveCallbacks, __ATOMIC_ACQUIRE) != 0u);
        if (!busy && pmLock) {
            IOLockLock(pmLock);
            busy = (pmState.waitingSubmits() != 0u || pmState.activeSubmits() != 0u);
            IOLockUnlock(pmLock);
        }
        if (!busy) break;
        IOSleep(1);
    }

    if (headNub1PmRegistered && headNub1) {
        headNub1->PMstop();
        headNub1PmRegistered = false;
    }
    if (pmRegistered) {
        PMstop();
        pmRegistered = false;
    }

    if (vramSuspendSlots) {
        for (uint32_t i = 0; i < vramStore.savedCount(); i++) {
            const rn_pm::SavedRegion *r = vramStore.savedAt(i);
            if (r && r->hostHandle) {
                IOBufferMemoryDescriptor *md = static_cast<IOBufferMemoryDescriptor *>(r->hostHandle);
                md->complete();
                md->release();
            }
        }
        vramStore.configure(nullptr, 0);
        IOFree(vramSuspendSlots, sizeof(rn_pm::SavedRegion) * kVramSuspendCap);
        vramSuspendSlots = nullptr;
    }
    freeSdmaStageBo();
}

// --- Phase 1: Dual-Head DCN 3.2.1 DPMS (with B2 & B3 fixes) ---

bool RedNaviProbe::dcn321RetrainDpLink(uint32_t b2, rn_navi33::modeset::ActiveLink &link, bool coldPhyInit) {
    namespace reg = rn_navi33::modeset::reg;
    namespace bit = rn_navi33::modeset::bit;
    namespace dpt = rn_navi33::dp_train;
    if (!dcn321DmubUp || link.dp.aux >= 5u) return false;
    uint32_t b1 = 0;
    const bool haveB1 = ipBase(kRNHwIdDmu, &b1, 1);

    const uint8_t phy = link.phyId < 5u ? link.phyId : link.dig;
    const uint32_t dig = link.dig;
    const uint32_t digBeCntl = (b2 + reg::kDig0BeCntl + dig * reg::kDigStride) * 4u;
    const uint32_t digBeEnCntl = (b2 + reg::kDig0BeEnCntl + dig * reg::kDigStride) * 4u;
    const uint32_t dpLinkCntl = (b2 + dpt::kRegDpLinkCntl + dig * reg::kDigStride) * 4u;
    const uint32_t dpConfig = (b2 + dpt::kRegDpConfig + dig * reg::kDigStride) * 4u;
    const uint32_t dpDphyCntl = (b2 + dpt::kRegDpDphyCntl + dig * reg::kDigStride) * 4u;
    const uint32_t dpPatSel = (b2 + dpt::kRegDpDphyTrainingPatternSel + dig * reg::kDigStride) * 4u;
    const uint32_t dpScram = (b2 + dpt::kRegDpDphyScramCntl + dig * reg::kDigStride) * 4u;
    const auto upd = [&](uint32_t regByte, uint32_t mask, uint32_t val) {
        wr(regByte, (rd(regByte) & ~mask) | (val & mask));
    };
    const auto auxRd = [&](uint32_t addr, uint8_t *buf, uint32_t len) -> bool {
        for (int t = 0; t < 6; t++) {
            if (dpcdRead(link.dp.aux, addr, buf, len)) return true;
            IOSleep(2);
        }
        return false;
    };
    const auto auxWr = [&](uint32_t addr, const uint8_t *buf, uint32_t len) -> bool {
        for (int t = 0; t < 6; t++) {
            if (dpcdWrite(link.dp.aux, addr, buf, len)) return true;
            IOSleep(2);
        }
        return false;
    };
    const auto sendDpTx = [&](uint8_t action, uint8_t modeOrLane, uint8_t lanes, uint32_t symclk10k) -> bool {
        uint8_t txCmd[64] {};
        txCmd[0] = 128; txCmd[1] = 1; txCmd[3] = 60;
        txCmd[4 + 0] = phy; txCmd[4 + 1] = action; txCmd[4 + 2] = modeOrLane; txCmd[4 + 3] = lanes;
        memcpy(txCmd + 4 + 4, &symclk10k, 4);
        txCmd[4 + 8] = static_cast<uint8_t>(link.hpdSel + 1u);
        txCmd[4 + 9] = (action == 7u) ? 0u : static_cast<uint8_t>(1u << link.fe);
        txCmd[4 + 10] = (action == 1u) ? 0u : 19u;
        txCmd[4 + 11] = (action == 11u) ? 0xf6u : 0xf4u;
        return dcn321DmubCmd(txCmd);
    };

    if (coldPhyInit) {
        struct rn_dp_path dpTmp {};
        dpTmp.aux = link.dp.aux;
        dpTmp.hpd_sel = static_cast<uint8_t>(link.hpdSel + 1u);
        uint32_t oldPads[3] {};
        dpAuxPads(dpTmp, oldPads);
        if (link.hpdSel < 5u) {
            const uint32_t hpdReg = (b2 + 0x1f16u + static_cast<uint32_t>(link.hpdSel) * 8u) * 4u;
            wr(hpdReg, rd(hpdReg) | bit::kHpdControlEn);
        }
    }

    uint8_t dpcd[16] {};
    bool gotCaps = false;
    if (coldPhyInit) {
        uint8_t d0 = 0x01u;
        for (int t = 0; t < 20; t++) {
            if (dpcdWrite(link.dp.aux, 0x00600u, &d0, 1u)) break;
            IOSleep(20);
        }
        IOSleep(20);
        for (int t = 0; t < 30; t++) {
            if (dpcdRead(link.dp.aux, 0u, dpcd, 16u)) { gotCaps = true; break; }
            IOSleep(10);
        }
    } else {
        gotCaps = auxRd(0u, dpcd, 16u);
        if (!gotCaps) {
            uint8_t d0 = 0x01u;
            for (int t = 0; t < 20; t++) {
                if (dpcdWrite(link.dp.aux, 0x00600u, &d0, 1u)) break;
                IOSleep(20);
            }
            IOSleep(20);
            for (int t = 0; t < 30; t++) {
                if (dpcdRead(link.dp.aux, 0u, dpcd, 16u)) { gotCaps = true; break; }
                IOSleep(10);
            }
        }
    }

    dpt::SinkCaps caps {};
    if (gotCaps) (void)dpt::parseSinkCaps(dpcd, &caps);
    const uint8_t reqRate = link.dp.rate ? link.dp.rate : (caps.maxLinkRate ? caps.maxLinkRate : 0x0au);
    const uint8_t reqLanes = link.dp.lanes ? link.dp.lanes : (caps.maxLaneCount ? caps.maxLaneCount : 4u);
    if (!caps.maxLinkRate) caps.maxLinkRate = reqRate;
    if (!caps.maxLaneCount) caps.maxLaneCount = reqLanes;

    bool phyActive = false;
    uint8_t activeRate = reqRate;
    uint8_t activeLanes = reqLanes;

    const auto setPhy = [&](uint8_t rate, uint8_t lanes, const uint8_t swing[4], const uint8_t pre[4]) -> bool {
        const uint32_t symclk10k = static_cast<uint32_t>(rate) * 2700u;
        if (!phyActive || rate != activeRate || lanes != activeLanes) {
            uint8_t d3 = 0x02u, d0 = 0x01u, ds = (dpcd[3] & 1u) ? 0x10u : 0x00u;
            (void)auxWr(0x00600u, &d3, 1u);
            if (phyActive) {
                (void)sendDpTx(0u, 0u, activeLanes, 0u);
                IOSleep(20);
            }
            if (!sendDpTx(7u, 0u, lanes, 0u)) return false;
            if (!sendDpTx(1u, 0u, lanes, symclk10k)) return false;
            if (haveB1 && !(rd((b1 + reg::kSymClkEnable[phy]) * 4u) & 1u)) return false;
            upd(digBeCntl, 7u << 28, static_cast<uint32_t>(link.hpdSel) << 28);
            upd(digBeCntl, 0x7fu << 8, 1u << (8u + link.fe));
            upd(digBeCntl, 0xfu << 16, 0u);
            upd(digBeEnCntl, 1u, 1u);
            upd(dpConfig, 3u, static_cast<uint32_t>(lanes - 1u));
            upd(dpScram, 1u << 4, 1u << 4);
            (void)auxWr(0x00600u, &d0, 1u);
            IOSleep(10);
            uint8_t tps0 = 0u;
            (void)auxWr(0x00102u, &tps0, 1u);
            (void)auxWr(0x00107u, &ds, 1u);
            phyActive = true;
            activeRate = rate;
            activeLanes = lanes;
        }
        for (uint8_t i = 0; i < lanes; i++) {
            (void)sendDpTx(11u, dpt::encodeLaneDrive(swing[i], pre[i]), lanes, symclk10k);
        }
        return true;
    };

    const auto setPat = [&](uint8_t dpcdTps) {
        if (dpcdTps == dpt::kTpsDisable) {
            upd(dpLinkCntl, bit::kDpLinkTrained, bit::kDpLinkTrained);
            return;
        }
        uint32_t hwPat = dpt::kHwPatTps1;
        if (dpcdTps == dpt::kTps2) hwPat = dpt::kHwPatTps2;
        else if (dpcdTps == dpt::kTps3) hwPat = dpt::kHwPatTps3;
        else if (dpcdTps == dpt::kTps4) hwPat = dpt::kHwPatTps4;
        upd(dpPatSel, 3u, hwPat);
        upd(dpLinkCntl, bit::kDpLinkTrained, 0u);
        upd(dpDphyCntl, 1u << 16, 0u);
    };

    const auto delayUs = [&](uint32_t us) {
        if (us >= 1000u) IOSleep((us + 999u) / 1000u);
        else IODelay(us);
    };

    bool ok = false;
    for (int attempt = 0; attempt < 2; attempt++) {
        dpt::TrainResult tr = dpt::trainLink(caps, reqRate, reqLanes, auxRd, auxWr, setPhy, setPat, delayUs);
        bool trainedBit = false;
        bool sinkOk = false;
        if (tr.ok) {
            if (!(rd(dpLinkCntl) & bit::kDpLinkTrained)) {
                upd(dpLinkCntl, bit::kDpLinkTrained, bit::kDpLinkTrained);
                IODelay(20);
            }
            trainedBit = (rd(dpLinkCntl) & bit::kDpLinkTrained) != 0u;
            uint8_t st[3] {};
            sinkOk = dpcdRead(link.dp.aux, 0x202u, st, 3u) && dpt::lanesChannelEqualized(st, tr.trainedLanes);
        }
        if (tr.ok && trainedBit && sinkOk) {
            link.dp.rate = tr.trainedRate;
            link.dp.lanes = tr.trainedLanes;
            ok = true;
            break;
        }
        if (attempt == 0) {
            (void)sendDpTx(0u, 0u, activeLanes ? activeLanes : reqLanes, 0u);
            IOSleep(50);
            phyActive = false;
        }
    }
    return ok;
}

IOReturn RedNaviProbe::dcn321DpmsSet(uint32_t head, bool wantAwake) {
    namespace reg = rn_navi33::modeset::reg;
    namespace bit = rn_navi33::modeset::bit;
    namespace dpms = rn_navi33::dcn_dpms;
    namespace dpt = rn_navi33::dp_train;

    if (head >= 2u || !modeLock || asic != &kRNAsicNavi33 || !inheritPipe) return kIOReturnUnsupported;
    uint32_t b1 = 0, b2 = 0;
    if (!ipBase(kRNHwIdDmu, &b2, 2)) return kIOReturnNotReady;
    const bool haveB1 = ipBase(kRNHwIdDmu, &b1, 1);

    const auto R1 = [&](uint32_t r) { return rd((b1 + r) * 4u); };
    const auto W1 = [&](uint32_t r, uint32_t v) { wr((b1 + r) * 4u, v); };
    const auto R2 = [&](uint32_t r) { return rd((b2 + r) * 4u); };
    const auto W2 = [&](uint32_t r, uint32_t v) { wr((b2 + r) * 4u, v); };
    const auto waitR2 = [&](uint32_t r, uint32_t mask, uint32_t expect, uint32_t ms) -> bool {
        for (uint32_t i = 0; i < ms; i++) {
            if ((R2(r) & mask) == expect) return true;
            IOSleep(1);
        }
        return (R2(r) & mask) == expect;
    };

    IOLockLock(modeLock);

    const bool live = (head == 0u) ? (pipeReady || fbReady) : dcn321Pipe1Active;
    const bool isDp = (head == 0u) && dcn321Link.valid &&
                      (dcn321Link.type == rn_navi33::modeset::LinkType::DisplayPort);
    const bool dmubOk = dcn321DmubUp || dcn321AttachDmub(b2);

    dpms::Policy pol {};
    pol.optIn = navi33DpmsEnabled;
    pol.hasLivePipe = live;
    pol.canControlLink = dmubOk;
    pol.isDisplayPort = isDp;

    dpms::Controller &ctrl = dpmsCtrl[head];
    const dpms::Plan plan = ctrl.planTransition(wantAwake, pol);
    if (plan.action == dpms::Action::NoOp) {
        if (wantAwake && !ctrl.isAsleep()) pmState.setHeadAwake(head, true);
        IOLockUnlock(modeLock);
        return kIOReturnSuccess;
    }

    const uint32_t hubpReg    = (head == 0u) ? reg::kHubp0Cntl : (reg::kHubp0Cntl + 0x0dcu);
    const uint32_t otgReg     = (head == 0u) ? reg::kOtg0Control : (reg::kOtg0Control + 0x080u);
    const uint32_t optcReg    = (head == 0u) ? reg::kOptcInputGlobalControl : 0x1adau;
    const uint32_t vtgReg     = (head == 0u) ? reg::kVtg0Control : 0x052fu;
    const uint32_t otgLockReg = (head == 0u) ? 0x1b8au : 0x1c0au;
    const uint32_t flipCtlReg = (head == 0u) ? reg::kHubpreqFlipControl : (reg::kHubpreqFlipControl + 0x0dcu);
    const uint32_t surfHiReg  = (head == 0u) ? reg::kHubpreqSurfaceHigh : (reg::kHubpreqSurfaceHigh + 0x0dcu);
    const uint32_t surfLoReg  = (head == 0u) ? reg::kHubpreqSurfaceLow : (reg::kHubpreqSurfaceLow + 0x0dcu);
    bool ok = true;

    if (!wantAwake) {
        pmState.setHeadAwake(head, false);

        if (head == 0u) {
            for (auto &f : staged) f = {};
            showPending = 0; stagedExpiries = 0; stagedQuarantine = false;
        } else {
            for (auto &f : p1Staged) f = {};
            p1ShowPending = 0; p1StagedExpiries = 0; p1StagedQuarantine = false;
        }

        const bool hadSaved = ctrl.savedValid;
        ctrl.savedHubpCntl = R2(hubpReg) & bit::kHubpConfigMask;
        ctrl.savedOtgCntl = R2(otgReg) & bit::kOtgConfigMask;
        ctrl.savedVtgCntl = R2(vtgReg);
        ctrl.savedValid = true;

        W2(hubpReg, ctrl.savedHubpCntl | bit::kHubpBlankEn);
        (void)waitR2(hubpReg, bit::kHubpInBlank, bit::kHubpInBlank, 40u);

        if (plan.action == dpms::Action::SleepFull) {
            if (isDp) {
                const uint32_t feOff = static_cast<uint32_t>(dcn321Link.fe) * reg::kDigStride;
                const uint32_t dpStreamReg = reg::kDp0StreamCntl + feOff;
                const uint32_t fifoReg = reg::kDig0FifoCtrl0 + feOff;
                const uint32_t curStream = R2(dpStreamReg);
                if (!hadSaved || (curStream & bit::kDpStreamActive)) {
                    ctrl.savedDpStreamCntl = (curStream & bit::kDpStreamDisablePoint)
                        ? (curStream & bit::kDpStreamDisablePoint)
                        : bit::kDpStreamDisableAtVblank;
                }
                W2(dpStreamReg, (ctrl.savedDpStreamCntl ? ctrl.savedDpStreamCntl : bit::kDpStreamDisableAtVblank) & ~bit::kDpStreamEnable);
                (void)waitR2(dpStreamReg, bit::kDpStreamActive, 0u, 50u);

                W2(otgReg, ctrl.savedOtgCntl & ~bit::kOtgMasterEn);
                W2(vtgReg, ctrl.savedVtgCntl & ~bit::kVtgEnable);
                (void)waitR2(otgReg, bit::kOtgCurrentMasterEnState, 0u, 50u);

                W2(fifoReg, R2(fifoReg) & ~bit::kFifoEnable);

                if (dcn321Link.dp.aux < 5u) {
                    uint8_t d3 = 0x02u;
                    (void)dpcdWrite(dcn321Link.dp.aux, 0x00600u, &d3, 1u);
                }
                const uint8_t phy = dcn321Link.phyId < 5u ? dcn321Link.phyId : dcn321Link.dig;
                const uint8_t lanes = dcn321Link.dp.lanes ? dcn321Link.dp.lanes : 4u;
                uint8_t cmd[64] {};
                cmd[0] = 128; cmd[1] = 1; cmd[3] = 60;
                cmd[4] = phy;
                cmd[5] = 0u; // ATOM_TRANSMITTER_ACTION_DISABLE
                cmd[6] = 0u;
                cmd[7] = lanes;
                cmd[12] = static_cast<uint8_t>(dcn321Link.hpdSel + 1u);
                cmd[13] = static_cast<uint8_t>(1u << dcn321Link.fe);
                cmd[14] = 19u;
                cmd[15] = 0xf4u;
                (void)dcn321DmubCmd(cmd);
            } else {
                const uint8_t fe  = (head == 1u) ? dcn321Pipe1Fe  : dcn321Link.fe;
                const uint8_t phy = (head == 1u) ? dcn321Pipe1Dig : dcn321Link.phyId;
                const uint8_t hpd = (head == 1u) ? dcn321Pipe1Hpd : dcn321Link.hpdSel;
                W2(otgReg, ctrl.savedOtgCntl & ~bit::kOtgMasterEn);
                (void)waitR2(otgReg, bit::kOtgCurrentMasterEnState, 0u, 50u);
                const rn_hdmi::Link hlink {phy, fe, hpd};
                uint8_t cmd[64] {};
                rn_hdmi::transmitterCmd(cmd, hlink, false, 0u);
                (void)dcn321DmubCmd(cmd);
            }
        }

        ctrl.recordResult(plan, ok);
        IOLockUnlock(modeLock);
        publishDpmsTelemetry();
        return kIOReturnSuccess;
    }

    // --- Wake Path ---
    if (plan.action == dpms::Action::WakeFull) {
        if (isDp) {
            const uint8_t phy = dcn321Link.phyId < 5u ? dcn321Link.phyId : dcn321Link.dig;
            const uint32_t feOff = static_cast<uint32_t>(dcn321Link.fe) * reg::kDigStride;
            const uint32_t fifoReg = reg::kDig0FifoCtrl0 + feOff;
            const uint32_t dpStreamReg = reg::kDp0StreamCntl + feOff;
            const uint32_t dpSteerReg = reg::kDp0SteerFifo + feOff;
            const uint32_t activePclk = (head == 1u) ? dcn321Pipe1Mode.pclk_khz : selMode.pclk_khz;

            const bool trainOk = dcn321RetrainDpLink(b2, dcn321Link, false);
            ok = trainOk;
            bool streamOk = false;
            if (ok) {
                // 1. Re-assert DIG FE + DP framing + M/N for (dp.rate, activePclk)
                const uint32_t feVal = (head == 0u && dcn321ColdSnap.valid && dcn321ColdSnap.digFeCntl)
                    ? dcn321ColdSnap.digFeCntl
                    : (R2(reg::kDig0FeCntl + feOff) | bit::kDigSymclkFeOn | 1u);
                W2(reg::kDig0FeCntl + feOff, feVal);
                const uint32_t f1 = R2(0x2092u + feOff);
                W2(0x2092u + feOff, f1 ? f1 : 0x21c98000u);
                const uint32_t vbid = R2(0x2115u + feOff);
                W2(0x2115u + feOff, vbid ? vbid : 0x01000000u);
                const uint32_t framing = R2(0x2113u + feOff);
                W2(0x2113u + feOff, framing ? framing : 0x10102000u);
                if (activePclk) {
                    const uint32_t vidTiming = (head == 0u && dcn321ColdSnap.valid && dcn321ColdSnap.dpVidTiming)
                        ? dcn321ColdSnap.dpVidTiming : R2(reg::kDp0VidTiming + feOff);
                    const uint32_t vidM = rn_navi33::modeset::dpVideoM(dcn321Link.dp.rate, activePclk);
                    W2(reg::kDp0VidTiming + feOff, vidTiming & ~bit::kDpMnGenerate);
                    W2(reg::kDp0VidN + feOff, rn_navi33::modeset::kDpVideoN);
                    W2(reg::kDp0VidM + feOff, vidM);
                    W2(reg::kDp0VidTiming + feOff, vidTiming | bit::kDpMnGenerate);
                }

                // 2. Trigger DCCG DIO FIFO resync (DISPCLK WDIVIDER = RDIVIDER)
                if (haveB1) {
                    const uint32_t dent = R1(reg::kDentistDispclkCntl);
                    const uint32_t rdiv = (dent & bit::kDentistRdivMask) >> bit::kDentistRdivShift;
                    if (dent != 0xffffffffu && rdiv != 0u) {
                        W1(reg::kDentistDispclkCntl, (dent & ~bit::kDentistWdivMask) | rdiv);
                        IOSleep(1);
                    }
                }

                // 3. Enable VTG and OTG
                W2(vtgReg, (ctrl.savedValid ? ctrl.savedVtgCntl : R2(vtgReg)) | bit::kVtgEnable);
                const uint32_t otgBase = (ctrl.savedValid ? ctrl.savedOtgCntl : R2(otgReg)) & bit::kOtgConfigMask;
                W2(otgReg, (otgBase & ~bit::kOtgOutMuxMask) | bit::kOtgOutMuxDio | bit::kOtgMasterEn);
                (void)waitR2(otgReg, bit::kOtgCurrentMasterEnState, bit::kOtgCurrentMasterEnState, 200u);

                // 4. Exact enc32_stream_encoder_dp_unblank() (up to 2 attempts)
                const uint32_t streamCfg = (ctrl.savedDpStreamCntl & bit::kDpStreamDisablePoint)
                    ? (ctrl.savedDpStreamCntl & bit::kDpStreamDisablePoint)
                    : bit::kDpStreamDisableAtVblank;
                for (int unblankTry = 0; unblankTry < 2 && !streamOk; unblankTry++) {
                    W2(dpStreamReg, streamCfg & ~bit::kDpStreamEnable);
                    (void)waitR2(dpStreamReg, bit::kDpStreamActive, 0u, 50u);
                    const uint32_t stBase = R2(dpSteerReg) & ~(bit::kDpSteerFifoReset | bit::kDpSteerOverflowAck | bit::kDpTuOverflowAck);
                    W2(dpSteerReg, stBase | bit::kDpSteerFifoReset | bit::kDpSteerOverflowAck | bit::kDpTuOverflowAck);
                    IODelay(10);
                    W2(dpSteerReg, stBase);

                    const uint32_t curFifo = R2(fifoReg);
                    const uint32_t pixMode = (curFifo & bit::kFifoOutputPixelMode)
                        ? bit::kFifoOutputPixelMode
                        : ((head == 0u && dcn321ColdSnap.valid) ? (dcn321ColdSnap.digFifoCtrl0 & bit::kFifoOutputPixelMode) : 0u);
                    const uint32_t fBase = ((curFifo & bit::kFifoConfigMask &
                                             ~(bit::kFifoReadStartLevelMask | bit::kFifoReset | bit::kFifoOutputPixelMode | bit::kFifoEnable)) |
                                            bit::kFifoReadStartLevel7 | pixMode);
                    W2(fifoReg, fBase | bit::kFifoReset);
                    (void)waitR2(fifoReg, bit::kFifoResetDone, bit::kFifoResetDone, 10u);
                    W2(fifoReg, fBase);
                    (void)waitR2(fifoReg, bit::kFifoResetDone, 0u, 10u);
                    W2(fifoReg, fBase | bit::kFifoEnable);
                    IODelay(100);

                    W2(dpStreamReg, streamCfg | bit::kDpStreamEnable);
                    streamOk = waitR2(dpStreamReg, bit::kDpStreamActive, bit::kDpStreamActive, 100u);
                }
                IOSleep(20);
                const uint32_t stBase = R2(dpSteerReg) & ~(bit::kDpSteerFifoReset | bit::kDpSteerOverflowAck | bit::kDpTuOverflowAck);
                W2(dpSteerReg, stBase | bit::kDpSteerOverflowAck | bit::kDpTuOverflowAck);
                IODelay(10);
                W2(dpSteerReg, stBase);
                ok = ok && streamOk;
            }

            uint8_t st[4] {};
            uint32_t dpcd202 = 0u;
            if (dcn321Link.dp.aux < 5u && dpcdRead(dcn321Link.dp.aux, 0x202u, st, 4u)) {
                dpcd202 = static_cast<uint32_t>(st[0]) |
                          (static_cast<uint32_t>(st[1]) << 8) |
                          (static_cast<uint32_t>(st[2]) << 16) |
                          (static_cast<uint32_t>(st[3]) << 24);
            }
            static const char *const dn[9] = {
                "head", "train_ok", "stream_ok", "symclk", "link_cntl",
                "vid_stream", "fifo0", "steer_fifo", "dpcd_202_205",
            };
            const uint32_t dv[9] = {
                head,
                trainOk ? 1u : 0u,
                streamOk ? 1u : 0u,
                haveB1 ? R1(reg::kSymClkEnable[phy]) : 0u,
                R2(dpt::kRegDpLinkCntl + static_cast<uint32_t>(dcn321Link.dig) * reg::kDigStride),
                R2(dpStreamReg),
                R2(fifoReg),
                R2(dpSteerReg),
                dpcd202,
            };
            rnPublish(this, "dcn321-dpms-dp", dn, dv, 9);
        } else {
            const uint8_t dig = (head == 1u) ? dcn321Pipe1Dig : dcn321Link.dig;
            const uint8_t fe  = (head == 1u) ? dcn321Pipe1Fe  : dcn321Link.fe;
            const uint8_t phy = (head == 1u) ? dcn321Pipe1Dig : dcn321Link.phyId;
            const uint8_t hpd = (head == 1u) ? dcn321Pipe1Hpd : dcn321Link.hpdSel;
            const uint32_t pclk = (head == 1u) ? dcn321Pipe1Mode.pclk_khz : selMode.pclk_khz;
            const uint32_t feOff = static_cast<uint32_t>(fe) * reg::kDigStride;
            const uint32_t beOff = static_cast<uint32_t>(dig) * reg::kDigStride;
            const uint32_t beReg = reg::kDig0BeCntl + beOff;
            const uint32_t fifoReg = reg::kDig0FifoCtrl0 + feOff;
            const uint32_t feBit = 1u << (8u + fe);

            W2(otgReg, (ctrl.savedValid ? ctrl.savedOtgCntl : R2(otgReg)) | bit::kOtgMasterEn);
            (void)waitR2(otgReg, bit::kOtgCurrentMasterEnState, bit::kOtgCurrentMasterEnState, 50u);

            const rn_hdmi::Link hlink {phy, fe, hpd};
            uint8_t cmd[64] {};
            rn_hdmi::transmitterCmd(cmd, hlink, true, pclk);
            ok = dcn321DmubCmd(cmd);

            W2(beReg, R2(beReg) & ~feBit);
            W2(beReg, R2(beReg) | feBit);
            W2(fifoReg, R2(fifoReg) & ~bit::kFifoEnable);
            const uint32_t f = ((R2(fifoReg) & bit::kFifoConfigMask &
                                 ~(bit::kFifoReadStartLevelMask | bit::kFifoReset | bit::kFifoOutputPixelMode)) |
                                bit::kFifoReadStartLevel7);
            W2(fifoReg, f | bit::kFifoReset);
            (void)waitR2(fifoReg, bit::kFifoResetDone, bit::kFifoResetDone, 10u);
            W2(fifoReg, f);
            (void)waitR2(fifoReg, bit::kFifoResetDone, 0u, 10u);
            W2(fifoReg, f | bit::kFifoEnable);
        }
    }

    const uint32_t baseHubp = ctrl.savedValid ? ctrl.savedHubpCntl : R2(hubpReg);
    W2(hubpReg, (baseHubp & ~bit::kHubpBlankEn) | bit::kHubpUnderflowClear);
    if (isDp) {
        W2(otgLockReg, 0u);
        W2(flipCtlReg, R2(flipCtlReg) & ~(1u << 1));
        const uint64_t surfMc = kRNVramMcBase + ((head == 0u) ? scanoutOff(frontSurface) : pipe1SurfaceOff(p1FrontSurface));
        W2(surfHiReg, static_cast<uint32_t>((surfMc >> 32) & 0xffffu));
        W2(surfLoReg, static_cast<uint32_t>(surfMc & 0xffffffffull));
    }
    W2(optcReg, bit::kOptcUnderflowClear);
    if (plan.restoreCursor) cursorProgram(head, true);
    if (head == 0u) { showPending = 0; stagedExpiries = 0; stagedQuarantine = false; }
    else            { p1ShowPending = 0; p1StagedExpiries = 0; p1StagedQuarantine = false; }

    ctrl.recordResult(plan, ok);
    if (ok) pmState.setHeadAwake(head, true);
    IOLockUnlock(modeLock);
    publishDpmsTelemetry();
    return ok ? kIOReturnSuccess : kIOReturnIOError;
}

// --- Phase 2: Dedicated 4 MiB Cacheable WB GART Staging Buffer (S3-B6) ---

bool RedNaviProbe::ensureSdmaStageBo() {
    if (sdmaStageMd && sdmaStageDma && sdmaStageBus && sdmaStageCpu) return true;
    const uint32_t bytes = rn_pm::kVramChunkBytes;
    const uint32_t pages = bytes / 4096u;
    if (pages > kGartStagePages) return false;

    // Normal cacheable WB host memory (NO kIOMapWriteCombineCache) so CPU memcpy
    // runs at full RAM bandwidth instead of WC uncached read speed.
    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, kIODirectionInOut, bytes, 4096);
    if (!md) return false;
    if (md->prepare() != kIOReturnSuccess) { md->release(); return false; }

    IODMACommand *dma = IODMACommand::withSpecification(
        kIODMACommandOutputHost64, 64, 0, IODMACommand::kMapped, 0, 1, nullptr, 0);
    if (!dma || dma->setMemoryDescriptor(md) != kIOReturnSuccess) {
        if (dma) dma->release();
        md->complete();
        md->release();
        return false;
    }

    uint64_t *bus = static_cast<uint64_t *>(IOMalloc(sizeof(uint64_t) * pages));
    if (!bus) {
        dma->complete();
        dma->clearMemoryDescriptor();
        dma->release();
        md->complete();
        md->release();
        return false;
    }

    uint32_t n = 0;
    UInt64 off = 0;
    while (off < bytes) {
        IODMACommand::Segment64 seg {};
        UInt32 num = 1;
        if (dma->gen64IOVMSegments(&off, &seg, &num) != kIOReturnSuccess || !num || (seg.fLength & 4095ull)) {
            n = 0;
            break;
        }
        for (uint64_t s = 0; s < seg.fLength && n < pages; s += 4096ull) {
            bus[n++] = seg.fIOVMAddr + s;
        }
    }
    if (n != pages) {
        IOFree(bus, sizeof(uint64_t) * pages);
        dma->complete();
        dma->clearMemoryDescriptor();
        dma->release();
        md->complete();
        md->release();
        return false;
    }

    sdmaStageMd = md;
    sdmaStageDma = dma;
    sdmaStageBus = bus;
    sdmaStageCpu = static_cast<uint8_t *>(md->getBytesNoCopy());
    for (uint32_t p = 0; p < pages; p++) {
        rn_gart_map_page(&gpu, &gmcLive, kGartStageStart + p, sdmaStageBus[p]);
    }
    rn_gart_flush(&gpu);
    return true;
}

void RedNaviProbe::freeSdmaStageBo() {
    if (sdmaStageBus) {
        IOFree(sdmaStageBus, sizeof(uint64_t) * kGartStagePages);
        sdmaStageBus = nullptr;
    }
    if (sdmaStageDma) {
        sdmaStageDma->complete();
        sdmaStageDma->clearMemoryDescriptor();
        sdmaStageDma->release();
        sdmaStageDma = nullptr;
    }
    if (sdmaStageMd) {
        sdmaStageMd->complete();
        sdmaStageMd->release();
        sdmaStageMd = nullptr;
    }
    sdmaStageCpu = nullptr;
}

struct RNSdmaSuspendCb {
    RedNaviProbe *me {nullptr};
    int32_t lastSdmaRc {0};
    uint64_t lastFailOff {0};
    uint32_t lastFailBytes {0};

    void *allocHost(uint64_t bytes, uint8_t **outCpu) {
        if (!bytes || bytes > rn_pm::kVramChunkBytes) return nullptr;
        IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, kIODirectionInOut, static_cast<vm_size_t>(bytes), 4096);
        if (!md) return nullptr;
        if (md->prepare() != kIOReturnSuccess) { md->release(); return nullptr; }
        *outCpu = static_cast<uint8_t *>(md->getBytesNoCopy());
        if (!*outCpu) { md->complete(); md->release(); return nullptr; }
        return md;
    }

    void freeHost(void *handle) {
        if (!handle) return;
        IOBufferMemoryDescriptor *md = static_cast<IOBufferMemoryDescriptor *>(handle);
        md->complete();
        md->release();
    }

    uint8_t *stageCpu() const { return me ? me->sdmaStageCpu : nullptr; }

    bool copyVramToStage(uint64_t vramOff, uint32_t bytes) {
        if (!me || !me->sdmaStageCpu || !bytes || bytes > rn_pm::kVramChunkBytes) return false;
        const int rc = rn_sdma0_copy_linear(&me->gpu, kRNVramMcBase, 0x0C0B0000ull,
                                            kRNVramMcBase + vramOff, kSdmaStageGartVa, bytes);
        if (rc != 0) {
            lastSdmaRc = rc;
            lastFailOff = vramOff;
            lastFailBytes = bytes;
            return false;
        }
        __sync_synchronize();
        return true;
    }

    bool copyStageToVram(uint64_t vramOff, uint32_t bytes) {
        if (!me || !me->sdmaStageCpu || !bytes || bytes > rn_pm::kVramChunkBytes) return false;
        __sync_synchronize();
        const int rc = rn_sdma0_copy_linear(&me->gpu, kRNVramMcBase, 0x0C0B0000ull,
                                            kSdmaStageGartVa, kRNVramMcBase + vramOff, bytes);
        if (rc != 0) {
            lastSdmaRc = rc;
            lastFailOff = vramOff;
            lastFailBytes = bytes;
            return false;
        }
        return true;
    }
};

// --- Phase 2: Boot/Modeset-Captured DCN 3.2.1 Cold Snapshot & Cold Restore ---

void RedNaviProbe::dcn321CaptureColdSnapshot() {
    namespace reg = rn_navi33::modeset::reg;
    uint32_t b1 = 0, b2 = 0, b3 = 0;
    if (!ipBase(kRNHwIdDmu, &b1, 1) || !ipBase(kRNHwIdDmu, &b2, 2) || !ipBase(kRNHwIdDmu, &b3, 3)) return;
    const auto R1 = [&](uint32_t r) { return rd((b1 + r) * 4u); };
    const auto R2 = [&](uint32_t r) { return rd((b2 + r) * 4u); };
    const auto R3 = [&](uint32_t r) { return rd((b3 + r) * 4u); };

    Dcn321ColdSnapshot &s = dcn321ColdSnap;
    s = {};
    s.dccgDentist = R1(reg::kDentistDispclkCntl);
    s.dccgOtgPixRateDiv = R1(reg::kOtgPixelRateDiv);
    s.dccgOtg0PixRateCntl = R1(reg::kOtg0PixelRateCntl);
    s.dccgOtg0PhyClkSel = R1(0x0083u);
    s.dccg0084 = R1(0x0084u);
    s.dccgDppDtoCtrl = R1(0x0099u);
    s.dccgDppClkEn = R1(0x00b6u);
    s.dccgDpDto0Phase = R1(reg::kDpDto0Phase);
    s.dccgDpDto0Mod = R1(reg::kDpDto0Modulo);
    for (uint32_t i = 0; i < 5u; i++) s.dccgSymClk[i] = R1(reg::kSymClkEnable[i]);

    for (uint32_t i = 0; i < 12u; i++) s.hubbubVals[i] = R2(Dcn321ColdSnapshot::kHubbubRegs[i]);
    for (uint32_t i = 0; i < 36u; i++) s.hubbubWm[i] = R2(0x04feu + i);
    s.hubbubWmChangeCntl = R2(0x0522u);
    s.hubbubGlobalTimerCntl = R2(0x0525u);
    for (uint32_t i = 0; i < 5u; i++) s.hpdCntl[i] = R2(0x1f16u + i * 8u);
    for (uint32_t i = 0; i < 12u; i++) s.mpcc0Vals[i] = R3(Dcn321ColdSnapshot::kMpcc0Regs[i]);
    for (uint32_t i = 0; i < 17u; i++) s.mpcOut0Vals[i] = R3(Dcn321ColdSnapshot::kMpcOut0Regs[i]);
    for (uint32_t i = 0; i < 9u; i++) s.opp0Vals[i] = R2(Dcn321ColdSnapshot::kOpp0Regs[i]);
    for (uint32_t i = 0; i < 29u; i++) s.dpp0Vals[i] = R2(Dcn321ColdSnapshot::kDppCopyRegs[i]);

    s.dsclSclMode = R2(0x0cfbu);
    s.dsclRecout = R2(reg::kDsclRecoutSize);
    s.dsclMpc = R2(reg::kDsclMpcSize);
    s.dsclLbCtrl = R2(reg::kDsclLbMemoryCtrl);

    s.hubp0ClkCntl = R2(0x05f4u);
    s.hubp0Cntl = R2(reg::kHubp0Cntl);
    s.hubp0SurfCfg = R2(0x05e5u);
    s.hubp0AddrCfg = R2(0x05e6u);
    s.hubp0TilingCfg = R2(0x05e7u);
    s.hubp0PriVpStart = R2(0x05e9u);
    s.hubp0PriVpStartC = R2(0x05ebu);
    s.hubp0SecVpStart = R2(0x05edu);
    s.hubp0SecVpStartC = R2(0x05efu);
    s.hubp0PriVpDimC = R2(0x05ecu);
    s.hubp0SecVpDimC = R2(0x05f0u);
    s.hubp0ReqSize = R2(0x05f1u);
    s.hubp0ReqSizeC = R2(0x05f2u);
    s.hubp0ReqSizeMisc = R2(0x05f6u);
    s.hubp0FlipCntl0 = R2(0x061au);
    s.hubp0FlipCntl1 = R2(0x061bu);
    s.hubp0FlipCntl2 = R2(0x061cu);
    s.hubp0628 = R2(0x0628u);
    s.hubp062d = R2(0x062du);
    s.hubp062f = R2(0x062fu);
    for (uint32_t i = 0; i < 8u; i++) s.hubp0ExtraVals[i] = R2(Dcn321ColdSnapshot::kHubp0ExtraRegs[i]);
    s.hubp0SurfLo = R2(reg::kHubpreqSurfaceLow);
    s.hubp0SurfHi = R2(reg::kHubpreqSurfaceHigh);
    s.hubp0Pitch = R2(reg::kHubpreqPitch);
    s.hubp0PriVp = R2(reg::kHubpPriViewportDim);
    s.hubp0SecVp = R2(reg::kHubpSecViewportDim);
    s.hubp0DstDim = R2(reg::kHubpreqDstDimensions);
    s.hubp0DstScaler = R2(reg::kHubpreqDstAfterScaler);
    s.hubp0TtuQosWm = R2(reg::kHubpreqTtuQosWm);
    s.hubp0GlobalTtu = R2(reg::kHubpreqGlobalTtuCntl);
    s.hubp0Ttu0 = R2(reg::kHubpreqTtuCntl0);
    s.hubp0Ttu1 = R2(reg::kHubpreqTtuCntl1);
    s.hubp0BlankOff0 = R2(reg::kHubpreqBlankOffset0);
    s.hubp0BlankOff1 = R2(reg::kHubpreqBlankOffset1);
    s.hubp0Vblank1 = R2(reg::kHubpreqVblankParams1);
    s.hubp0Vblank3 = R2(reg::kHubpreqVblankParams3);
    s.hubp0Nom1 = R2(reg::kHubpreqNomParams1);
    s.hubp0Nom5 = R2(reg::kHubpreqNomParams5);
    s.hubp0PerLineDelPre = R2(reg::kHubpreqPerLineDelPre);
    s.hubp0PerLineDel = R2(reg::kHubpreqPerLineDel);
    s.hubp0RefToPix = R2(reg::kHubpreqRefFreqToPix);

    s.optcGlobal = R2(reg::kOptcInputGlobalControl);
    s.optcMux0 = R2(0x1acbu);
    s.optcMux1 = R2(0x1accu);
    s.optc0ClockCntl = R2(0x1acfu);
    s.optcGlobalClkCntl = R2(0x1e2cu);
    s.odm0WidthCntl = R2(0x1aceu);
    s.odm0MemConfig = R2(0x1ad0u);
    s.otg0ClockCntl = R2(reg::kOtg0ClockControl);
    s.otg0DoubleBuf = R2(0x1b5bu);
    s.otg0HTimingCntl = R2(0x1b2eu);
    s.otg0VStartup = R2(reg::kOtg0VStartup);
    s.otg0VUpdate = R2(reg::kOtg0VUpdate);
    s.otg0VReady = R2(reg::kOtg0VReady);
    s.otg0VTotalMin = R2(0x1b30u);
    s.otg0VTotalMax = R2(0x1b31u);
    s.otg0VTotalCntl = R2(0x1b33u);
    s.otg0MasterUpdateMode = R2(0x1b84u);
    s.otg0MasterUpdateLock = R2(0x1b8au);

    s.otg0HTotal = R2(reg::kOtg0HTotal);
    s.otg0HBlank = R2(reg::kOtg0HBlankStartEnd);
    s.otg0HSync = R2(reg::kOtg0HSyncA);
    s.otg0HSyncCntl = R2(reg::kOtg0HSyncACntl);
    s.otg0VTotal = R2(reg::kOtg0VTotal);
    s.otg0VBlank = R2(reg::kOtg0VBlankStartEnd);
    s.otg0VSync = R2(reg::kOtg0VSyncA);
    s.otg0VSyncCntl = R2(reg::kOtg0VSyncACntl);
    s.otg0Cntl = R2(reg::kOtg0Control);
    s.vtg0Cntl = R2(reg::kVtg0Control);

    // S3-B5: DPn_DP_LINK_CNTL / DP_CONFIG live at digOff; stream registers live at feOff.
    const uint32_t digOff = static_cast<uint32_t>(dcn321Link.dig) * reg::kDigStride;
    const uint32_t feOff = static_cast<uint32_t>(dcn321Link.fe) * reg::kDigStride;
    s.digBeCntl = R2(reg::kDig0BeCntl + digOff);
    s.digBeEn = R2(reg::kDig0BeEnCntl + digOff);
    s.digFeCntl = R2(reg::kDig0FeCntl + feOff);
    s.digFifoCtrl0 = R2(reg::kDig0FifoCtrl0 + feOff);
    s.digFifoCtrl1 = R2(0x2092u + feOff);
    if (dcn321Link.type == rn_navi33::modeset::LinkType::DisplayPort) {
        s.isDp = true;
        s.dpLinkCntl = R2(reg::kDp0LinkCntl + digOff);
        s.dpConfig = R2(reg::kDp0Config + digOff);
        s.dpPixFmt = R2(reg::kDp0PixelFormat + feOff);
        s.dpMsaColor = R2(reg::kDp0MsaColorimetry + feOff);
        s.dpStreamCntl = R2(reg::kDp0StreamCntl + feOff);
        s.dpMsaMisc = R2(reg::kDp0MsaMisc + feOff);
        s.dpVidTiming = R2(reg::kDp0VidTiming + feOff);
        s.dpVidN = R2(reg::kDp0VidN + feOff);
        s.dpVidM = R2(reg::kDp0VidM + feOff);
        s.dpVidMsaVbid = R2(0x2115u + feOff);
        s.dpLinkFramingCntl = R2(0x2113u + feOff);
        for (uint32_t i = 0; i < 4u; i++) s.dpMsaTiming[i] = R2(reg::kDp0MsaTiming + feOff + i);
    }
    s.valid = true;
}

bool RedNaviProbe::dcn321RestoreColdDualHead() {
    namespace reg = rn_navi33::modeset::reg;
    namespace bit = rn_navi33::modeset::bit;
    if (!dcn321ColdSnap.valid) return false;

    uint32_t b1 = 0, b2 = 0, b3 = 0;
    if (!ipBase(kRNHwIdDmu, &b1, 1) || !ipBase(kRNHwIdDmu, &b2, 2) || !ipBase(kRNHwIdDmu, &b3, 3)) return false;
    const auto R1 = [&](uint32_t r) { return rd((b1 + r) * 4u); };
    const auto R2 = [&](uint32_t r) { return rd((b2 + r) * 4u); };
    const auto R3 = [&](uint32_t r) { return rd((b3 + r) * 4u); };
    const auto W1 = [&](uint32_t r, uint32_t v) { wr((b1 + r) * 4u, v); };
    const auto W2 = [&](uint32_t r, uint32_t v) { wr((b2 + r) * 4u, v); };
    const auto W3 = [&](uint32_t r, uint32_t v) { wr((b3 + r) * 4u, v); };
    const auto waitR2 = [&](uint32_t r, uint32_t mask, uint32_t expect, uint32_t ms) -> bool {
        for (uint32_t i = 0; i < ms; i++) {
            if ((R2(r) & mask) == expect) return true;
            IOSleep(1);
        }
        return (R2(r) & mask) == expect;
    };

    uint32_t lastStep = 0u, deadAt = 0u;
    uint32_t dom0Pre = 0u, dom0Post = 0u, dom1Pre = 0u, dom1Post = 0u;
    uint32_t dentPre = 0u, dentPost = 0u, dmubScr0 = 0u;
    uint32_t auxOk = 0u, trainOk = 0u, symclkE = 0u;
    uint32_t otg0Fc0 = 0u, otg0Fc1 = 0u, p1Ok = 0u;
    bool ok = false, p0Ok = false, p1Ret = false;
    bool modeHeld = false;

    auto dcnAlive = [&](uint32_t step) -> bool {
        lastStep = step;
        const uint32_t d0 = R2(0x0081u);
        const uint32_t scr = R2(reg::kDmubScratch0);
        if (d0 == 0xffffffffu || scr == 0xffffffffu) {
            if (!deadAt) deadAt = step;
            IOLog("RedNavi: S3 DCN DEAD at step %u (dom0=0x%x dmub_scr0=0x%x)\n", step, d0, scr);
            return false;
        }
        return true;
    };

    auto publishExit = [&]() {
        if (modeHeld) { IOLockUnlock(modeLock); modeHeld = false; }
        dmubScr0 = R2(reg::kDmubScratch0);
        {
            static const char *const sn[15] = {
                "last_step", "dead_at",
                "dom0_pre", "dom0_post", "dom1_pre", "dom1_post",
                "dent_pre", "dent_post", "dmub_scr0",
                "aux_ok", "train_ok", "symclk_e",
                "otg0_fc0", "otg0_fc1", "p1_ok",
            };
            const uint32_t sv[15] = {
                lastStep, deadAt,
                dom0Pre, dom0Post, dom1Pre, dom1Post,
                dentPre, dentPost, dmubScr0,
                auxOk, trainOk, symclkE,
                otg0Fc0, otg0Fc1, p1Ok,
            };
            rnPublish(this, "s3-dcn-steps", sn, sv, 15);
        }
        {
            static const char *const dn[6] = {"ok", "p0_ret", "p1_ret", "dmub_ok", "otg0_fc0", "otg0_fc1"};
            const uint32_t dv[6] = {
                static_cast<uint32_t>(ok), static_cast<uint32_t>(p0Ok), static_cast<uint32_t>(p1Ret),
                static_cast<uint32_t>(dcn321DmubUp), otg0Fc0, otg0Fc1,
            };
            rnPublish(this, "s3-dcn-restore", dn, dv, 6);
        }
        publishDpmsTelemetry();
    };

    const Dcn321ColdSnapshot &s = dcn321ColdSnap;

    // Step 1: Pre-DMUB DCN VM/SDPIF (0x46f, 0x470, 0x475, 0x476, 0x477)
    if (!dcnAlive(1u)) { publishExit(); return false; }
    for (uint32_t i = 0; i < 5u; i++) W2(Dcn321ColdSnapshot::kHubbubRegs[i], s.hubbubVals[i]);

    // Step 2: Cold PSP-loaded DMCUB using fw/navi33/dmub_fw.h
    dcn321DmubUp = false;
    dmubUp = false;
    if (fw && fw->dmub_signed && fw->dmub_inst) {
        // S3-B1: Place DMCUB block in the reserved 256 MiB gap between devTop and PSP TMR
        // (16 MiB above devPool top, >238 MiB below PSP TMR - zero overlap with devPool/visPool/vmTables!).
        const uint64_t tmrBase = (board && board->psp_tmr_mb)
            ? (static_cast<uint64_t>(board->psp_tmr_mb) << 20)
            : ((static_cast<uint64_t>(vramMbytes) << 20) - 0x20000000ull);
        const uint64_t devTop = tmrBase - 0x10000000ull;
        const uint64_t safeDmubOff = devTop + 0x01000000ull;
        const int drc = loadDmcubOnce(true, safeDmubOff);
        if (drc == 0 && dmubUp) {
            dcn321DmubUp = true;
            dcn321DmubDmu = dmubDmu;
            dcn321DmubMailbox = dmubMailbox;
            dcn321DmubRbSize = kRNDmubRbSize;
        }
    }
    if (!dcn321DmubUp) (void)dcn321AttachDmub(b2);
    if (!dcnAlive(2u)) { publishExit(); return false; }

    IOLockLock(modeLock);
    modeHeld = true;

    // Step 3: Power-ungate DOMAIN0 (0x0080/0x0081) and DOMAIN1 (0x0082/0x0083), 50 ms wait
    dom0Pre = R2(0x0081u);
    dom1Pre = R2(0x0083u);
    {
        const uint32_t origIpReq = R2(0x0095u) & 1u;
        if (!origIpReq) W2(0x0095u, 1u);
        if ((dom0Pre & 0xC0000000u) != 0u) {
            W2(0x0080u, 0x1u);
            (void)waitR2(0x0081u, 0xC0000000u, 0u, 50u);
        }
        if ((dom1Pre & 0xC0000000u) != 0u) {
            W2(0x0082u, 0x1u);
            (void)waitR2(0x0083u, 0xC0000000u, 0u, 50u);
        }
        if (!origIpReq) W2(0x0095u, 0u);
    }
    dom0Post = R2(0x0081u);
    dom1Post = R2(0x0083u);
    if ((dom0Post & 0xC0000000u) != 0u || !dcnAlive(3u)) { publishExit(); return false; }

    // Step 4: DCCG clocks ONLY (NEVER write kSymClkEnable[0..4] - DMCUB owns them!)
    dentPre = R1(reg::kDentistDispclkCntl);
    W1(reg::kDentistDispclkCntl, s.dccgDentist);
    for (uint32_t ms = 0; ms < 50u; ms++) {
        if ((R1(reg::kDentistDispclkCntl) & 0x00180000u) == 0x00180000u) break;
        IOSleep(1);
    }
    dentPost = R1(reg::kDentistDispclkCntl);
    // A-3: program DP_DTO0 Modulo/Phase BEFORE enabling OTG0_PIXEL_RATE_CNTL,
    // then trigger dccg32_trigger_dio_fifo_resync() (WDIVIDER = RDIVIDER).
    W1(reg::kDpDto0Modulo, s.dccgDpDto0Mod);
    W1(reg::kDpDto0Phase, s.dccgDpDto0Phase);
    W1(reg::kOtgPixelRateDiv, s.dccgOtgPixRateDiv);
    W1(reg::kOtg0PixelRateCntl, s.dccgOtg0PixRateCntl);
    W1(0x0083u, s.dccgOtg0PhyClkSel);
    W1(0x0084u, s.dccg0084);
    W1(0x0099u, s.dccgDppDtoCtrl ? s.dccgDppDtoCtrl : 0x00ff00ffu);
    W1(0x00b6u, s.dccgDppClkEn | 1u);
    {
        const uint32_t dentNow = R1(reg::kDentistDispclkCntl);
        const uint32_t rdiv = (dentNow & bit::kDentistRdivMask) >> bit::kDentistRdivShift;
        if (dentNow != 0xffffffffu && rdiv != 0u) {
            W1(reg::kDentistDispclkCntl, (dentNow & ~bit::kDentistWdivMask) | rdiv);
            IOSleep(1);
        }
    }
    if (!dcnAlive(4u)) { publishExit(); return false; }

    // Step 5: DCHUBBUB CRB/DET/ARB + HPD0..4 controls
    W2(0x04bau, s.hubbubVals[5]); // COMPBUF_CTRL
    (void)waitR2(0x04bau, 0x80000000u, 0u, 10u);
    for (uint32_t i = 6u; i < 12u; i++) {
        uint32_t v = s.hubbubVals[i];
        // Bug 1: when UCLK is pinned, force ALLOW_PSTATE (0x30) on DCHUBBUB_ARB_DRAM_STATE_CNTL (0x04fc)
        // so SMU13 TransferTableSmu2Dram does not stall waiting on both unaligned pipes.
        if (i == 10u && (uclkLocked || uclkTopMhz != 0u)) {
            v |= (bit::kDchubbubAllowPstateForceVal | bit::kDchubbubAllowPstateForceEn);
        }
        W2(Dcn321ColdSnapshot::kHubbubRegs[i], v);
    }
    for (uint32_t i = 0; i < 36u; i++) W2(0x04feu + i, s.hubbubWm[i]);
    W2(0x0525u, s.hubbubGlobalTimerCntl ? s.hubbubGlobalTimerCntl : 0x00001002u);
    W2(0x0522u, 0u);
    W2(0x0522u, 1u);
    IODelay(10);
    W2(0x0522u, 0u);
    for (uint32_t i = 0; i < 5u; i++) W2(0x1f16u + i * 8u, s.hpdCntl[i]);
    if (!dcnAlive(5u)) { publishExit(); return false; }

    // Step 6: Pipe 0 internal blocks (ZERO DIG4/DP4 writes before PHY/SYMCLKE is live!)
    W2(0x1e2cu, s.optcGlobalClkCntl ? s.optcGlobalClkCntl : 0x00000002u); // OPTC_CLOCK_CONTROL
    W2(0x188cu, s.opp0Vals[8] | 1u);
    (void)waitR2(0x188cu, 2u, 2u, 10u);
    W2(0x1acfu, s.optc0ClockCntl | 3u);
    (void)waitR2(0x1acfu, 4u, 4u, 10u);
    W2(reg::kOtg0ClockControl, s.otg0ClockCntl | 3u);
    (void)waitR2(reg::kOtg0ClockControl, 0x100u, 0x100u, 20u);
    // HUBP0_CLK_CNTL MUST be enabled before writing DPP0/DSCL0.
    W2(0x05f4u, s.hubp0ClkCntl | 1u);

    for (uint32_t i = 0; i < 12u; i++) W3(Dcn321ColdSnapshot::kMpcc0Regs[i], s.mpcc0Vals[i]);
    for (uint32_t i = 0; i < 17u; i++) W3(Dcn321ColdSnapshot::kMpcOut0Regs[i], s.mpcOut0Vals[i]);
    for (uint32_t i = 0; i < 8u; i++) W2(Dcn321ColdSnapshot::kOpp0Regs[i], s.opp0Vals[i]);
    W2(0x1854u, 0u); // A-4: force DPG0_DPG_CONTROL off (never show solid test pattern)
    for (uint32_t i = 0; i < 29u; i++) W2(Dcn321ColdSnapshot::kDppCopyRegs[i], s.dpp0Vals[i]);

    // Bug 2: force CNVC0/CM0 bypass controls to 0 and DSCL0 to clean 1:1 bypass
    W2(0x0cdfu, 0u);
    W2(0x0cecu, 0u);
    W2(0x0d14u, 0u);
    W2(0x0d20u, 0u);
    W2(0x0d21u, 0u);
    W2(0x0d2eu, 0u);
    W2(0x0d3du, 0u);

    W2(0x0cfbu, 0u); // DSCL0_SCL_MODE = bypass
    W2(0x0cfcu, 0u);
    W2(0x0cfdu, 0u);
    W2(0x0d00u, 0u);
    W2(0x0d01u, 0x01000000u);
    W2(0x0d03u, 0x01000000u);
    W2(0x0d04u, 0u);
    W2(0x0d05u, 0x01000000u);
    W2(0x0d06u, 0x01000000u);
    W2(0x0d08u, 0x01000000u);
    W2(0x0d09u, 0x01000000u);
    W2(0x0d0au, 0x3c000000u);
    W2(0x0d11u, 0u);
    W2(reg::kDsclRecoutSize, s.dsclRecout);
    W2(reg::kDsclMpcSize, s.dsclMpc);
    W2(reg::kDsclLbMemoryCtrl, s.dsclLbCtrl);
    W2(reg::kDsclLbMemoryCtrl, s.dsclLbCtrl);

    // P0-IOPM-3: restore HUBP0 surface base (blanked) to current frontSurface
    const uint64_t p0Mc = kRNVramMcBase + scanoutOff(frontSurface);
    W2(reg::kHubp0Cntl, s.hubp0Cntl | bit::kHubpBlankEn);
    W2(0x05e5u, s.hubp0SurfCfg);
    W2(0x05e6u, s.hubp0AddrCfg);
    W2(0x05e7u, s.hubp0TilingCfg);
    W2(0x05e9u, s.hubp0PriVpStart);
    W2(0x05ebu, s.hubp0PriVpStartC);
    W2(0x05edu, s.hubp0SecVpStart);
    W2(0x05efu, s.hubp0SecVpStartC);
    W2(reg::kHubpPriViewportDim, s.hubp0PriVp);
    W2(0x05ecu, s.hubp0PriVpDimC);
    W2(reg::kHubpSecViewportDim, s.hubp0SecVp);
    W2(0x05f0u, s.hubp0SecVpDimC);
    W2(0x05f1u, s.hubp0ReqSize);
    W2(0x05f2u, s.hubp0ReqSizeC);
    W2(0x05f6u, s.hubp0ReqSizeMisc);
    W2(reg::kHubpreqPitch, s.hubp0Pitch);
    W2(0x061au, s.hubp0FlipCntl0);
    W2(0x061bu, s.hubp0FlipCntl1 & ~(1u << 1)); // A-4: strip stale SURFACE_FLIP_PENDING
    W2(0x061cu, s.hubp0FlipCntl2);
    W2(reg::kHubpreqSurfaceHigh, static_cast<uint32_t>((p0Mc >> 32) & 0xffffu));
    W2(reg::kHubpreqSurfaceLow, static_cast<uint32_t>(p0Mc & 0xffffffffull));
    W2(0x0628u, s.hubp0628);
    W2(0x062du, s.hubp062d);
    W2(0x062fu, s.hubp062f);
    for (uint32_t i = 0; i < 8u; i++) W2(Dcn321ColdSnapshot::kHubp0ExtraRegs[i], s.hubp0ExtraVals[i]);
    W2(0x0633u, 0x80000000u); // HUBPREQ0_DCN_DMDATA_VM_CNTL
    W2(reg::kHubpreqDstDimensions, s.hubp0DstDim);
    W2(reg::kHubpreqDstAfterScaler, s.hubp0DstScaler);
    W2(reg::kHubpreqTtuQosWm, s.hubp0TtuQosWm);
    W2(reg::kHubpreqGlobalTtuCntl, s.hubp0GlobalTtu);
    W2(reg::kHubpreqTtuCntl0, s.hubp0Ttu0);
    W2(reg::kHubpreqTtuCntl1, s.hubp0Ttu1);
    W2(reg::kHubpreqBlankOffset0, s.hubp0BlankOff0);
    W2(reg::kHubpreqBlankOffset1, s.hubp0BlankOff1);
    W2(reg::kHubpreqVblankParams1, s.hubp0Vblank1);
    W2(reg::kHubpreqVblankParams3, s.hubp0Vblank3);
    W2(reg::kHubpreqNomParams1, s.hubp0Nom1);
    W2(reg::kHubpreqNomParams5, s.hubp0Nom5);
    W2(reg::kHubpreqPerLineDelPre, s.hubp0PerLineDelPre);
    W2(reg::kHubpreqPerLineDel, s.hubp0PerLineDel);
    W2(reg::kHubpreqRefFreqToPix, s.hubp0RefToPix);

    W2(reg::kOptcInputGlobalControl, s.optcGlobal);
    W2(0x1acbu, s.optcMux0);
    W2(0x1accu, s.optcMux1);
    W2(0x1aceu, s.odm0WidthCntl);
    W2(0x1ad0u, s.odm0MemConfig);
    W2(0x1b5bu, s.otg0DoubleBuf ? s.otg0DoubleBuf : 0x02000000u);
    W2(reg::kOtg0HTotal, s.otg0HTotal);
    W2(reg::kOtg0HBlankStartEnd, s.otg0HBlank);
    W2(reg::kOtg0HSyncA, s.otg0HSync);
    W2(reg::kOtg0HSyncACntl, s.otg0HSyncCntl);
    W2(0x1b2eu, s.otg0HTimingCntl);
    W2(reg::kOtg0VTotal, s.otg0VTotal);
    W2(0x1b30u, s.otg0VTotalMin);
    W2(0x1b31u, s.otg0VTotalMax);
    W2(0x1b33u, s.otg0VTotalCntl);
    W2(reg::kOtg0VBlankStartEnd, s.otg0VBlank);
    W2(reg::kOtg0VSyncA, s.otg0VSync);
    W2(reg::kOtg0VSyncACntl, s.otg0VSyncCntl);
    W2(reg::kOtg0VStartup, s.otg0VStartup);
    W2(reg::kOtg0VUpdate, s.otg0VUpdate);
    W2(reg::kOtg0VReady, s.otg0VReady);
    W2(0x1b84u, s.otg0MasterUpdateMode);
    W2(0x1b8au, 0u); // OTG0_MASTER_UPDATE_LOCK = unlocked
    W2(reg::kVtg0Control, s.vtg0Cntl);
    if (!dcnAlive(6u)) { publishExit(); return false; }

    // Step 7: DP AUX pads + cold PHY INIT + ENABLE + link training
    // (NO SET_PIXEL_CLOCK / DIG1_ENCODER_CONTROL for DP, and ZERO DIG4/DP4 writes
    // until SYMCLKE bit 0 is confirmed!)
    const bool isDp = s.isDp && dcn321Link.type == rn_navi33::modeset::LinkType::DisplayPort;
    const uint32_t feOff = static_cast<uint32_t>(dcn321Link.fe) * reg::kDigStride;
    const uint32_t fifoReg = reg::kDig0FifoCtrl0 + feOff;
    if (isDp) {
        if (!dcn321DmubUp) { lastStep = 7u; publishExit(); return false; }
        if (dcn321Link.hpdSel < 5u) W2(0x1f16u + static_cast<uint32_t>(dcn321Link.hpdSel) * 8u, s.hpdCntl[dcn321Link.hpdSel] | bit::kHpdControlEn);
        trainOk = dcn321RetrainDpLink(b2, dcn321Link, true) ? 1u : 0u;
        uint8_t auxProbe = 0u;
        auxOk = (trainOk || (dcn321Link.dp.aux < 5u && dpcdRead(dcn321Link.dp.aux, 0u, &auxProbe, 1u))) ? 1u : 0u;
        symclkE = (dcn321Link.phyId < 5u) ? R1(reg::kSymClkEnable[dcn321Link.phyId]) : 0u;
        if (!dcnAlive(7u) || !trainOk || !(symclkE & 1u)) {
            publishExit();
            return false;
        }
    } else {
        if (!dcn321DmubUp) { lastStep = 7u; publishExit(); return false; }
        lastStep = 7u;
        trainOk = 1u;
        symclkE = (dcn321Link.phyId < 5u) ? R1(reg::kSymClkEnable[dcn321Link.phyId]) : 0u;
    }

    // Step 8: DP4 stream + VTG0/OTG0 + DP_STEER_FIFO + DIG4 FIFO + DP_VID_STREAM + HUBP0 unblank
    // (matches dcn321ProgramMode() enc32_stream_encoder_dp_unblank(), ONLY after SYMCLKE & 1!)
    const uint32_t otgBase = (s.otg0Cntl & bit::kOtgConfigMask) & ~bit::kOtgOutMuxMask;
    if (isDp) {
        const uint32_t vidM = selMode.pclk_khz ? rn_navi33::modeset::dpVideoM(dcn321Link.dp.rate, selMode.pclk_khz) : s.dpVidM;
        W2(reg::kDig0FeCntl + feOff, s.digFeCntl);
        W2(0x2092u + feOff, s.digFifoCtrl1 ? s.digFifoCtrl1 : 0x21c98000u);
        W2(reg::kDp0PixelFormat + feOff, s.dpPixFmt);
        W2(reg::kDp0MsaColorimetry + feOff, s.dpMsaColor);
        W2(reg::kDp0MsaMisc + feOff, s.dpMsaMisc);
        for (uint32_t i = 0; i < 4u; i++) W2(reg::kDp0MsaTiming + feOff + i, s.dpMsaTiming[i]);
        W2(reg::kDp0VidTiming + feOff, s.dpVidTiming & ~bit::kDpMnGenerate);
        W2(reg::kDp0VidN + feOff, selMode.pclk_khz ? rn_navi33::modeset::kDpVideoN : s.dpVidN);
        W2(reg::kDp0VidM + feOff, vidM);
        W2(reg::kDp0VidTiming + feOff, s.dpVidTiming);
        W2(0x2115u + feOff, s.dpVidMsaVbid ? s.dpVidMsaVbid : 0x01000000u);
        W2(0x2113u + feOff, s.dpLinkFramingCntl ? s.dpLinkFramingCntl : 0x10102000u);

        // 1. Enable VTG0 + OTG0 and wait for OTG_CURRENT_MASTER_EN_STATE
        W2(reg::kVtg0Control, s.vtg0Cntl | bit::kVtgEnable);
        W2(reg::kOtg0Control, otgBase | bit::kOtgOutMuxDio | bit::kOtgMasterEn);
        (void)waitR2(reg::kOtg0Control, bit::kOtgCurrentMasterEnState, bit::kOtgCurrentMasterEnState, 200u);

        // 2. Ensure DP_VID_STREAM disabled, reset DP_STEER_FIFO + clear sticky overflow flags
        const uint32_t dpStreamReg = reg::kDp0StreamCntl + feOff;
        const uint32_t dpSteerReg = reg::kDp0SteerFifo + feOff;
        const uint32_t stBase = R2(dpSteerReg) & ~(bit::kDpSteerFifoReset | bit::kDpSteerOverflowAck | bit::kDpTuOverflowAck);
        W2(dpStreamReg, (s.dpStreamCntl & bit::kDpStreamConfigMask) & ~bit::kDpStreamEnable);
        (void)waitR2(dpStreamReg, bit::kDpStreamActive, 0u, 50u);
        W2(dpSteerReg, stBase | bit::kDpSteerFifoReset | bit::kDpSteerOverflowAck | bit::kDpTuOverflowAck);
        IODelay(10);
        W2(dpSteerReg, stBase);

        // 3. Reset & enable DIG_FIFO_CTRL0
        const uint32_t fBase = (7u << 2) | (s.digFifoCtrl0 & bit::kFifoOutputPixelMode);
        W2(fifoReg, fBase | (1u << 1));
        (void)waitR2(fifoReg, 1u << 20, 1u << 20, 10u);
        W2(fifoReg, fBase);
        (void)waitR2(fifoReg, 1u << 20, 0u, 10u);
        W2(fifoReg, fBase | 1u);

        // 4. Prime 100 us, enable DP_VID_STREAM & wait active
        IODelay(100);
        W2(dpStreamReg, (s.dpStreamCntl & bit::kDpStreamConfigMask) | bit::kDpStreamEnable);
        (void)waitR2(dpStreamReg, bit::kDpStreamActive, bit::kDpStreamActive, 100u);

        // 5. Clear transient pre-stream sticky overflow flags after 20 ms
        IOSleep(20);
        W2(dpSteerReg, stBase | bit::kDpSteerOverflowAck | bit::kDpTuOverflowAck);
        IODelay(10);
        W2(dpSteerReg, stBase);
    } else {
        W2(reg::kVtg0Control, s.vtg0Cntl | bit::kVtgEnable);
        W2(reg::kOtg0Control, otgBase | bit::kOtgOutMuxDio | bit::kOtgMasterEn);
        (void)waitR2(reg::kOtg0Control, bit::kOtgCurrentMasterEnState, bit::kOtgCurrentMasterEnState, 200u);
    }

    // A-4: clean unblank HUBP0, unlock OTG0 update lock, clear SURFACE_FLIP_TYPE,
    // then re-latch p0Mc (HIGH before LOW) while OTG0+HUBP0 are active.
    W2(reg::kHubp0Cntl, (s.hubp0Cntl & bit::kHubpConfigMask & ~(bit::kHubpBlankEn | bit::kHubpTtuDisable)) | bit::kHubpUnderflowClear);
    W2(0x1b8au, 0u); // OTG0_MASTER_UPDATE_LOCK = unlocked
    W2(0x061bu, s.hubp0FlipCntl1 & ~(1u << 1)); // SURFACE_FLIP_TYPE = 0
    W2(reg::kHubpreqSurfaceHigh, static_cast<uint32_t>((p0Mc >> 32) & 0xffffu));
    W2(reg::kHubpreqSurfaceLow, static_cast<uint32_t>(p0Mc & 0xffffffffull));
    IOSleep(20);
    W2(reg::kOptcInputGlobalControl, (R2(reg::kOptcInputGlobalControl) & bit::kOptcConfigMask) | bit::kOptcUnderflowClear);
    cursorProgram(0u, true);
    prevFront = frontSurface;
    for (auto &f : staged) f = {};
    showPending = 0; stagedExpiries = 0; stagedQuarantine = false;
    dpmsCtrl[0].state = rn_navi33::dcn_dpms::State::Awake;
    otg0Fc0 = R2(reg::kOtg0FrameCount) & 0x00ffffffu;
    IOSleep(25);
    otg0Fc1 = R2(reg::kOtg0FrameCount) & 0x00ffffffu;
    if (!dcnAlive(8u)) { publishExit(); return false; }
    p0Ok = true;
    ok = true;
    // P1-LOCK-3: keep headAwake[0] false until Pipe 1 bring-up also finishes.
    IOLockUnlock(modeLock);
    modeHeld = false;

    // Step 9: Pipe 1 HDMI cold restore via proven dcn321BringUpSecondaryHdmi()
    if (dcn321Pipe1Active && dcn321Pipe1EdidBytes > 0u) {
        rn_edid_info edid1 {};
        if (rn_edid_parse(dcn321Pipe1Edid, dcn321Pipe1EdidBytes, &edid1) == 0) {
            p1Ret = dcn321BringUpSecondaryHdmi(b1, b2, b3,
                                               dcn321Pipe1Dig, dcn321Pipe1Dig,
                                               dcn321Pipe1Hpd, dcn321Pipe1Ddc,
                                               edid1, dcn321Pipe1Edid, dcn321Pipe1EdidBytes,
                                               false);
        }
        p1Ok = p1Ret ? 1u : 0u;
        ok = ok && p1Ret;
        IOLockLock(modeLock);
        modeHeld = true;
        // P0-IOPM-3: point HUBP1 back to saved active p1FrontSurface
        const uint64_t p1Mc = kRNVramMcBase + pipe1SurfaceOff(p1FrontSurface);
        W2(reg::kHubpreqSurfaceHigh + 0x0dcu, static_cast<uint32_t>((p1Mc >> 32) & 0xffffu));
        W2(reg::kHubpreqSurfaceLow + 0x0dcu, static_cast<uint32_t>(p1Mc & 0xffffffffull));
        p1PrevFront = p1FrontSurface;
        cursorProgram(1u, true);
        for (auto &f : p1Staged) f = {};
        p1ShowPending = 0; p1StagedExpiries = 0; p1StagedQuarantine = false;
        dpmsCtrl[1].state = rn_navi33::dcn_dpms::State::Awake;
        pmState.setHeadAwake(0u, true);
        pmState.setHeadAwake(1u, true);
    } else {
        p1Ret = true;
        p1Ok = 1u;
        IOLockLock(modeLock);
        modeHeld = true;
        dpmsCtrl[1].state = rn_navi33::dcn_dpms::State::Awake;
        pmState.setHeadAwake(0u, true);
        pmState.setHeadAwake(1u, true);
    }
    if (!dcnAlive(9u)) ok = false;
    {
        const uint64_t p0Off = scanoutOff(frontSurface);
        const uint32_t vramP0_0 = rn_vram_rd32(&gpu, p0Off);
        const uint32_t vramP0Mid = (selMode.vactive >= 541u && selPitch >= 961u)
            ? rn_vram_rd32(&gpu, p0Off + (540ull * selPitch + 960ull) * 4ull) : 0u;
        static const char *const pn[26] = {
            "hubp0_cntl", "hubp0_inuse_lo", "hubp0_inuse_hi", "p0_mc_lo", "p0_mc_hi",
            "optc0_ctrl", "otg0_dbuf", "fifo0", "steer_fifo", "dp_stream",
            "dp_rate", "dp_lanes", "otg0_px0", "otg0_px1",
            "dscl_snap", "dscl_now", "dscl_recout",
            "mpcc0_ctl", "mpc_out0_mux", "mpc_out0_csc",
            "dpg0_ctl", "fmt0_depth", "hubp0_vp", "hubp0_pitch",
            "vram_p0_0", "vram_p0_mid",
        };
        const uint32_t pv[26] = {
            R2(reg::kHubp0Cntl),
            R2(0x0624u), R2(0x0625u),
            static_cast<uint32_t>(p0Mc & 0xffffffffull),
            static_cast<uint32_t>((p0Mc >> 32) & 0xffffu),
            R2(reg::kOptcInputGlobalControl),
            R2(0x1b5bu),
            R2(fifoReg),
            isDp ? R2(reg::kDp0SteerFifo + feOff) : 0u,
            isDp ? R2(reg::kDp0StreamCntl + feOff) : 0u,
            static_cast<uint32_t>(dcn321Link.dp.rate),
            static_cast<uint32_t>(dcn321Link.dp.lanes),
            R2(0x1b47u), R2(0x1b48u),
            s.dsclSclMode, R2(0x0cfbu), R2(0x0d12u),
            R3(0x0003u), R3(0x03d8u), R3(0x03f1u),
            R2(0x1854u), R2(0x1841u), R2(0x05eau), R2(0x0607u),
            vramP0_0, vramP0Mid,
        };
        rnPublish(this, "s3-p0-diag", pn, pv, 26);
    }
    publishExit();
    return ok;
}

// --- Phase 2: Full GPU / VCN Cold Re-Init (S3-B2 + S3-B4 fixes) ---

bool RedNaviProbe::reinitGpuHardware() {
    // S3-B2: reset gfx11 hardware-mirroring statics FIRST so subsequent hub/VM/MMHUB
    // enable calls leave gGcContexts and gMmhubMirror accurately set!
    rn_gfx11_reset_for_resume();

    // 1. PSP chain (NEVER touches devPool/visPool!)
    pspFence = 0;
    loadPspChain();
    if (!createPspRing()) {
        setProperty("s3-reinit-error", "psp-ring");
        RNSdmaSuspendCb cb {this};
        vramStore.discardAll(cb);
        return false;
    }
    sendPspBootCfgGet();
    sendPspLoadToc();
    sendPspSetupTmr();

    // 1.5 (Bug B): pre-program MMHUB aperture ONLY before loadSmuFw() / smuProbe()
    // so SMU TransferTableSmu2Dram writes land in valid VRAM without touching sleeping GC.
    {
        auto mmWr = [&](uint32_t reg, uint32_t val) {
            rn_wreg32(&gpu, static_cast<uint32_t>(static_cast<int32_t>(gpu.reg_offset[RN_MMHUB_HWIP][0][0] + reg) + gpu.mmhub_reg_delta), val);
        };
        mmWr(regMMMC_VM_FB_LOCATION_BASE, static_cast<uint32_t>(gmcLive.fb_start >> 24));
        mmWr(regMMMC_VM_FB_LOCATION_TOP, static_cast<uint32_t>(gmcLive.fb_end >> 24));
        mmWr(regMMMC_VM_FB_OFFSET, 0u);
        mmWr(regMMMC_VM_AGP_BASE, 0u);
        mmWr(regMMMC_VM_AGP_BOT, 0xffffffu);
        mmWr(regMMMC_VM_AGP_TOP, 0u);
        mmWr(regMMMC_VM_SYSTEM_APERTURE_LOW_ADDR, static_cast<uint32_t>(gmcLive.fb_start >> 18));
        mmWr(regMMMC_VM_SYSTEM_APERTURE_HIGH_ADDR, static_cast<uint32_t>(gmcLive.fb_end >> 18));
    }

    // 2. SMU + GC firmware + SMU features (skip redundant 2s autoload wait inside loadGcFw)
    loadSmuFw();
    loadGcFw(false);
    smuProbe("smu-info", true);

    // 3. Disallow GFXOFF & wait for RLC autoload complete (P0-4, matching boot gcStatus 3000 ms)
    gfxOffAllowed = true;
    uint32_t goResult = 0, goResp = 0;
    if (rn_smu13_send(&gpu, PPSMC_MSG_DisallowGfxOff, 0, &goResult, &goResp, 500000) == 0 &&
        goResp == PPSMC_Result_OK) {
        gfxOffAllowed = false;
    }
    IOSleep(20);
    uint32_t gc0 = 0, gc1 = 0;
    uint32_t cpStat = 0xffffffffu, boot = 0;
    if (ipBase(kRNHwIdGc, &gc0, 0) && ipBase(kRNHwIdGc, &gc1, 1)) {
        for (uint32_t ms = 0; ms < 3000u; ms++) {
            cpStat = rd((gc0 + 0xf40u) * 4u);
            boot = rd((gc1 + 0x4e82u) * 4u);
            if (cpStat == 0u && (boot & 0x80000000u)) break;
            IOSleep(1);
        }
        if (cpStat != 0u || !(boot & 0x80000000u)) {
            setProperty("s3-reinit-error", "rlc-autoload");
            RNSdmaSuspendCb cb {this};
            vramStore.discardAll(cb);
            return false;
        }
    }

    // 4. Rebuild GART (hostBuf + sdmaStageBo + ALL live bos[i].gart) & enable hubs
    struct rn_device *adev = &gpu;
    auto mmRd = [&](uint32_t reg) -> uint32_t {
        return rn_rreg32(&gpu, static_cast<uint32_t>(static_cast<int32_t>(gpu.reg_offset[RN_MMHUB_HWIP][0][0] + reg) + gpu.mmhub_reg_delta));
    };
    const uint32_t gcmcFbBasePre = RREG32_SOC15(RN_GC, 0, regGCMC_VM_FB_LOCATION_BASE);
    const uint32_t gcmcFbTopPre = RREG32_SOC15(RN_GC, 0, regGCMC_VM_FB_LOCATION_TOP);
    const uint32_t mmFbBasePre = mmRd(regMMMC_VM_FB_LOCATION_BASE);
    const uint32_t mmFbTopPre = mmRd(regMMMC_VM_FB_LOCATION_TOP);
    uint32_t gbAddrCfg = gc0 ? rd((gc0 + 0x13deu) * 4u) : 0u;
    if (gc0 && (gbAddrCfg == 0u || gbAddrCfg == 0xffffffffu)) {
        const uint32_t fb = rn_gb_addr_config_fallback(asic ? asic->gc : rn_ip_version{});
        if (fb) {
            wr((gc0 + 0x13deu) * 4u, fb);
            gbAddrCfg = rd((gc0 + 0x13deu) * 4u);
        }
    }

    rn_gart_clear(&gpu, &gmcLive);
    if (hostBus) {
        for (uint32_t pg = 0; pg < 4u && (pg + 1u) * 4096u <= hostBusLen; pg++) {
            rn_gart_map_page(&gpu, &gmcLive, pg, hostBus + static_cast<uint64_t>(pg) * 4096ull);
        }
    }
    if (sdmaStageBus) {
        for (uint32_t p = 0; p < kGartStagePages; p++) {
            rn_gart_map_page(&gpu, &gmcLive, kGartStageStart + p, sdmaStageBus[p]);
        }
    }
    if (boLock && bos) {
        IOLockLock(boLock);
        for (uint32_t i = 0; i < boCount; i++) {
            if (!bos[i].size || bos[i].dying || !bos[i].gart || !bos[i].bus) continue;
            const uint32_t basePage = static_cast<uint32_t>((bos[i].gpuVa - 0x2000000000ull) / 4096ull);
            const uint32_t pages = bos[i].size / 4096u;
            for (uint32_t p = 0; p < pages; p++) {
                rn_gart_map_page(&gpu, &gmcLive, basePage + p, bos[i].bus[p]);
            }
        }
        IOLockUnlock(boLock);
    }
    rn_gfxhub_enable(&gpu, &gmcLive);
    uint32_t mmArg = 0;
    bootArg("rednavi_mmhub", &mmArg, sizeof(mmArg));
    if (mmArg == 1u || vcnHostBoIdx >= 0 || vcnLive) {
        rn_mmhub_enable(&gpu, &gmcLive);
    }
    s3SmRcPostHub = -999;
    s3SmRcPostVcn = -999;
    s3SmC2p90PostHub = 0u;
    if (smuEnabled) {
        struct rn_smu13_metrics mPostHub {};
        s3SmRcPostHub = rn_smu13_read_metrics(&gpu, RN_SMU_DRIVER_TABLE_OFF, &mPostHub);
        s3SmC2p90PostHub = RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_90);
    }
    // DO NOT call rn_gart_flush(&gpu) here while CP (PFP/ME) is still halted:
    // ENG17 invalidation waits on CP UTCL2IU and latches CP_STAT = 0x80004000
    // (CP_BUSY | UTCL2IU_BUSY). rn_gfxhub_enable() already pulsed L1/L2 invalidate;
    // rn_gart_flush() runs after rn_vm_enable_contexts() once CP is running.
    const uint32_t cpStatAfterHub = gc0 ? rd((gc0 + 0xf40u) * 4u) : 0xffffffffu;

    const uint32_t gcmcFbBasePost = RREG32_SOC15(RN_GC, 0, regGCMC_VM_FB_LOCATION_BASE);
    const uint32_t gcmcFbTopPost = RREG32_SOC15(RN_GC, 0, regGCMC_VM_FB_LOCATION_TOP);
    const uint32_t mmFbBasePost = mmRd(regMMMC_VM_FB_LOCATION_BASE);
    const uint32_t mmFbTopPost = mmRd(regMMMC_VM_FB_LOCATION_TOP);
    const uint32_t sdmaVer = rd(0x1295u * 4u);

    // S3-B4: SDMA0 preflight check before restoring VRAM
    static struct rn_sdma_result sres;
    rn_sdma0_test(&gpu, kRNVramMcBase, 0x0C000000ull, 4096u, 0x0C002000ull, &sres);
    const uint32_t cpStatAfterSdma = gc0 ? rd((gc0 + 0xf40u) * 4u) : 0xffffffffu;
    {
        static const char *const hn[16] = {
            "gcmc_fb_base_pre", "gcmc_fb_top_pre", "gcmc_fb_base_post", "gcmc_fb_top_post",
            "mmhub_fb_base_pre", "mmhub_fb_top_pre", "mmhub_fb_base_post", "mmhub_fb_top_post",
            "gb_addr_cfg", "sdma_ver", "bootload_status", "cp_stat",
            "sdma_pre_ok", "sdma_pre_fault", "cp_stat_after_hub", "cp_stat_after_sdma",
        };
        const uint32_t hv[16] = {
            gcmcFbBasePre, gcmcFbTopPre, gcmcFbBasePost, gcmcFbTopPost,
            mmFbBasePre, mmFbTopPre, mmFbBasePost, mmFbTopPost,
            gbAddrCfg, sdmaVer, boot, cpStat,
            static_cast<uint32_t>(sres.ok), sres.fault_status, cpStatAfterHub, cpStatAfterSdma,
        };
        rnPublish(this, "s3-hub-post-rlc", hn, hv, 16);
    }
    if (!sres.ok || sres.fault_status) {
        setProperty("s3-reinit-error", "sdma0-preflight");
        RNSdmaSuspendCb cb {this};
        vramStore.discardAll(cb);
        return false;
    }

    // 5. Restore all saved VRAM regions (BOs + vmPool[] PTEs + cursors + scanouts)
    RNSdmaSuspendCb cb {this};
    if (!vramStore.restoreAll(cb)) {
        setProperty("s3-reinit-error", "vram-restore");
        return false;
    }
    const uint32_t cpStatAfterRestore = gc0 ? rd((gc0 + 0xf40u) * 4u) : 0xffffffffu;
    setProperty("s3-cp-stat-after-restore", static_cast<uint64_t>(cpStatAfterRestore), 32);
    IOLog("RedNavi: S3 CP_STAT trace: post_rlc=0x%x after_hub=0x%x after_sdma=0x%x after_restore=0x%x\n",
          cpStat, cpStatAfterHub, cpStatAfterSdma, cpStatAfterRestore);

    // 6. Exact cold-boot order: GFX ring test FIRST (before doorbell aperture & VM contexts)
    if (fw && fw->gc) {
    struct rn_cp_start pc = {fw->pfp_start[0], fw->pfp_start[1], fw->me_start[0], fw->me_start[1], fw->mec_start[0], fw->mec_start[1]};
    static struct rn_gfx_result gr;
    rn_gfx_ring_test(&gpu, kRNVramMcBase, 0x0C010000ull, 4096u, &pc, &gr, true);
    setProperty("s3-gfx-ring-error", gr.init_error ? gr.init_error : (gr.ok ? "ok" : "timeout-no-msg"));
    {
        static const char *const gn[24] = {
            "step", "ok", "me_cntl_before", "cp_stat_before",
            "halted_me", "halted_mec", "verified_entries", "mec_running",
            "me_cntl_imm", "me_cntl_10ms", "rb_active_rd", "pre_submit_stat",
            "me_cntl", "cp_stat", "rptr", "wptr",
            "rptr_shadow", "scratch", "ring0", "fault_status",
            "fault_addr_lo", "fault_addr_hi", "pfp_pc_rd", "me_pc_rd",
        };
        const uint32_t gv[24] = {
            gr.step, static_cast<uint32_t>(gr.ok), gr.me_cntl_before, gr.cp_stat_before,
            gr.halted_me, gr.halted_mec, gr.verified_entries, gr.mec_running,
            gr.me_cntl_imm, gr.me_cntl_10ms, gr.rb_active_rd, gr.pre_submit_stat,
            gr.me_cntl, gr.cp_stat, gr.rptr, gr.wptr,
            gr.rptr_shadow, gr.scratch, gr.ring0, gr.fault_status,
            gr.fault_addr_lo, gr.fault_addr_hi, gr.pfp_pc_rd, gr.me_pc_rd,
        };
        rnPublish(this, "s3-gfx-ring", gn, gv, 24);
    }
    IOLog("RedNavi: S3 gfx-ring: ok=%d step=%u err=%s rptr=%u wptr=%u scratch=0x%x fault=0x%x\n",
          gr.ok, gr.step, gr.init_error ? gr.init_error : (gr.ok ? "ok" : "timeout-no-msg"),
          gr.rptr, gr.wptr, gr.scratch, gr.fault_status);
    if (!gr.ok || gr.init_error) {
        setProperty("s3-reinit-error", "gfx-ring");
        return false;
    }

    // 7. Doorbell aperture, safe mode, IH, MES, GFX queue (cold-boot order)
    if (doorbellKeep) {
        uint32_t before[3] {};
        rn_doorbell_aperture_enable(&gpu, true, before);
    }
    uint32_t gcAwake = 0;
    bootArg("rednavi_gc_awake", &gcAwake, sizeof(gcAwake));
    if (gcAwake == 1u) rn_gc_safe_mode(&gpu, 1);
    if (msiSrc) rn_ih_enable(&gpu, kRNVramMcBase, 0x0C040000ull, 4096u, 0x0C041000ull, 1);

    const uint32_t mesStart[4] = {fw->mes0_start[0], fw->mes0_start[1], fw->mes1_start[0], fw->mes1_start[1]};
    static struct rn_mes_result mr;
    rn_mes_start(&gpu, kRNVramMcBase, gMesBaseUsed, &gmcLive, mesStart, 5u, nullptr, nullptr, &mr);
    const bool mesOk = (mr.step >= 5u && mr.hw_res_ok && mr.add_ok && (mr.q_active & 1u) && !mr.fault_status);
    if (!mesOk) {
        static const char *const mn[5] = {"step", "hw_res_ok", "add_ok", "q_active", "fault_status"};
        const uint32_t mv[5] = {mr.step, static_cast<uint32_t>(mr.hw_res_ok), static_cast<uint32_t>(mr.add_ok), mr.q_active, mr.fault_status};
        rnPublish(this, "s3-mes-diag", mn, mv, 5);
        setProperty("s3-reinit-error", "mes-start");
        return false;
    }
    computeRingOff = gMesBaseUsed + 0x40000ull;
    static struct rn_gfxq_result gqr;
    rn_gfx_queue_map(&gpu, &gqr, true);
    gfxQueueOk = gqr.step >= 7 && gqr.add_ok && (gqr.hqd_active & 1u) && gqr.fence == 0x77u && !gqr.fault_status;
    if (!gfxQueueOk) {
        static const char *const qn[5] = {"step", "add_ok", "hqd_active", "fence", "fault_status"};
        const uint32_t qv[5] = {gqr.step, static_cast<uint32_t>(gqr.add_ok), gqr.hqd_active, gqr.fence, gqr.fault_status};
        rnPublish(this, "s3-gfxq-diag", qn, qv, 5);
        setProperty("s3-reinit-error", "gfx-queue");
        return false;
    }
    }

    // 8. Reset VMID bindings & re-enable user VM contexts
    if (boLock) {
        IOLockLock(boLock);
        for (uint32_t i = 1; i <= kVmHw; i++) { vmSlot[i].space = 0; vmSlot[i].pins = 0; }
        for (uint32_t s = 1; s <= kVmSpaces; s++) { vmSpace[s].vmid = 0; }
        IOLockUnlock(boLock);
    }
    rn_vm_enable_contexts(&gpu, 0, kVmEnd - 1, 3, 1, kVmHw);
    if (mmArg == 1u || vcnHostBoIdx >= 0 || vcnLive) rn_vm_mirror_mmhub(&gpu);
    rn_gart_flush(&gpu);

    // Reset #73 hang-tracker state under queueLock (P0-4)
    if (queueLock) {
        IOLockLock(queueLock);
        memset(jobs, 0, sizeof(jobs));
        memset(jobHead, 0, sizeof(jobHead));
        memset(jobTail, 0, sizeof(jobTail));
        memset(oldest, 0, sizeof(oldest));
        memset(oldestSince, 0, sizeof(oldestSince));
        memset(resetDoneNs, 0, sizeof(resetDoneNs));
        IOLockUnlock(queueLock);
    }

    // Note: rn_gfx_clock_gating (CGCG + SDMA1 unhalt) runs in resumeSystem() AFTER
    // dcn321RestoreColdDualHead() so loadDmcubOnce()'s SDMA0 copy completes with CGCG off.

    // 8. Re-init VCN 4.0.4 reusing saved vcnHostBoIdx (zero new BO allocation!)
    if (fw && fw->vcn && (vcnHostBoIdx >= 0 || vcnLive)) {
        vcnLive = false;
        vcnWptr = 0;
        vcnInit();
    }
    if (smuEnabled && s3SmRcPostHub == 0) {
        struct rn_smu13_metrics mPostVcn {};
        s3SmRcPostVcn = rn_smu13_read_metrics(&gpu, RN_SMU_DRIVER_TABLE_OFF, &mPostVcn);
    }
    return true;
}

// --- Phase 2: IOPM S3 Suspend & Cold Resume ---

void RedNaviProbe::suspendSystem() {
    if (!pmLock) return;

    // 1. P0-LOCK-2: enter Quiescing with 10,500 ms deadline; NEVER force-suspend under active submit!
    // If already Failed (e.g. thermal failsafe running after an aborted resume), stop powerTimer so
    // a subsequent acwakelinger sleep never stalls on it.
    IOLockLock(pmLock);
    if (pmState.systemState() == rn_pm::SystemState::Failed) {
        IOLockUnlock(pmLock);
        powerStop();
        return;
    }
    if (!pmState.beginQuiesce()) {
        IOLockUnlock(pmLock);
        return;
    }
    AbsoluteTime dl;
    clock_interval_to_deadline(10500u, kMillisecondScale, &dl);
    while (!pmState.canCompleteQuiesce()) {
        if (IOLockSleepDeadline(pmLock, &pmQuiesceEvent, dl, THREAD_UNINT) != THREAD_AWAKENED) break;
    }
    if (!pmState.canCompleteQuiesce()) {
        // XNU setPowerState(0) cannot veto ACPI S3; markFailed so clients fail fast
        // instead of issuing MMIO to a GPU entering D3cold.
        pmState.markFailed();
        IOLockWakeup(pmLock, &pmWaitEvent, false);
        IOLockUnlock(pmLock);
        setProperty("s3-suspend-error", "quiesce-timeout");
        IOLog("RedNavi: S3 suspend aborted: active submits did not drain in 10.5 s (marked Failed)\n");
        return;
    }
    IOLockUnlock(pmLock);

    // 2. P0-LOCK-2: stop background SMU/burst timers BEFORE taking queueLock
    powerStop();

    // 3. P0-6: on system poweroff/restart, skip VRAM save to avoid stalling shutdown
    if (__atomic_load_n(&systemShuttingDown, __ATOMIC_SEQ_CST)) {
        if (hpdTimer) hpdTimer->cancelTimeout();
        if (msiSrc) msiSrc->disable();
        dcn321DpmsSet(0u, false);
        if (dcn321Pipe1Active) dcn321DpmsSet(1u, false);
        IOLockLock(pmLock);
        pmState.markFailed();
        IOLockWakeup(pmLock, &pmWaitEvent, false);
        IOLockUnlock(pmLock);
        return;
    }

    // 4. Drain in-flight GPU + VCN fences and disable VCN RB_ENABLE bit 2 (P0-4)
    if (queueLock) {
        IOLockLock(queueLock);
        for (int ms = 0; ms < 1500; ms++) {
            bool allIdle = true;
            for (uint32_t s = 1; s <= kVmSpaces; s++) {
                if (vmClient[s] && !vmClient[s]->idle()) { allIdle = false; break; }
            }
            if (allIdle && vcnLive && vcnBase) {
                const uint32_t rptr = rd((vcnBase + 0x00acu) * 4u) & 1023u;
                if (rptr != (vcnWptr & 1023u)) allIdle = false;
            }
            if (allIdle) break;
            IOSleep(1);
        }
        if (vcnLive && vcnBase) {
            const uint32_t rbReg = (vcnBase + 0x0085u) * 4u;
            wr(rbReg, rd(rbReg) & ~0x4u);
        }
        IOLockUnlock(queueLock);
    }

    // 5. Quiesce remaining timers & IRQs, DPMS sleep both heads
    if (hpdTimer) hpdTimer->cancelTimeout();
    if (msiSrc) msiSrc->disable();
    dcn321DpmsSet(0u, false);
    if (dcn321Pipe1Active) dcn321DpmsSet(1u, false);

    // 6. Snapshot VRAM regions with strict bounds checks (S3-B6: zero silent truncation)
    uint32_t cgArg = 0;
    bootArg("rednavi_gfx_cg", &cgArg, sizeof(cgArg));
    const bool safeModeWrap = (cgArg == 1u && gpuLive);
    if (safeModeWrap) rn_gc_safe_mode(&gpu, 1);

    if (!vramSuspendSlots) {
        vramSuspendSlots = static_cast<rn_pm::SavedRegion *>(IOMalloc(sizeof(rn_pm::SavedRegion) * kVramSuspendCap));
    }
    const bool stageOk = (vramSuspendSlots != nullptr) && ensureSdmaStageBo();
    bool saveOk = stageOk;
    uint32_t nr = 0;
    RNSdmaSuspendCb saveCb {this};
    if (saveOk) {
        vramStore.configure(vramSuspendSlots, kVramSuspendCap, rn_pm::kVramChunkBytes, rn_pm::kVramSaveCapBytes);
        rn_pm::RegionDesc *regions = static_cast<rn_pm::RegionDesc *>(IOMalloc(sizeof(rn_pm::RegionDesc) * kVramSuspendCap));
        if (!regions) {
            saveOk = false;
        } else {
            if (boLock && bos) {
                IOLockLock(boLock);
                for (uint32_t i = 0; i < boCount; i++) {
                    if (!bos[i].size || bos[i].dying || bos[i].fixed || !bos[i].dom) continue;
                    if (nr >= kVramSuspendCap) { saveOk = false; break; }
                    regions[nr++] = {bos[i].vramOff, bos[i].size, i, rn_pm::RegionKind::BoVram};
                }
                IOLockUnlock(boLock);
            }
            if (saveOk && vmPtLock) {
                if (nr >= kVramSuspendCap) {
                    saveOk = false;
                } else {
                    IOLockLock(vmPtLock);
                    const uint32_t runs = rn_pm::coalesceVmPoolRuns(vmPool, kVmPoolTotal, kVmTables, regions + nr, kVramSuspendCap - nr);
                    IOLockUnlock(vmPtLock);
                    if (runs > kVramSuspendCap - nr) saveOk = false;
                    else nr += runs;
                }
            }
            if (saveOk && modeLock) {
                IOLockLock(modeLock);
                if (cursor[0].have) {
                    if (nr >= kVramSuspendCap) saveOk = false;
                    else regions[nr++] = {kRNCursorVramOff, kRNCursorVramSize, 0u, rn_pm::RegionKind::Cursor};
                }
                if (saveOk && cursor[1].have) {
                    if (nr >= kVramSuspendCap) saveOk = false;
                    else regions[nr++] = {kRNCursor1VramOff, kRNCursorVramSize, 1u, rn_pm::RegionKind::Cursor};
                }
                auto appendScanoutUnique = [&](uint64_t off, uint64_t bytes, uint32_t head) {
                    for (uint32_t j = 0; j < nr; j++) {
                        if (regions[j].vramOff == off) return;
                    }
                    if (nr >= kVramSuspendCap) { saveOk = false; return; }
                    regions[nr++] = {off, bytes, head, rn_pm::RegionKind::Scanout};
                };
                const uint64_t p0Bytes = (static_cast<uint64_t>(scanoutStride()) + 4095ull) & ~4095ull;
                if (saveOk && fbReady && p0Bytes) {
                    const uint32_t nSurf = scanoutSurfaces();
                    for (uint32_t idx = 0; idx < nSurf && saveOk; idx++) {
                        appendScanoutUnique(scanoutOff(idx), p0Bytes, 0u);
                    }
                }
                if (saveOk && dcn321Pipe1Active && dcn321Pipe1Stride) {
                    const uint64_t p1Bytes = (dcn321Pipe1Stride + 4095ull) & ~4095ull;
                    for (uint32_t idx = 0; idx < 3u && saveOk; idx++) {
                        appendScanoutUnique(pipe1SurfaceOff(idx), p1Bytes, 1u);
                    }
                }
                IOLockUnlock(modeLock);
            }
            if (saveOk) {
                saveOk = vramStore.saveAll(regions, nr, saveCb);
            }
            IOFree(regions, sizeof(rn_pm::RegionDesc) * kVramSuspendCap);
        }
    }
    if (safeModeWrap) rn_gc_safe_mode(&gpu, 0);
    {
        const rn_pm::VramSuspendStats &st = vramStore.stats();
        static const char *const dn[14] = {
            "stage_ok", "nr", "attempted", "saved", "chunks", "bytes_kb",
            "alloc_kb", "zero_kb", "cap_ex", "io_fail", "alloc_fail",
            "last_rc", "fail_off_kb", "fail_bytes",
        };
        const uint32_t dv[14] = {
            stageOk ? 1u : 0u, nr, st.regionsAttempted, st.regionsSaved, st.chunksCopied,
            static_cast<uint32_t>(st.bytesSaved >> 10),
            static_cast<uint32_t>(st.allocBytes >> 10),
            static_cast<uint32_t>(st.zeroSkippedBytes >> 10),
            st.capExceeded ? 1u : 0u, st.ioFailed ? 1u : 0u, st.allocFailed ? 1u : 0u,
            static_cast<uint32_t>(saveCb.lastSdmaRc),
            static_cast<uint32_t>(saveCb.lastFailOff >> 10),
            saveCb.lastFailBytes,
        };
        rnPublish(this, "s3-save-diag", dn, dv, 14);
    }

    if (!saveOk) {
        // XNU setPowerState(0) cannot veto ACPI S3; markFailed rather than
        // re-waking hardware about to enter D3cold.
        IOLog("RedNavi: S3 suspend aborted: VRAM save failed (marked Failed)\n");
        setProperty("s3-suspend-error", "vram-save-failed");
        IOLockLock(pmLock);
        pmState.markFailed();
        IOLockWakeup(pmLock, &pmWaitEvent, false);
        IOLockUnlock(pmLock);
        return;
    }

    IOLockLock(pmLock);
    pmState.markSuspended(false);
    IOLockUnlock(pmLock);
}

void RedNaviProbe::resumeSystem() {
    if (!pmLock) return;
    IOLockLock(pmLock);
    if (!pmState.beginResume()) {
        const bool failed = (pmState.systemState() == rn_pm::SystemState::Failed);
        IOLockUnlock(pmLock);
        if (failed) notifyFramebuffersPower(2ul, "s3-fb-wake");
        return;
    }
    IOLockUnlock(pmLock);

    // 1. Restore PCIe config space only if Memory/BusMaster were cleared across S3 (P0-6)
    if (pci) {
        const uint16_t cmdBefore = pci->configRead16(kIOPCIConfigCommand);
        if ((cmdBefore & 0x0006u) != 0x0006u) pci->restoreDeviceState();
        pci->setMemoryEnable(true);
        pci->setBusMasterEnable(true);
    }
    enableAtomicOps();
    IOSleep(10);

    // 2. S3 Hardware Reality Telemetry (s3-resume-probe) & cold-UMC bail-out
    struct rn_device *adev = &gpu;
    const uint32_t pciCmd = pci ? pci->configRead16(kIOPCIConfigCommand) : 0xffffu;
    uint32_t nb0 = 0, mp0 = 0;
    // S3-B3: use kRNHwIdNbif (108), NOT 12 (VCN)!
    const uint32_t biosScr7 = ipBase(kRNHwIdNbif, &nb0, 0) ? rd((nb0 + 0x0047u) * 4u) : 0xffffffffu;
    const uint32_t fbBase = RREG32_SOC15(RN_GC, 0, regGCMC_VM_FB_LOCATION_BASE);
    const uint32_t fbTop = RREG32_SOC15(RN_GC, 0, regGCMC_VM_FB_LOCATION_TOP);
    const uint32_t mp0C2p81 = ipBase(kRNHwIdMp0, &mp0, 0) ? rd((mp0 + 0x091u) * 4u) : 0xffffffffu;
    uint32_t vramProbeOk = 0u;
    if (pciCmd != 0xffffu) {
        constexpr uint32_t kProbeVal = 0x5333524Eu; // "S3RN"
        rn_vram_wr32(&gpu, 0x0C002004ull, kProbeVal);
        vramProbeOk = (rn_vram_rd32(&gpu, 0x0C002004ull) == kProbeVal) ? 1u : 0u;
    }
    {
        static const char *const pn[6] = {"pci_cmd", "bios_scratch_7", "fb_loc_base", "fb_loc_top", "mp0_c2p_81", "vram_probe_ok"};
        const uint32_t pv[6] = {pciCmd, biosScr7, fbBase, fbTop, mp0C2p81, vramProbeOk};
        rnPublish(this, "s3-resume-probe", pn, pv, 6);
    }
    IOLog("RedNavi: S3 resume probe: pci_cmd=0x%x scr7=0x%x fb=0x%x..0x%x mp0_81=0x%x vram_ok=%u\n",
          pciCmd, biosScr7, fbBase, fbTop, mp0C2p81, vramProbeOk);

    if (pciCmd == 0xffffu || !vramProbeOk) {
        setProperty("s3-resume-bail", "umc-cold");
        RNSdmaSuspendCb cb {this};
        vramStore.discardAll(cb);
        IOLockLock(pmLock);
        pmState.markFailed();
        IOLockWakeup(pmLock, &pmWaitEvent, false);
        IOLockUnlock(pmLock);
        notifyFramebuffersPower(2ul, "s3-fb-wake");
        return;
    }

    // 3. Re-init GPU, VCN, DCN 3.2.1 dual-head, CGCG/SDMA1 unhalt, and SMU13 dynamic policy
    bool ok = reinitGpuHardware();
    if (ok) ok = dcn321RestoreColdDualHead();

    // P0-4 + P0-5: run CGCG/SDMA1 unhalt AFTER loadDmcubOnce()'s SDMA0 copy, and
    // only restart SMU/MSI/HPD timers when resume succeeded.
    if (ok) {
        int32_t rcPostDcn = -999;
        const bool priorOk = (s3SmRcPostHub == 0 && (s3SmRcPostVcn == 0 || s3SmRcPostVcn == -999));
        if (smuEnabled && priorOk) {
            struct rn_smu13_metrics mPostDcn {};
            rcPostDcn = rn_smu13_read_metrics(&gpu, RN_SMU_DRIVER_TABLE_OFF, &mPostDcn);
        }
        if (fw && fw->gc) {
            uint32_t cgArg = 0;
            bootArg("rednavi_gfx_cg", &cgArg, sizeof(cgArg));
            if (cgArg == 1u) {
                uint32_t cv[5] {};
                rn_gfx_clock_gating(&gpu, cv);
                static const char *const cn[] = {"cgtt_override", "cgcg_cgls_ctrl", "cp_int_cntl", "cp_int_cntl_ring0", "sdma1_f32_cntl"};
                rnPublish(this, "gfx-cg", cn, cv, 5);
            }
        }
        if (smuEnabled) {
            int32_t rcPostCg = -999;
            if (priorOk && rcPostDcn == 0) {
                struct rn_smu13_metrics mPostCg {};
                rcPostCg = rn_smu13_read_metrics(&gpu, RN_SMU_DRIVER_TABLE_OFF, &mPostCg);
            }
            const uint32_t c2p90PostCg = RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_90);
            uint32_t mf[3] {};
            rn_mmhub_fault(&gpu, mf);
            uint32_t b2 = 0u;
            const bool haveB2 = ipBase(kRNHwIdDmu, &b2, 2);
            const uint32_t dramState = haveB2 ? rd((b2 + 0x04fcu) * 4u) : 0xffffffffu;
            const uint32_t hubbubTimer = haveB2 ? rd((b2 + 0x0525u) * 4u) : 0xffffffffu;
            static const char *const sn[11] = {
                "rc_post_hub", "rc_post_vcn", "rc_post_dcn", "rc_post_cg",
                "c2p90_post_hub", "c2p90_post_cg",
                "mm_fault_status", "mm_fault_lo", "mm_fault_hi",
                "dram_state_cntl", "hubbub_timer",
            };
            const uint32_t sv[11] = {
                static_cast<uint32_t>(s3SmRcPostHub), static_cast<uint32_t>(s3SmRcPostVcn),
                static_cast<uint32_t>(rcPostDcn), static_cast<uint32_t>(rcPostCg),
                s3SmC2p90PostHub, c2p90PostCg,
                mf[0], mf[1], mf[2],
                dramState, hubbubTimer,
            };
            rnPublish(this, "s3-smu-probe", sn, sv, 11);
        }
        smuMonitor = {};
        jobLoad = {};
        fanCtrl.odActive = false;
        thermalGov.resetApplied();
        powerStart();
        if (msiSrc) msiSrc->enable();
        if (hpdTimer) hpdTimer->setTimeoutMS(500);
    } else if (smuEnabled && pciCmd != 0xffffu) {
        // Thermal/acoustic failsafe: unhalt SDMA1 (if RLC booted and SDMA0 alive) so the card
        // drops to idle power instead of roaring at 100% activity, and restart od-fan-curve.
        if (fw && fw->gc) {
            uint32_t cgArg = 0, gc1 = 0;
            bootArg("rednavi_gfx_cg", &cgArg, sizeof(cgArg));
            if (cgArg == 1u && ipBase(kRNHwIdGc, &gc1, 1) &&
                (rd((gc1 + 0x4e82u) * 4u) & 0x80000000u) && rd(0x1295u * 4u) == 0x600u) {
                uint32_t cv[5] {};
                rn_gfx_clock_gating(&gpu, cv);
                static const char *const cn[] = {"cgtt_override", "cgcg_cgls_ctrl", "cp_int_cntl", "cp_int_cntl_ring0", "sdma1_f32_cntl"};
                rnPublish(this, "gfx-cg", cn, cv, 5);
            }
        }
        smuMonitor = {};
        jobLoad = {};
        fanCtrl.odActive = false;
        thermalGov.resetApplied();
        powerStart();
    }

    IOLockLock(pmLock);
    if (ok) pmState.markRunning();
    else pmState.markFailed();
    IOLockWakeup(pmLock, &pmWaitEvent, false);
    IOLockUnlock(pmLock);

    const bool darkWake = ok && navi33DpmsEnabled &&
                          !__atomic_load_n(&systemWantsGraphics, __ATOMIC_ACQUIRE);
    setProperty("s3-darkwake", darkWake ? kOSBooleanTrue : kOSBooleanFalse);
    if (darkWake) {
        IOLog("RedNavi: S3 DarkWake (no Graphics capability) - placing displays in DPMS sleep\n");
        dcn321DpmsSet(0u, false);
        if (dcn321Pipe1Active) dcn321DpmsSet(1u, false);
    } else {
        notifyFramebuffersPower(2ul, "s3-fb-wake");
    }
}

void RedNaviProbe::notifyFramebuffersPower(unsigned long targetState, const char *propName) {
    IOService *fbs[2] {};
    uint32_t count = 0u;
    IOService *parents[2] = { this, headNub1 };
    for (uint32_t p = 0; p < 2u && count < 2u; p++) {
        if (!parents[p]) continue;
        OSIterator *it = parents[p]->getChildIterator(gIOServicePlane);
        if (!it) continue;
        while (OSObject *obj = it->getNextObject()) {
            IOService *svc = OSDynamicCast(IOService, obj);
            if (svc && svc->metaCast("IOFramebuffer")) {
                svc->retain();
                fbs[count++] = svc;
                break;
            }
        }
        it->release();
    }

    bool done[2] {};
    uint32_t managed = 0u;
    uint32_t unmanaged = 0u;
    for (uint32_t i = 0; i < count; i++) {
        if (fbs[i]->getProperty("rn-iopm-managed") == kOSBooleanTrue) {
            done[i] = true;
            managed++;
            continue;
        }
        unmanaged++;
        fbs[i]->removeProperty("notify-last-result");
        fbs[i]->setPowerState(targetState, fbs[i]);
    }

    uint32_t acked = 0u;
    uint32_t waitMs = 0u;
    for (; unmanaged > 0u && waitMs < 200u; waitMs++) {
        for (uint32_t i = 0; i < count; i++) {
            if (!done[i] && fbs[i]->getProperty("notify-last-result")) {
                done[i] = true;
                acked++;
            }
        }
        if (acked == unmanaged) break;
        IOSleep(1);
    }
    for (uint32_t i = 0; i < count; i++) {
        fbs[i]->release();
    }

    static const char *const fn[4] = {"count", "managed", "acked", "wait_ms"};
    const uint32_t fv[4] = {count, managed, acked, waitMs};
    rnPublish(this, propName, fn, fv, 4);
    IOLog("RedNavi: FB power %lu (%s): count=%u managed=%u acked=%u wait_ms=%u\n",
          targetState, propName, count, managed, acked, waitMs);
}

IOReturn RedNaviProbe::setPowerState(unsigned long powerStateOrdinal, IOService *) {
    if (!__atomic_load_n(&pmArmed, __ATOMIC_SEQ_CST)) return kIOPMAckImplied;
    if (!s3Enabled || asic != &kRNAsicNavi33 || !inheritPipe) return kIOPMAckImplied;
    if (powerStateOrdinal == 0ul) {
        suspendSystem();
    } else if (pmState.systemState() != rn_pm::SystemState::Running) {
        resumeSystem();
    }
    return kIOPMAckImplied;
}

#endif // REDNAVI_PM_SEQUENCE_H
