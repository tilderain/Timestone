#pragma once
#include <cstddef>
#include <cstdint>

// Snapshot ring capacity, not the configured rollback depth.
// Keep aligned with NET_HISTORY_SIZE and large enough for retained corrections.
static constexpr int ROLLBACK_WINDOW = 16;
// Slots past the ring for snapshots that are kept until they are let go: a
// replay's rewind points (replay.cpp). A pinned frame's snapshot is saved to
// and restored from its own slot instead of the ring's; nothing is pinned in
// a match being played, and every frame then maps to the ring exactly as
// before. With the ring they must fit the 32 lease bits of rollback_unit.cpp.
static constexpr int ROLLBACK_PINNED = 16;
static constexpr int ROLLBACK_SLOTS = ROLLBACK_WINDOW + ROLLBACK_PINNED;
inline int32_t g_rollbackPinnedFrames[ROLLBACK_PINNED] = {
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
inline int g_rollbackPinnedCount = 0;
// The slot a frame's snapshot lives in.
inline int Rollback_SlotIndex(int32_t frame)
{
    if (g_rollbackPinnedCount) {
        for (int i = 0; i < ROLLBACK_PINNED; ++i)
            if (g_rollbackPinnedFrames[i] == frame) return ROLLBACK_WINDOW + i;
    }
    int slot = frame % ROLLBACK_WINDOW;
    return slot < 0 ? slot + ROLLBACK_WINDOW : slot;
}
// Game thread. Pin before saving the frame; false when every slot is taken.
// Letting go drops the snapshot and what it holds on to.
bool Rollback_PinFrame(int32_t frame);
void Rollback_UnpinFrame(int32_t frame);
// A snapshot of exactly this frame can be restored.
bool Rollback_HasSnapshot(int32_t frame);

// Resimulation state used by input overrides, hooks, and diagnostics.
extern bool    g_isResimulating;
extern int32_t g_resimulateCurrentFrame;
extern int32_t g_resimReentranceDepth;

// Post-resimulation live-frame marker set by the main move hook; -1 when inactive.
extern int32_t g_postResimFrame;

// Requested snapshot frame, consumed by the main move hook; -1 when idle.
extern int32_t g_restoreRequestedFrame;

// F7 rollback diagnostic state machine.
extern int g_f7State;
extern int32_t g_f7StartFrame;
extern int g_f7Remaining;

// Schedule desync capture through frame + 15; ignore an already pending trigger.
extern "C" void Rollback_NotifyDesyncTriggered(int32_t frame);

// Cancel the pending desync capture.
extern "C" void Rollback_ClearPendingDesyncCapture();

// Process capture on the game thread. Returns true while waiting or retrying.
extern "C" bool Rollback_ProcessDesyncDelay(int32_t currentFrame);

// Force native online/replay fixed-timing and job-control setup.
bool Rollback_PatchNativeNetplayDeterminism();
// Apply native job-control settings; HitSolver also needs the inline patch.
void Rollback_DisableGameplayParallelism();
// Apply fixed timing and job controls at the game-thread netplay boundary.
void Rollback_ApplyNetplayDeterminism();

// Override the online predicate only for selected callers during custom netplay.
void Rollback_InitOnlineBattleHook();

// Clear or flush model-bounds work deferred during resimulation.
void Rollback_ClearDeferredModelBounds();
// A restore took X-Factor away from a character without the game's own end of
// it running. Puts back what that would have: the outline stencil and, when
// the dark pulse was going, its colour jobs and the material colours.
void Rollback_EndStaleXFactorPresentation(uint64_t character, bool pulse);
void Rollback_FlushDeferredModelBounds();

// Queue, consume, or cancel resimulation requests for the main game thread.
void Rollback_RequestReSimulate(int32_t startFrame, int32_t endFrame);
// Carries out a correction asked for after the frame's pacing wait, inside
// the sMain::move hook: plays the frames again, takes the current frame's
// snapshot anew, and repeats the part of sMain::move the game state depends
// on. False if there was nothing to play again.
bool Rollback_CorrectAtFrameStart();
bool Rollback_ConsumeReSimRequest(int32_t& startFrame, int32_t& endFrame);
void Rollback_ClearPendingReSimulation();
void Rollback_SetMainInstance(uint64_t main);

// Install rollback movement hooks.
void Rollback_InitHooks();
// Force HitSolver's in-place coalesce/sort path instead of worker buckets.
bool Rollback_PatchHitSolverAlwaysInline();
bool Rollback_PatchAbilityChecks();
bool Rollback_PatchGameConfigRefresh();
// Skip native UI initialization blocks when their allocations fail.
void Rollback_PatchBattleUiAllocationFailure();
// Install native-object null/type checks and resimulation filters.
void Rollback_InitNativeNullGuards();
// Skip the scan for already-released stream sources (opt_sound_stream.cpp).
void OptSoundStream_Init();
// Resolve queued damage voice groups to their pain clips (pain_voice.cpp).
void PainVoice_Init();
bool PainVoice_IsEnabled();
bool PainVoice_SetEnabled(bool enabled); // false when Timestone.ini could not be written

// Capture the configured regions and subsystem state for this frame.
void Rollback_SaveSnapshot(int32_t frame);

// Replace a saved frame's remote input when a late packet arrives.
void Rollback_UpdateRemoteInput(int32_t frame, uint32_t input);

// Restore the snapshot saved for this frame.
void Rollback_RestoreSnapshot(int32_t frame);

// Restore startFrame, then run headless ticks for [startFrame, endFrame).
// Each replayed frame's snapshot is taken anew, reusing the start snapshot when valid.
void Rollback_ReSimulate(int32_t startFrame, int32_t endFrame);
// False until the first live tick after a reset has registered the game.
bool Rollback_CanReSimulate();

// While set, a live tick neither paces itself nor draws: the whole native
// frame runs, exactly as a drawn one, and nothing is presented. A spectator
// catches up with a match this way (several ticks per drawn frame).
void Rollback_SetUndrawnLiveTicks(bool enabled);
// The next paced frame starts this many whole frame times later than it
// would have: the picture before it stays up that much longer.
void Rollback_DelayNextFrame(int frames);

// Release rollback slot storage and reset tracking; preserve snapdump history.
void Rollback_FreeSnapshots();
// For the memory line: what the rollback snapshots hold, by owner. Call it on
// the game thread (the one that saves them); it takes no lock.
void Rollback_DescribeHeldMemory(char* out, size_t size);

// Run the selected gameplay pipeline without native rendering or frame pacing.
void Rollback_HeadlessTick(uint64_t sMvc3Main);

// Currently a no-op; the Sleep call-site patching body is disabled.
void Rollback_PatchSleep(bool enable);

// Currently a no-op; the Present call-site patching body is disabled.
void Rollback_PatchPresent(bool enable);

// Currently a no-op; the swapchain call-site patching body is disabled.
void Rollback_PatchSwapchain(bool enable);

// Currently a no-op; the draw call-site patching body is disabled.
void Rollback_PatchDrawCalls(bool enable);
