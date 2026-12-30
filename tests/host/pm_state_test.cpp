// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7 and RedNavi contributors
#include "pm_state.h"

#include <stdio.h>
#include <stdlib.h>

static int g_fails = 0;

#define CHECK(cond, msg)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg);\
            g_fails++;                                                     \
        }                                                                  \
    } while (0)

static void testInitialState() {
    rn_pm::Controller c;
    CHECK(c.systemState() == rn_pm::SystemState::Running, "initial Running");
    CHECK(c.isRunning(), "isRunning true");
    CHECK(c.isHeadAwake(0), "head 0 awake");
    CHECK(c.isHeadAwake(1), "head 1 awake");
    CHECK(!c.isHeadAwake(2), "out-of-range head not awake");
    CHECK(!c.stagedQuarantineGuard(0), "head 0 guard off");
    CHECK(!c.stagedQuarantineGuard(1), "head 1 guard off");
    CHECK(c.activeSubmits() == 0u, "0 active submits");
}

static void testNormalSubmitAndQuiesceLifecycle() {
    rn_pm::Controller c;
    CHECK(c.tryEnterSubmit() == rn_pm::SubmitGate::Allow, "enter 1");
    CHECK(c.tryEnterSubmit() == rn_pm::SubmitGate::Allow, "enter 2");
    CHECK(c.activeSubmits() == 2u, "2 active submits");

    CHECK(c.beginQuiesce(), "Running -> Quiescing");
    CHECK(!c.beginQuiesce(), "double beginQuiesce rejected");
    CHECK(!c.canCompleteQuiesce(), "cannot complete with active submits");
    CHECK(!c.markSuspended(false), "markSuspended rejected while active");
    CHECK(c.stagedQuarantineGuard(0), "guard armed during Quiescing");
    CHECK(c.stagedQuarantineGuard(1), "guard armed head 1 during Quiescing");

    // New submit arriving during Quiescing must wait
    CHECK(c.tryEnterSubmit() == rn_pm::SubmitGate::WaitForResume, "submit waits during Quiescing");
    c.noteWaiterEnter();
    CHECK(c.waitingSubmits() == 1u, "1 waiter tracked");

    // Active submits drain
    CHECK(!c.exitSubmit(), "1 remaining -> do not wake yet");
    CHECK(c.exitSubmit(), "0 remaining -> wake quiesce");
    CHECK(c.canCompleteQuiesce(), "quiesce now complete");
    CHECK(c.markSuspended(false), "Quiescing -> Suspended");
    CHECK(c.isSuspendedOrFailed(), "isSuspendedOrFailed true");

    // Submit during Suspended waits
    CHECK(c.tryEnterSubmit() == rn_pm::SubmitGate::WaitForResume, "submit waits during Suspended");

    // Resume path
    CHECK(c.beginResume(), "Suspended -> Resuming");
    CHECK(c.tryEnterSubmit() == rn_pm::SubmitGate::WaitForResume, "submit waits during Resuming");
    CHECK(c.stagedQuarantineGuard(0), "guard still armed during Resuming");
    CHECK(c.markRunning(), "Resuming -> Running");

    // Waiter wakes and succeeds
    c.noteWaiterExit();
    CHECK(c.waitingSubmits() == 0u, "0 waiters");
    CHECK(!c.stagedQuarantineGuard(0), "guard disarmed on Running");
    CHECK(c.tryEnterSubmit() == rn_pm::SubmitGate::Allow, "submit allowed after resume");
    CHECK(!c.exitSubmit(), "exit while Running does not signal quiesce");

    CHECK(c.stats().suspendStarts == 1u, "1 suspendStart");
    CHECK(c.stats().suspendCompletes == 1u, "1 suspendComplete");
    CHECK(c.stats().resumeStarts == 1u, "1 resumeStart");
    CHECK(c.stats().resumeCompletes == 1u, "1 resumeComplete");
    CHECK(c.stats().submitWaits == 3u, "3 submitWaits");
}

static void testQuiesceAbortRollback() {
    rn_pm::Controller c;
    CHECK(c.tryEnterSubmit() == rn_pm::SubmitGate::Allow, "enter");
    CHECK(c.beginQuiesce(), "beginQuiesce");
    CHECK(c.abortQuiesce(), "Quiescing -> Running rollback");
    CHECK(!c.abortQuiesce(), "second abort rejected");
    CHECK(c.isRunning(), "back to Running");
    CHECK(c.stats().quiesceAborts == 1u, "1 abort counted");
    CHECK(!c.exitSubmit(), "original submit exits cleanly");
    CHECK(c.activeSubmits() == 0u, "activeSubmits 0");
}

static void testForcedSuspendAndResumeFailure() {
    rn_pm::Controller c;
    CHECK(c.tryEnterSubmit() == rn_pm::SubmitGate::Allow, "stuck submit");
    CHECK(c.beginQuiesce(), "beginQuiesce");
    CHECK(c.markSuspended(true), "forced suspend after drain timeout");
    CHECK(c.beginResume(), "beginResume");
    c.markFailed();
    CHECK(c.systemState() == rn_pm::SystemState::Failed, "Failed state");
    CHECK(c.tryEnterSubmit() == rn_pm::SubmitGate::RejectFailed, "submits fail fast");
    CHECK(c.stagedQuarantineGuard(0), "guard stays armed in Failed");
    CHECK(!c.markRunning(), "cannot markRunning from Failed");
    CHECK(c.stats().resumeFailures == 1u, "1 failure counted");
}

static void testDpmsPerHeadQuarantineGuard() {
    rn_pm::Controller c;
    c.setHeadAwake(0, false);
    CHECK(c.stagedQuarantineGuard(0), "head 0 sleeping -> guard armed");
    CHECK(!c.stagedQuarantineGuard(1), "head 1 still awake -> guard off");
    c.recordQuarantineGuardHit(0);
    c.setHeadAwake(0, false); // idempotent: no extra count
    CHECK(c.stats().dpmsSleepCount[0] == 1u, "idempotent sleep count");

    c.setHeadAwake(1, false);
    CHECK(c.stagedQuarantineGuard(1), "head 1 sleeping -> guard armed");
    c.setHeadAwake(0, true);
    CHECK(!c.stagedQuarantineGuard(0), "head 0 awake -> guard off");
    CHECK(c.stagedQuarantineGuard(1), "head 1 still sleeping");
    c.setHeadAwake(1, true);
    CHECK(!c.stagedQuarantineGuard(1), "both awake");
    CHECK(c.stats().dpmsWakeCount[0] == 1u && c.stats().dpmsWakeCount[1] == 1u, "both wake counts 1");
    CHECK(c.stats().quarantineGuardHits[0] == 1u, "guard hit counted");
}

int main() {
    testInitialState();
    testNormalSubmitAndQuiesceLifecycle();
    testQuiesceAbortRollback();
    testForcedSuspendAndResumeFailure();
    testDpmsPerHeadQuarantineGuard();
    if (g_fails == 0) {
        printf("pm_state_test: ALL PASS\n");
        return 0;
    }
    fprintf(stderr, "pm_state_test: %d FAILURE(S)\n", g_fails);
    return 1;
}
