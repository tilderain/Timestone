#include "../pch.h"
#include "rollback_unit.h"

#include "rollback.h"
#include "rollback_cleanup.h"
#include "rollback_hooks.h"
#include "rollback_profile.h"
#include "live_benchmark.h"
#include "lag_diagnostics.h"
#include "rollback_resim.h"
#include "rollback_snapshot.h"
#include "rollback_tick.h"
#include "rollback_sound.h"
#include "controller.h"
#include "autotest.h"
#include "mk10utils.h"
#include "netplay.h"
#include "replay.h"

extern void HookLog(const char* fmt, ...);
extern "C" bool FrameStepper_IsBattleSynchronized();
extern "C" bool FrameStepper_IsMatchRestartPending();

static_assert(sizeof(RollbackRegion) <= 64);

bool g_isResimulating = false;
int32_t g_resimulateCurrentFrame = 0;
int32_t g_postResimFrame = -1;
int32_t g_resimReentranceDepth = 0;
int32_t g_restoreRequestedFrame = -1;
int g_f7State = 0;
int32_t g_f7StartFrame = 0;
int g_f7Remaining = 0;

static constexpr uintptr_t PTR_SMAIN = 0x140e177e8;
static int32_t g_requestStart = -1;
static int32_t g_requestEnd = -1;
static uint64_t g_mainInstance = 0;
static RollbackMainMoveFn g_originalMainMove = nullptr;

static bool CanReuseRestoredSnapshot(int32_t frame)
{
    int slotIndex = Rollback_SlotIndex(frame);
    const RollbackSnapshotSlot& slot = g_rollbackSnapshotSlots[slotIndex];
    if (slot.frame != frame || !slot.data || slot.size == 0) {
        return false;
    }

    for (int i = 0; i < slot.regionCount; ++i) {
        const RollbackRegion& region = slot.regions[i];
        if (region.ownerSlot && *(const uint64_t*)region.ownerSlot != (uint64_t)region.ptr)
            return false;
        if (region.expectedVtable &&
            *(const uint64_t*)region.ptr != region.expectedVtable) {
            return false;
        }
    }
    return true;
}

extern "C" void Controller_InjectLocalInput(int32_t, uint32_t);
extern "C" void Controller_InjectRemoteInput(int32_t, uint32_t);
extern "C" void Controller_SilentFrameStart();
extern "C" void Controller_SilentFrameEnd();
extern "C" void Controller_SaveInputHistory();
extern "C" void Controller_TakeBackBegin();
extern "C" void Controller_TakeBackFrame(int32_t);
extern "C" void Controller_TakeBackEnd(int32_t, int32_t);
extern "C" void Controller_RestoreInputHistory();
extern "C" void Controller_DumpOldInputs(const char*);
extern "C" void Controller_ResolveRemoteInput(int32_t);
extern "C" void Rollback_UpdateSnapshotInputs(int32_t, uint32_t, uint32_t);

void Rollback_RequestReSimulate(int32_t startFrame, int32_t endFrame)
{
    if (Netplay_IsActive() &&
        (FrameStepper_IsMatchRestartPending() ||
         !FrameStepper_IsBattleSynchronized())) {
        HookLog("Rollback: dropped re-simulation request during match reset "
                "[%d,%d)\n", startFrame, endFrame);
        return;
    }
    g_requestStart = startFrame;
    g_requestEnd = endFrame;
}

bool Rollback_ConsumeReSimRequest(int32_t& startFrame, int32_t& endFrame)
{
    if (Netplay_IsActive() &&
        (FrameStepper_IsMatchRestartPending() ||
         !FrameStepper_IsBattleSynchronized())) {
        Rollback_ClearPendingReSimulation();
        return false;
    }
    if (g_requestStart < 0) return false;
    startFrame = g_requestStart;
    endFrame = g_requestEnd;
    g_requestStart = -1;
    g_requestEnd = -1;
    return true;
}

void Rollback_ClearPendingReSimulation()
{
    g_requestStart = -1;
    g_requestEnd = -1;
    g_restoreRequestedFrame = -1;
    g_f7State = 0;
    g_f7Remaining = 0;
}

void Rollback_SetMainInstance(uint64_t main)
{
    if (!g_mainInstance) g_mainInstance = main;
}

bool Rollback_CanReSimulate()
{
    return g_mainInstance != 0 && !g_isResimulating;
}

// One per re-simulation: tells a frame played again from the tick it was
// first played in (rollback_rng.cpp, the effect stream).
uint32_t g_resimSerial = 0;

void Rollback_InitReSimulationHooks()
{
    Rollback_InitMainHooks(&g_originalMainMove);
}

void Rollback_ResetReSimulation()
{
    g_mainInstance = 0;
    g_isResimulating = false;
    Rollback_ClearDeferredModelBounds();
    g_resimulateCurrentFrame = 0;
    g_postResimFrame = -1;
    g_resimReentranceDepth = 0;
    Rollback_ClearPendingReSimulation();
    g_f7StartFrame = 0;
}

void Rollback_ReSimulate(int32_t startFrame, int32_t endFrame)
{
    Rollback_RequireCurrentSnapshotLayout();

    if (startFrame >= endFrame) return;
    if (Netplay_IsActive() &&
        (FrameStepper_IsMatchRestartPending() ||
         !FrameStepper_IsBattleSynchronized())) {
        HookLog("Rollback: blocked re-simulation during match reset "
                "[%d,%d)\n", startFrame, endFrame);
        Rollback_ClearPendingReSimulation();
        return;
    }
    if (g_isResimulating) {
        ++g_resimReentranceDepth;
        HookLog("Rollback: ignoring nested re-simulation depth=%d\n",
                g_resimReentranceDepth);
        return;
    }
    if (!g_mainInstance) {
        HookLog("Rollback: cannot re-simulate without sMvc3Main\n");
        return;
    }
    g_resimReentranceDepth = 0;

    LagDiagnosticScope diagnostic(LagMetric::Correction);
    const uint64_t benchmarkStart = LiveBenchmark_BeginResim(endFrame - startFrame, endFrame);
    RollbackProfile profile;
    Profile_BeginRollback(profile, startFrame, endFrame);
    const uint64_t profileStart = Profile_Now();
    Rollback_ClearDeferredModelBounds();
    g_isResimulating = true;
    ++g_resimSerial;
    Replay_RecRollback(startFrame, endFrame); // no-op unless a player's game is being saved

    uint64_t phaseStart = Profile_Now();
    Rollback_PatchSleep(true);
    Rollback_PatchPresent(true);
    Rollback_PatchSwapchain(true);
    Rollback_PatchDrawCalls(true);
    Profile_AddElapsed(&RollbackProfile::patchEnable, phaseStart);

    phaseStart = Profile_Now();
    Controller_SaveInputHistory();
    Controller_TakeBackBegin();
    Profile_AddElapsed(&RollbackProfile::inputHistorySave, phaseStart);

    Rollback_BeginSoundResim(startFrame);
    Rollback_DiscardHeldBattleMessages(startFrame);
    RollbackUnit_SetFrame(startFrame, true);
    Rollback_BeginThemeResim();
    Rollback_RestoreSnapshot(startFrame);
    Rollback_DropDeadSoundTargets();
    const bool reuseStartSnapshot = CanReuseRestoredSnapshot(startFrame);

    for (int32_t frame = startFrame; frame < endFrame; ++frame) {
        LagDiagnosticScope frameDiagnostic(LagMetric::ResimFrame);
        RollbackProfileTimer timer;
        g_resimulateCurrentFrame = frame;
        RollbackUnit_SetFrame(frame, true);
        int slotIndex = Rollback_SlotIndex(frame);
        uint32_t localInput = g_rollbackSnapshotSlots[slotIndex].localInput;
        uint32_t remoteInput = g_rollbackSnapshotSlots[slotIndex].remoteInput;
        if (Netplay_IsActive()) {
            const uint32_t predicted = Controller_GetUsedRemoteInput(frame);
            Controller_ResolveRemoteInput(frame);
            remoteInput = Controller_GetUsedRemoteInput(frame);
            Controller_MarkFrameInputProcessed(frame);
            Replay_RecMisprediction(frame, predicted, remoteInput);
        }
        Rollback_UpdateSnapshotInputs(frame, localInput, remoteInput);
        Controller_SilentFrameStart();
        if(!Netplay_IsActive()) Controller_InjectLocalInput(frame, localInput);
        Controller_InjectRemoteInput(frame, remoteInput);
        timer.Add(&RollbackProfile::frameInput);

        if (frame != startFrame || !reuseStartSnapshot) {
            Rollback_SaveSnapshot(frame);
            Rollback_UpdateSnapshotInputs(frame, localInput, remoteInput);
        }
        timer.Add(&RollbackProfile::frameSnapshot);
        //g_originalMainMove(g_mainInstance);
        {
            LagDiagnosticScope tickDiagnostic(LagMetric::ResimTick);
            Rollback_HeadlessTick(g_mainInstance);
        }
        // TEMPORARY: remove with generator_tail_watch.cpp.
        RollbackUnit_CheckGeneratorTails("after a replayed tick");
        Rollback_DropDeadSoundTargets();
        Rollback_RecordBattlePresentation(frame);
        timer.Add(&RollbackProfile::frameNativeTick,
                  &RollbackProfile::frameNativeTickMax);
        Controller_SilentFrameEnd();
        if (Netplay_IsActive()) {
            Controller_RecordFrameChecksum(frame);
            uint32_t checksum = 0;
            if (Controller_GetFrameChecksum(frame, &checksum))
                AutoTest_OnResimFrame(frame, checksum);
        }
        Replay_TraceFrame(frame, true); // no-op unless a command line's replay is traced
        Controller_LogReSimFrame(frame);
        Controller_TakeBackFrame(frame);
        timer.Add(&RollbackProfile::frameInputEnd);
        timer.Finish();
    }

    Controller_DumpOldInputs("post-loop-pre-restore");
    // TEMPORARY, this and the one at the end: remove with generator_tail_watch.cpp.
    // Every report so far is the first drawn tick after replayed ticks, and
    // what follows here runs between the two.
    RollbackUnit_CheckGeneratorTails("after the LAST replayed tick's bookkeeping, before the replay's clean-up");

    phaseStart = Profile_Now();
    Controller_RestoreInputHistory();
    Controller_TakeBackEnd(startFrame, endFrame);
    Profile_AddElapsed(&RollbackProfile::inputHistoryRestore, phaseStart);
    uint64_t main = *(uint64_t*)_addr(PTR_SMAIN);
    phaseStart = Profile_Now();
    if (main) Rollback_ResyncMainTiming(main);
    Profile_AddElapsed(&RollbackProfile::timingResync, phaseStart);
    g_isResimulating = false;
    RollbackUnit_SetFrame(endFrame, false);
    Rollback_EndSoundResim();
    Rollback_EndThemeResim();
    Rollback_FlushDeferredModelBounds();

    // Fix the swapped in character position on the hud after a resim
    Rollback_SyncActiveCharacterUi();

    phaseStart = Profile_Now();

    // "Fix" characters being invisible after resim
    Rollback_SyncActiveCharacterVisibility();
    Profile_AddElapsed(&RollbackProfile::cutinRepair, phaseStart);

    phaseStart = Profile_Now();
    Rollback_PatchSleep(false);
    Rollback_PatchPresent(false);
    Rollback_PatchSwapchain(false);
    Rollback_PatchDrawCalls(false);
    Profile_AddElapsed(&RollbackProfile::patchDisable, phaseStart);
    Profile_EndRollback(profile, profileStart);
    Profile_Dump(profile);
    LiveBenchmark_EndResim(benchmarkStart);
    RollbackUnit_CheckGeneratorTails("after the replay's CLEAN-UP (sound, theme, deferred model bounds, HUD), before the drawn tick");
}
