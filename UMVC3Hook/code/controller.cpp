// Native input hooks and frame-indexed netplay input scheduling.
// Exchange button-remapped input before character-specific processing;
// predict missing remote input and replay frames when confirmation differs.
#include <cmath>
#include "../pch.h"
#include "controller.h"
#include "environment_log.h"
#include "input_latch.h"
#include "input_suggest.h"
#include "skip_press.h"
#include "escmenu_imgui.h"
#include "lobby_flow.h"
#include "lag_diagnostics.h"
#include "mk10utils.h"
#include "netplay.h"
#include "rollback.h"
#include "rollback_sound.h"
#include "rollback_diagnostics.h"
#include "rollback_profile.h"
#include "autotest.h"
#include "framestepper.h"
#include "frame_pacing.h"
#include "input_drop_check.h"
#include "frame_schedule.h"
#include "gameplay_hooks.h"
#include "spectate.h"
#include "replay.h"
#include <atomic>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <dinput.h>
#include "LaunchMenu.h"

extern void HookLog(const char* fmt, ...);

extern "C" bool Rollback_GetSnapshotInputs(int32_t frame, uint32_t* outLocal, uint32_t* outRemote);
extern "C" void Rollback_UpdateSnapshotInputs(int32_t frame, uint32_t localInput, uint32_t remoteInput);
extern "C" void Rollback_NotifyDesyncTriggered(int32_t frame);
extern "C" uint32_t FrameStepper_GetBattleGeneration();

static constexpr bool INPUT_PROVENANCE_TRACE = false;
// Prediction waits and their popup checks all run on the game thread.
static bool g_predictionBudgetExhausted = false;
static uint64_t g_predictionBudgetExhaustedSince = 0;

// One line in the log for every hold of a quarter second or more, and one
// every five seconds while a hold lasts (LogInputHold).
static void BeginInputHold();
static void LogInputHold(uint64_t since, bool ended);
static constexpr uint64_t INPUT_HOLD_LOG_MS = 250;

static void ClearPredictionBudgetExhausted()
{
    if (g_predictionBudgetExhausted &&
        GetTickCount64() - g_predictionBudgetExhaustedSince >= INPUT_HOLD_LOG_MS)
        LogInputHold(g_predictionBudgetExhaustedSince, true);
    g_predictionBudgetExhausted = false;
    g_predictionBudgetExhaustedSince = 0;
}

static void SetPredictionBudgetExhausted()
{
    if (!g_predictionBudgetExhausted) {
        g_predictionBudgetExhausted = true;
        g_predictionBudgetExhaustedSince = GetTickCount64();
        BeginInputHold();
    }
}

extern "C" bool Controller_IsPredictionBudgetExhausted()
{
    return g_predictionBudgetExhausted;
}

extern "C" bool Controller_ShouldShowPredictionBudgetExhausted()
{
    if (!Controller_IsPredictionBudgetExhausted())
        return false;
    const uint64_t since = g_predictionBudgetExhaustedSince;
    return since != 0 && GetTickCount64() - since >= 4000;
}

static void TraceInputPacket(const char* marker, const char* path, int32_t localFrame,
                             const InputPacket& packet, uint16_t validMask,
                             uint16_t acceptedMask, uint16_t changedMask,
                             uint16_t priorConfirmedMask)
{
    if (!INPUT_PROVENANCE_TRACE) return;

    char inputs[NET_HISTORY_SIZE * 11 + 1] = {};
    size_t offset = 0;
    for (size_t i = 0; i < NET_HISTORY_SIZE && offset < sizeof(inputs); ++i) {
        int written = std::snprintf(inputs + offset, sizeof(inputs) - offset,
                                    "%s%08X", i ? "," : "", packet.inputs[i]);
        if (written < 0 || (size_t)written >= sizeof(inputs) - offset) break;
        offset += (size_t)written;
    }

    HookLog("%s path=%s local=%d start=%d end=%d flags=%u valid=%04X "
            "accepted=%04X changed=%04X priorConfirmed=%04X inputs=%s\n",
            marker, path, localFrame, (int32_t)packet.start_frame,
            (int32_t)packet.start_frame + (int32_t)NET_HISTORY_SIZE - 1,
            packet.flags, validMask, acceptedMask, changedMask,
            priorConfirmedMask, inputs);
}

// ---------------------------------------------------------------------------
// Addresses
// ---------------------------------------------------------------------------
static constexpr uintptr_t ADDR_GET_CURRENT_INPUT        = 0x1402B3700;
static constexpr uintptr_t ADDR_PAD_SLOT_READ_DEVICE     = 0x140514B90;
static constexpr uintptr_t ADDR_PAD_POLL_ALL_SLOTS       = 0x140514570;
static constexpr uintptr_t ADDR_XINPUT_TO_GAME_MASK      = 0x1405111B0;
static constexpr uintptr_t ADDR_PAD_SLOT_POST_READ       = 0x1405146A0;
static constexpr uintptr_t ADDR_INPUT_AUTOREPEAT         = 0x140514F20;
static constexpr uintptr_t ADDR_PAD_GET_VIB_MOTOR        = 0x140510620;
static constexpr uintptr_t ADDR_PAD_VIB_PROCESS          = 0x140514D90;
static constexpr uintptr_t ADDR_PAD_CHECK_STOP_VIB       = 0x140514ED0;
static constexpr uintptr_t ADDR_KEYBOARD_TO_GAME_MASK    = 0x1402B2FA0;
static constexpr uintptr_t ADDR_PAD_GET_INSTANCE         = 0x140001B00;
static constexpr uintptr_t ADDR_MVC3_MGR_GET_INSTANCE    = 0x140001AF0;
static constexpr uintptr_t ADGR_MGR_GET_PLAYER_CHAR      = 0x14025AC40;
static constexpr uintptr_t ADDR_METHOD_3D00              = 0x1402B3D00;

// Native character-input processing and remapping.
static constexpr uintptr_t ADDR_PROCESS_FRAME_INPUT       = 0x14002DD60;
static constexpr uintptr_t ADDR_IS_GAMEPLAY_ACTIVE        = 0x14002DCE0;
static constexpr uintptr_t ADDR_BUTTON_REMAP              = 0x14002DA30;
static constexpr uintptr_t ADDR_OPENING_REMAP_RETURN      = 0x14000650C;
static constexpr uintptr_t ADDR_SWAP_LR_IF_FACE_LEFT      = 0x14002E560;
static constexpr uintptr_t ADDR_CPU_INPUT_SWAP_RETURN     = 0x14002DE57;
// Character team index: 0 = P1, 1 = P2.
static constexpr uintptr_t ADDR_GET_TEAM_INDEX            = 0x140004AC0;

// Hold the intro until the netplay battle barrier releases.
static constexpr uintptr_t ADDR_STEP_INTRO                 = 0x140007D90;
// Derive fight clocks from the shared netplay frame.
static constexpr uintptr_t ADDR_STEP_FIGHTING              = 0x140007080;
// Winner outro and result-screen flow.
static constexpr uintptr_t ADDR_STEP_RESULT8               = 0x14000A990;
static constexpr uintptr_t ADDR_STEP_RESULT9_10_11         = 0x14000A3B0;
static constexpr uintptr_t ADDR_PAD_RAW_INPUT              = 0x1402B3B80;
static constexpr uintptr_t ADDR_PAD_UNIT_FLAGS             = 0x140001A70;

// Character manager singleton (for desync checksum traversal)
static constexpr uintptr_t PTR_SCHARACTER                  = 0x140d44a70;

// ---------------------------------------------------------------------------
// Original function pointers (MinHook trampolines)
// ---------------------------------------------------------------------------
static GetsCurrentInput_withSOCD_t oGetsCurrentInput_withSOCD = nullptr;
static padSlotReadDevice_t         opadSlotReadDevice         = nullptr;
static padPollAllSlots_t           opadPollAllSlots           = nullptr;
static xinputToGameMask_t          oxinputToGameMask          = nullptr;
static padSlotPostReadProcess_t    opadSlotPostReadProcess    = nullptr;
static inputAutoRepeatTimerProcess_t oinputAutoRepeatTimerProcess = nullptr;

static void(__fastcall* oprocessFrameInput)(uint64_t cChrInput) = nullptr;
static uint32_t(__fastcall* obuttonRemap)(uint64_t playerIndex, uint32_t input,
                                          uint8_t alternateMap) = nullptr;
static uint32_t(__fastcall* oswapLRIfFaceLeft)(uint64_t cChrInput,
                                               uint32_t input) = nullptr;
static uint32_t g_openingMembers[2] = {};
static bool g_openingMembersValid = false;

// ===========================================================================
// Native-style input helpers
// ===========================================================================
namespace ControllerDecomp {

static uint32_t keyboardToGameMask(uint64_t sPad)
{
    typedef uint64_t(__fastcall* method_3D00_t)(uint64_t, uint32_t, uint32_t);
    static method_3D00_t fn3D00 = (method_3D00_t)_addr(ADDR_METHOD_3D00);

    uint32_t r = 0;

    // Arrow keys.
    if (fn3D00(sPad, 0x28, 0)) r |= IN_DOWN;
    if (fn3D00(sPad, 0x26, 0)) r |= IN_UP;
    if (fn3D00(sPad, 0x25, 0)) r |= IN_LEFT;
    if (fn3D00(sPad, 0x27, 0)) r |= IN_RIGHT;

    // Keyboard action bindings.
    if (fn3D00(sPad, 0x41, 0)) r |= IN_X;       // A: Light
    if (fn3D00(sPad, 0x53, 0)) r |= IN_Y;       // S: Medium
    if (fn3D00(sPad, 0x44, 0)) r |= IN_B;       // D: Heavy
    if (fn3D00(sPad, 0x5A, 0)) r |= IN_X;       // Z: Light
    if (fn3D00(sPad, 0x58, 0)) r |= IN_Y;       // X: Medium
    if (fn3D00(sPad, 0x43, 0)) r |= IN_B;       // C: Heavy
    if (fn3D00(sPad, 0x46, 0)) r |= IN_A;       // F: Special
    if (fn3D00(sPad, 0x51, 0)) r |= IN_LB;      // Q: Assist 1
    if (fn3D00(sPad, 0x57, 0)) r |= IN_RB;      // W: Assist 2

    // Enter/A and Backspace/B use the native menu masks.
    if (fn3D00(sPad, 0x0D, 0))
        r |= (uint32_t)((uint64_t(__fastcall*)(uint64_t))_addr(0x140001A70))(sPad);
    if (fn3D00(sPad, 0x41, 0))
        r |= (uint32_t)((uint64_t(__fastcall*)(uint64_t))_addr(0x140001A70))(sPad);

    if (fn3D00(sPad, 0x08, 0))
        r |= (uint32_t)((uint64_t(__fastcall*)(uint64_t))_addr(0x140001A50))(sPad);
    if (fn3D00(sPad, 0x42, 0))
        r |= (uint32_t)((uint64_t(__fastcall*)(uint64_t))_addr(0x140001A50))(sPad);

    // Modifiers and menu keys.
    if (fn3D00(sPad, 0xA2, 0)) r |= IN_LB;      // L-Ctrl
    if (fn3D00(sPad, 0xA0, 0)) r |= IN_LT;      // L-Shift
    if (fn3D00(sPad, 0xA4, 0)) r |= IN_L3;      // L-Alt
    if (fn3D00(sPad, 0xA3, 0)) r |= IN_RB;      // R-Ctrl
    if (fn3D00(sPad, 0xA1, 0)) r |= IN_RT;      // R-Shift
    if (fn3D00(sPad, 0xA5, 0)) r |= IN_R3;      // R-Alt
    if (fn3D00(sPad, 0x09, 0)) r |= IN_BACK;    // Tab
    if (fn3D00(sPad, 0x1B, 0)) r |= IN_START;   // Esc

    return r;
}

} // namespace ControllerDecomp

// Resolves simultaneous opposing direction bits (input_suggest_logic.h, where
// the input suggestion's prediction shares it).
using InputSuggestLogic::ApplySOCD;

static bool IsGameProcessForeground()
{
    HWND foreground = GetForegroundWindow();
    if (!foreground)
        return false;

    DWORD processId = 0;
    GetWindowThreadProcessId(foreground, &processId);
    return processId == GetCurrentProcessId();
}

// ===========================================================================
// Netplay input history and absolute-frame schedules.
// Ring slots use frame % RING_SIZE; frame tags distinguish reused slots.
// ===========================================================================
static constexpr int RING_SIZE      = 256;
static constexpr int MAX_HISTORY    = NET_HISTORY_SIZE;

static uint32_t  g_oldInputs[MAX_HISTORY];     // Legacy capture history, not the delay schedule.

// Delay changes affect new captures, not the frame labels of queued input.
static uint32_t  g_scheduledLocalInput[RING_SIZE];
static int32_t   g_scheduledLocalFrame[RING_SIZE];

// Remote input on the shared frame timeline, tagged by g_confirmedFrame.
static uint32_t  g_receivedInput[RING_SIZE];

// Absolute frame tags prevent stale ring-slot reads.
static int32_t   g_confirmedFrame[RING_SIZE];

// Prediction frame tags, also used to suppress duplicate logs.
static int32_t   g_predictedFrame[RING_SIZE];

// Raw physical input for offline replay: [player][frame % RING_SIZE].
static uint32_t  g_rawLocalInput[2][RING_SIZE];

// Final character input for diagnostics and offline replay, not the netplay wire format.
static uint32_t  g_recordedGameInput[2][RING_SIZE];

// Input delay, prediction window, and scheduled setting changes.
static int32_t   g_delayFrames     = 3;
static int32_t   g_pendingDelayFrames = -1;
static int32_t   g_pendingDelayEffectiveFrame = -1;
static int32_t   g_rollbackFrames  = kNetplayRollbackFrames;
static int32_t   g_pendingRollbackFrames = -1;
static int32_t   g_pendingRollbackEffectiveFrame = -1;

// The opponent's newest input suggestion (input_suggest.h): what their input
// will probably be from `target` on. It stands in for "the same as before"
// when a frame at or past its target is predicted, until the real input for
// its target arrives. It never confirms anything.
static struct RemoteSuggestion {
    bool valid;
    int32_t target;
    uint32_t input;
} g_remoteSuggestion;
// The last few, for the game summary's count of how many were right: the
// real input for one often arrives in the same batch as the next suggestion.
static struct { int32_t target; uint32_t input; } g_suggestionsToCheck[8];
static uint32_t g_suggestionsToCheckNext = 0;

// The frames a game starts on with neutral input on both sides, for which no
// packet is needed. Each player has their own input delay, so this cannot
// follow the local one: both sides must agree on which frames these are.
// Nothing is captured before them, so whatever the delay, the first input
// either side queues is for a later frame.
static int32_t NeutralStartFrames()
{
    return kMaxInputDelay + g_rollbackFrames;
}

static bool IsFrameConfirmed(int32_t frame)
{
    if (frame < 0) return false;
    // A spectator only ever simulates frames whose inputs are final.
    if (Spectate_IsViewing()) return true;
    // Both peers use neutral startup input; no packet is needed to confirm it.
    if (frame <= NeutralStartFrames()) return true;
    return g_confirmedFrame[frame % RING_SIZE] == frame;
}

extern "C" bool Controller_IsFrameConfirmed(int32_t frame)
{
    return IsFrameConfirmed(frame);
}

// Whether the selected remote input was predicted.
static bool      g_predictedInput[RING_SIZE];

// Selected remote input, compared with received input to find rollback conflicts.
static uint32_t  g_usedRemoteInput[RING_SIZE];

// Input used by the last simulation of each frame, independent of later selection changes.
static uint32_t  g_processedRemoteInput[RING_SIZE];
static int32_t   g_processedRemoteFrame[RING_SIZE];

// Executed local input for diagnostics and resimulation fallback.
static uint32_t  g_recordedLocalInput[RING_SIZE];
// Last frame the intro ran on in this game, -1 before it (see IsIntroQuietFrame).
static int32_t   g_introLastFrame = -1;

// Shared logical frame, read from the native sReplay cursor.
static int32_t   g_netFrameCount   = -1;
static uint32_t  g_localPending    = 0;   // accumulator, ORed across team chars
static bool g_preRenderInputReady = false;
// Controller_OnFrameStart decided this frame and its second look
// (Controller_ResolveInputAtFrameStart) is still to come. Kept apart from
// g_preRenderInputReady, which the send clears: since 2026-12-17 the send
// comes before the second look, and on that flag the second look was skipped
// on every frame of the fight (0.6.105 and 0.6.106).
static bool g_frameStartLookDue = false;

// The frame whose deadline g_readDeadlineQpc is (NoteReadOffset).
static int64_t g_readDeadlineQpc = 0;
static int32_t g_readDeadlineFrame = -1;
// The local player's input as read once a frame, after the pads and the keyboard
// (CaptureLocalInputAtPadRead), for the frame it was read in.
struct PadCapture {
    int32_t frame = -1;
    uint32_t input = 0;
};
static PadCapture g_padCapture;
// Whether the once-a-frame read is being called at all (keyboard_input.cpp's
// hook of sKeyboard::move): said once in a game's summary if it is not.
static bool g_localCaptureCalled = false;
// The last frame a CPU-played local character brought its own input.
static int32_t g_cpuInputFrame = -1000;
// The input history last sent and the frame it was sent in. A frame whose
// input left early (at the pad read, or before rendering) has nothing more to
// send at its end; its checksum goes with the next frame's packet.
static int32_t g_publishedFrame = -1;
static uint32_t g_publishedGeneration = 0;
static uint32_t g_publishedStartFrame = 0;
static uint32_t g_publishedInputs[MAX_HISTORY] = {};

// Newest received remote input; fallback when prediction finds no earlier confirmation.
static int32_t   g_lastRemoteFrame = -1;
static uint32_t  g_lastRemoteInput = 0;

// ---------------------------------------------------------------------------
// Per-frame character checksums and desync status.
// ---------------------------------------------------------------------------
bool     g_desyncDetected     = false;
bool     g_desyncSeen         = false;
int32_t  g_desyncFrame        = -1;
uint32_t g_desyncLocalCS      = 0;
uint32_t g_desyncRemoteCS     = 0;

static uint32_t  g_localChecksum[RING_SIZE];
static uint32_t  g_localChecksumParts[RING_SIZE][4];
static uint32_t  g_localChecksumRng[RING_SIZE][6];
static uint32_t  g_remoteChecksum[RING_SIZE];
static int32_t   g_localChecksumFrame[RING_SIZE];
static int32_t   g_remoteChecksumFrame[RING_SIZE];
static bool      g_localChecksumConfirmed[RING_SIZE];
static uint32_t  g_localChecksumRemoteInput[RING_SIZE];
static int32_t   g_localChecksumAdvertisedFrame[RING_SIZE];
static int32_t   g_desyncChecked[RING_SIZE];   // frame number when checksum was compared, -1 = unchecked
static bool      g_desyncMismatch[RING_SIZE];  // true if that frame exceeded threshold

static constexpr uint32_t DESYNC_THRESHOLD         = 0;
// Skip transient startup state before comparing checksums.
static constexpr int32_t  DESYNC_SKIP_FRAMES       = 50;
static constexpr int32_t  DESYNC_CONSECUTIVE_MIN   = 1;

static void ResetDesyncDetection()
{
    g_desyncDetected = false;
    g_desyncSeen = false;
    g_desyncFrame = -1;
    g_desyncLocalCS = 0;
    g_desyncRemoteCS = 0;
    std::memset(g_localChecksum, 0, sizeof(g_localChecksum));
    std::memset(g_remoteChecksum, 0, sizeof(g_remoteChecksum));
    std::memset(g_localChecksumFrame, 0xFF, sizeof(g_localChecksumFrame));
    std::memset(g_remoteChecksumFrame, 0xFF, sizeof(g_remoteChecksumFrame));
    std::memset(g_localChecksumConfirmed, 0, sizeof(g_localChecksumConfirmed));
    std::memset(g_localChecksumRemoteInput, 0,
                sizeof(g_localChecksumRemoteInput));
    std::memset(g_localChecksumAdvertisedFrame, 0xFF,
                sizeof(g_localChecksumAdvertisedFrame));
    std::memset(g_desyncChecked, 0xFF, sizeof(g_desyncChecked));
    std::memset(g_desyncMismatch, 0, sizeof(g_desyncMismatch));
}

// ---------------------------------------------------------------------------
// Time sync: keeps the two games at the same frame at the same moment.
//
// A game that runs ahead of the other receives every remote input late and
// rolls back for it, while the game behind receives input early and never
// rolls back: the one-sided rollback. Nothing brings the two back together by
// itself; every hitch one side has stays as an offset.
//
// Each input packet carries the sender's frame clock at the instant it left
// (frame + fraction, netplay.cpp). On arrival the receiver compares it with
// its own clock at that instant; smoothed, that is its "lead": by how much
// its clock is past the frames it is being sent. The lead also holds the
// network delay, which neither side can tell from a clock offset, but both
// sides see that same delay. So each side sends its lead to the other, and
// half the difference of the two is the frame advantage: the clock offset,
// with the network delay (and any error in measuring it) cancelled out. It
// is zero exactly when remote input reaches both games equally late, which
// is when both roll back equally.
//
// Equally is right only when both players play at the same delay. A player's
// input delay is how early their input leaves, so with the clocks level the
// one at the higher delay is sent the other's input late and does the rolling
// back: in the logs of 0.6.104-0.6.106, both sides of the same games, the
// higher-delay player rolled back 90 times in 1,000 frames and the other 15,
// in 323 of 339 games. So the advantage aimed at is the opponent's delay less
// this player's (each packet says its sender's delay): the higher-delay game
// runs that many frames behind, and each player rolls back as their own
// delay has them, as if both had chosen it.
//
// The side that is ahead of that aim then lengthens its frames by a few
// percent at most (rollback_hooks.cpp, hkMainMove) until it is reached. No
// frame is dropped or held, so there is nothing to see or feel.
// ---------------------------------------------------------------------------
extern "C" bool FrameStepper_IsBattleSynchronized();
extern "C" bool FrameStepper_IsMatchRestartPending();

static constexpr float TIMESYNC_SMOOTHING   = 1.0f / 32.0f; // per packet (two a frame)
static constexpr float TIMESYNC_MAX_STEP    = 1.5f;   // frames one late packet may count for
static constexpr int   TIMESYNC_MIN_SAMPLES = 30;
static constexpr float TIMESYNC_DEADBAND    = 0.25f;  // frames of advantage left alone
static constexpr float TIMESYNC_GAIN        = 0.012f; // stretch per frame of advantage
static constexpr float TIMESYNC_MAX_STRETCH = 0.05f;  // 5%: 0.8 ms on a frame
static constexpr uint64_t TIMESYNC_STALE_MS = 500;    // no packets: no correction

static int64_t  g_frameStartQpc = 0;     // when g_netFrameCount began
static int64_t  g_qpcFrequency = 0;
static float    g_localLead = 0.0f;      // smoothed, frames
static int      g_localLeadSamples = 0;
static float    g_remoteLead = 0.0f;     // the peer's own, from its packets
static bool     g_remoteLeadKnown = false;
static int32_t  g_remoteDelay = -1;      // the peer's input delay, -1 until a packet says
static uint64_t g_lastLeadTick = 0;
// Read by the render thread (performance window) and by pacing.
static std::atomic<float> g_frameAdvantage{0.0f};
static std::atomic<bool>  g_frameAdvantageKnown{false};
static std::atomic<float> g_frameStretch{0.0f};

static void ResetTimeSync()
{
    g_localLead = 0.0f;
    g_localLeadSamples = 0;
    g_remoteLead = 0.0f;
    g_remoteLeadKnown = false;
    g_remoteDelay = -1;
    g_lastLeadTick = 0;
    g_frameAdvantage.store(0.0f, std::memory_order_relaxed);
    g_frameAdvantageKnown.store(false, std::memory_order_relaxed);
    g_frameStretch.store(0.0f, std::memory_order_relaxed);
}

// One arriving input packet: the sender's clock against ours.
static void SampleTimeSync(const InputPacket& packet, int64_t arrivalQpc)
{
    if (!(packet.flags & INPUT_FLAG_CLOCK))
        return;
    // The sender's delay as it is now: from the packets that carry the clock,
    // the ordinary ones (a resend at a request is not stamped).
    if (packet.sender_delay >= 0 && packet.sender_delay <= 15)
        g_remoteDelay = packet.sender_delay;
    if (g_netFrameCount < 0 || !g_qpcFrequency || !g_frameStartQpc)
        return;
    // The sender's frame, from its low bits, as the one nearest to ours.
    const uint32_t frameMask = (1u << INPUT_CLOCK_FRAME_BITS) - 1;
    int32_t frameDelta = static_cast<int32_t>(
        ((packet.flags >> INPUT_CLOCK_FRAME_SHIFT) - static_cast<uint32_t>(g_netFrameCount)) &
        frameMask);
    if (frameDelta & (1 << (INPUT_CLOCK_FRAME_BITS - 1))) frameDelta -= 1 << INPUT_CLOCK_FRAME_BITS;
    const float remotePhase =
        static_cast<float>((packet.flags >> INPUT_CLOCK_PHASE_SHIFT) & 0x7F) /
        static_cast<float>(INPUT_CLOCK_PHASE_ONE);
    // Our clock when it arrived. It may have waited since before this frame
    // began; and a game held up for input is no further than its frame's end.
    float localPhase = static_cast<float>(
        static_cast<double>(arrivalQpc - g_frameStartQpc) * 60.0 /
        static_cast<double>(g_qpcFrequency));
    if (localPhase < -4.0f) localPhase = -4.0f;
    if (localPhase > 1.0f) localPhase = 1.0f;

    const float sample = localPhase - static_cast<float>(frameDelta) - remotePhase;
    if (g_localLeadSamples < TIMESYNC_MIN_SAMPLES) {
        // Plain average until there is enough to smooth.
        g_localLead += (sample - g_localLead) / static_cast<float>(g_localLeadSamples + 1);
    } else {
        // A packet the network held back says "ahead" by as much as it was
        // held: let no single one move the estimate far.
        float step = sample - g_localLead;
        if (step > TIMESYNC_MAX_STEP) step = TIMESYNC_MAX_STEP;
        if (step < -TIMESYNC_MAX_STEP) step = -TIMESYNC_MAX_STEP;
        g_localLead += step * TIMESYNC_SMOOTHING;
    }
    if (g_localLeadSamples < TIMESYNC_MIN_SAMPLES) ++g_localLeadSamples;
    g_remoteLead = static_cast<float>(packet.frame_advantage) / 256.0f;
    g_remoteLeadKnown = true;
    g_lastLeadTick = GetTickCount64();
}

static void NoteTimeSync(float advantage, float aim, float stretch);

// Once a frame: the advantage, and the stretch that answers it.
static void UpdateTimeSync()
{
    const bool fresh = g_lastLeadTick && GetTickCount64() - g_lastLeadTick < TIMESYNC_STALE_MS;
    if (!fresh || !g_remoteLeadKnown || g_localLeadSamples < TIMESYNC_MIN_SAMPLES ||
        !FrameStepper_IsBattleSynchronized() || FrameStepper_IsMatchRestartPending()) {
        g_frameStretch.store(0.0f, std::memory_order_relaxed);
        if (!fresh) g_frameAdvantageKnown.store(false, std::memory_order_relaxed);
        return;
    }
    const float advantage = (g_localLead - g_remoteLead) * 0.5f;
    // Behind the opponent by as many frames as this player's delay is higher.
    const float aim = g_remoteDelay >= 0 ? static_cast<float>(g_remoteDelay - g_delayFrames) : 0.0f;
    float stretch = (advantage - aim - TIMESYNC_DEADBAND) * TIMESYNC_GAIN;
    if (stretch < 0.0f) stretch = 0.0f;
    if (stretch > TIMESYNC_MAX_STRETCH) stretch = TIMESYNC_MAX_STRETCH;
    g_frameAdvantage.store(advantage, std::memory_order_relaxed);
    g_frameAdvantageKnown.store(true, std::memory_order_relaxed);
    g_frameStretch.store(stretch, std::memory_order_relaxed);
    NoteTimeSync(advantage, aim, stretch);
}

extern "C" bool Controller_GetFrameAdvantage(float* frames)
{
    if (!Netplay_IsActive() || !g_frameAdvantageKnown.load(std::memory_order_relaxed))
        return false;
    if (frames) *frames = g_frameAdvantage.load(std::memory_order_relaxed);
    return true;
}

extern "C" float Controller_GetFrameStretch()
{
    return Netplay_IsActive() ? g_frameStretch.load(std::memory_order_relaxed) : 0.0f;
}

// Log the contents of a received input packet: which frames got which inputs.
static void LogReceivedPacket(const InputPacket& pkt)
{
    return;
    int32_t start = (int32_t)pkt.start_frame;
    int32_t end = start + NET_HISTORY_SIZE - 1;
    HookLog("[%s] RCV pkt frames [%d-%d]:",
            Netplay_IsHost() ? "H" : "C", start, end);
    for (size_t i = 0; i < NET_HISTORY_SIZE; i++)
        HookLog(" %d=0x%04X", start + (int32_t)i, pkt.inputs[i]);
    HookLog("\n");
}

// Native character-team list layout.
static constexpr uintptr_t TEAM0_OFFSET          = 0x40;
static constexpr uintptr_t TEAM1_OFFSET          = 0x300;
static constexpr uintptr_t TEAM_FIRST_NODE_OFFSET = 0x08;
static constexpr uintptr_t NODE_CHR_OFFSET       = 0x08;
static constexpr uintptr_t NODE_NEXT_OFFSET      = 0x10;

// ---------------------------------------------------------------------------
// Read sReplay+0x54 relative to the frame epoch; return -1 before initialization.
// ---------------------------------------------------------------------------
static constexpr uintptr_t G_PSREPLAY_PTR = 0x140d4d9d8;
static int32_t g_gameFrameBase = 0;
static int32_t g_fightFrameBase = -1;

static int32_t GetGameFrameCount()
{
    uint64_t sReplay = *(uint64_t*)_addr(G_PSREPLAY_PTR);
    if (!sReplay) return -1;
    return *(int32_t*)(sReplay + 0x54) - g_gameFrameBase;
}

static void LogTakeBackSummary();
static void ResetTakeBack();
static void LogGameNetSummary();

extern "C" void Controller_ResetFrameEpoch()
{
    uint64_t sReplay = *(uint64_t*)_addr(G_PSREPLAY_PTR);
    // Reset both native cursors at the battle barrier so frame labels match.
    if (sReplay)
        *(int32_t*)(sReplay + 0x54) = 0;
    LogGameNetSummary();
    InputDropCheck_Reset();
    ResetTakeBack();
    g_gameFrameBase = 0;
    g_netFrameCount = 0;
    g_fightFrameBase = -1;
    g_introLastFrame = -1;
}

extern "C" void Controller_ResetFightTimer(uint64_t sAction)
{
    g_fightFrameBase = GetGameFrameCount();
    if (!sAction)
        return;

    *(float*)(sAction + 0xF8) = 180.0f;
    *(float*)(sAction + 0xFC) = 0.0f;
    *(float*)(sAction + 0x100) = 0.0f;
    *(float*)(sAction + 0x104) = 0.0f;
}

// ---------------------------------------------------------------------------
// Reset buffers — called from Netplay_Init
// ---------------------------------------------------------------------------
extern "C" void Controller_ResetBuffers()
{
    g_preRenderInputReady = false;
    g_frameStartLookDue = false;
    g_publishedFrame = -1;
    g_readDeadlineFrame = -1;
    std::memset(g_oldInputs,          0, sizeof(g_oldInputs));
    std::memset(g_scheduledLocalInput, 0, sizeof(g_scheduledLocalInput));
    std::memset(g_scheduledLocalFrame, -1, sizeof(g_scheduledLocalFrame));
    std::memset(g_receivedInput,      0, sizeof(g_receivedInput));
    std::memset(g_confirmedFrame,    -1, sizeof(g_confirmedFrame));
    std::memset(g_predictedInput,     0, sizeof(g_predictedInput));
    std::memset(g_predictedFrame,    -1, sizeof(g_predictedFrame));
    std::memset(g_usedRemoteInput,    0, sizeof(g_usedRemoteInput));
    std::memset(g_processedRemoteInput, 0, sizeof(g_processedRemoteInput));
    std::memset(g_processedRemoteFrame, -1, sizeof(g_processedRemoteFrame));
    std::memset(g_recordedLocalInput, 0, sizeof(g_recordedLocalInput));
    std::memset(g_rawLocalInput,      0, sizeof(g_rawLocalInput));
    std::memset(g_recordedGameInput,  0, sizeof(g_recordedGameInput));
    // g_netFrameCount is read from sReplay each frame; no reset needed.
    g_localPending    = 0;
    g_padCapture = {};
    g_cpuInputFrame = -1000;
    g_pendingDelayFrames = -1;
    g_pendingDelayEffectiveFrame = -1;
    g_pendingRollbackFrames = -1;
    g_pendingRollbackEffectiveFrame = -1;
    g_lastRemoteFrame = -1;
    g_lastRemoteInput = 0;
    g_remoteSuggestion = {};
    for (auto& suggestion : g_suggestionsToCheck) suggestion.target = -1;
    ResetDesyncDetection();
    ResetTimeSync();
}

// ---------------------------------------------------------------------------
// Debug accessors — called from framestepper draw
// ---------------------------------------------------------------------------
extern "C" int32_t Controller_GetDelayFrames()      { return g_delayFrames; }
extern "C" bool Controller_IsDelayChangePending()   { return g_pendingDelayFrames >= 0; }
extern "C" int32_t Controller_GetNetFrameCount()    { return GetGameFrameCount(); }
extern "C" int32_t Controller_GetExecutingFrame()   { return g_netFrameCount; }
extern "C" int32_t Controller_GetLastRemoteFrame()  { return g_lastRemoteFrame; }
extern "C" int32_t Controller_GetRollbackFrames()   { return g_rollbackFrames; }
extern "C" bool Controller_IsRollbackChangePending(){ return g_pendingRollbackFrames >= 0; }
extern "C" void Controller_ClearDesyncDetection()
{
    ResetDesyncDetection();
    Rollback_ClearPendingDesyncCapture();
}
extern "C" uint32_t Controller_GetRecordedLocalInput(int32_t frame)
{
    if (frame < 0) return 0;
    return g_recordedLocalInput[(uint32_t)frame % RING_SIZE];
}
extern "C" uint32_t Controller_GetUsedRemoteInput(int32_t frame)
{
    if (frame < 0) return 0;
    return g_usedRemoteInput[(uint32_t)frame % RING_SIZE];
}
extern "C" uint32_t Controller_GetExpectedInput(uint32_t teamIdx, int32_t frame)
{
    if (frame < 0) return 0;
    uint32_t idx = (uint32_t)frame % RING_SIZE;
    return g_recordedGameInput[teamIdx & 1][idx];
}
extern "C" uint32_t Controller_GetReceivedRemoteInput(int32_t frame)
{
    if (frame < 0) return 0;
    return g_receivedInput[(uint32_t)frame % RING_SIZE];
}
extern "C" bool    Controller_IsRollbackEnabled()   { return g_rollbackFrames > 0; }

// Rollbacks of the last second, for the status display: when each happened
// and how many frames it replayed.
static constexpr int ROLLBACK_STAT_SIZE = 64;
static uint64_t g_rollbackStatTick[ROLLBACK_STAT_SIZE] = {};
static int32_t  g_rollbackStatDepth[ROLLBACK_STAT_SIZE] = {};
static uint32_t g_rollbackStatHead = 0;
static std::atomic<float> g_averageRollbackFrames{0.0f};

// One game's netcode in numbers, for the line written when it ends. Game
// thread only; a few integer additions per rollback or input wait.
static struct GameNetStats {
    uint32_t frames;            // played under netplay
    uint32_t rollbacks, resimulatedFrames, deepest, atLimit;
    uint32_t waits, longWaits;  // the game held for the opponent's input
    // Frames whose input from the opponent came after the decision and before
    // the frame (Controller_ResolveInputAtFrameStart).
    uint32_t inputsAtFrameStart;
    // Corrections made there too, after the frame's deadline.
    uint32_t correctionsAtFrameStart;
    int64_t waitQpc, longestWaitQpc;
    int32_t lowestDelay = INT32_MAX, highestDelay = INT32_MIN;
    // Controller reads on consecutive frames (NotePadRead).
    uint32_t padReads, padReadsUnder14, padReadsUnder10;
    int64_t shortestPadGapQpc;
    // The opponent's input suggestions: received, compared with the input
    // that followed, and found the same.
    uint32_t suggestions, suggestionsChecked, suggestionsRight;
    // The frame advantage on every frame it was known, and the stretch that
    // answered it (UpdateTimeSync).
    uint32_t advantageFrames, stretchedFrames;
    double advantageSum, stretchSum, aimSum;
    int32_t lowestOpponentDelay = INT32_MAX, highestOpponentDelay = INT32_MIN;
    float lowestAdvantage, highestAdvantage, longestStretch;
    // When the frame's input was read, after the frame's deadline
    // (NoteReadOffset): the pads at their poll, and the keyboard with the
    // moment the input is taken and sent. Counts under 0.25, 0.5, 1, 2, 4
    // and 8 ms, and 8 ms or more.
    uint32_t padOffset[7], takeOffset[7], readsWithoutDeadline;
    double padOffsetSumMs, takeOffsetSumMs;
    // What the corrections made as a frame started took (after the read, since
    // 2026-12-17): under 0.5, 1, 2, 4 and 8 ms, and 8 or more.
    uint32_t correctionTime[6];
    double correctionSumMs;
    float longestCorrectionMs;
} g_gameNetStats;

static double MsSince(int64_t qpc)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return static_cast<double>(now.QuadPart - qpc) * 1000.0 / static_cast<double>(g_qpcFrequency);
}

// The bucket of a time in ms: `count` limits doubling from `first`, and one
// more for everything past the last.
static int TimeBucket(double ms, double first, int count)
{
    int bucket = 0;
    for (double limit = first; bucket < count && ms >= limit; limit *= 2.0) ++bucket;
    return bucket;
}

// One frame's advantage and stretch, for the game's summary.
static void NoteTimeSync(float advantage, float aim, float stretch)
{
    GameNetStats& s = g_gameNetStats;
    s.aimSum += aim;
    if (g_remoteDelay >= 0) {
        if (g_remoteDelay < s.lowestOpponentDelay) s.lowestOpponentDelay = g_remoteDelay;
        if (g_remoteDelay > s.highestOpponentDelay) s.highestOpponentDelay = g_remoteDelay;
    }
    if (!s.advantageFrames || advantage < s.lowestAdvantage) s.lowestAdvantage = advantage;
    if (!s.advantageFrames || advantage > s.highestAdvantage) s.highestAdvantage = advantage;
    ++s.advantageFrames;
    s.advantageSum += advantage;
    if (stretch > 0.0f) {
        ++s.stretchedFrames;
        s.stretchSum += stretch;
        if (stretch > s.longestStretch) s.longestStretch = stretch;
    }
}

// A delay the running game was played at: both sides of a change made
// during it, and the one it ended on.
static void NoteGameDelay(int32_t delay)
{
    GameNetStats& s = g_gameNetStats;
    if (delay < s.lowestDelay) s.lowestDelay = delay;
    if (delay > s.highestDelay) s.highestDelay = delay;
}

// Never reset, so two readings a frame apart give what that frame spent
// (Controller_GetLagTotals).
static std::atomic<int64_t> g_totalInputWaitQpc{0};
static std::atomic<uint32_t> g_totalResimulatedFrames{0};

void Controller_GetLagTotals(int64_t* inputWaitQpc, uint32_t* resimulatedFrames)
{
    *inputWaitQpc = g_totalInputWaitQpc.load(std::memory_order_relaxed);
    *resimulatedFrames = g_totalResimulatedFrames.load(std::memory_order_relaxed);
}

static void NoteInputWait(int64_t startQpc)
{
    LARGE_INTEGER end;
    QueryPerformanceCounter(&end);
    const int64_t waited = end.QuadPart - startQpc;
    GameNetStats& s = g_gameNetStats;
    ++s.waits;
    s.waitQpc += waited;
    if (waited > s.longestWaitQpc) s.longestWaitQpc = waited;
    if (waited * 60 > g_qpcFrequency) ++s.longWaits;
    g_totalInputWaitQpc.fetch_add(waited, std::memory_order_relaxed);
}

// Where every game ends or begins (Controller_ResetFrameEpoch).
static void LogGameNetSummary()
{
    if (!g_localCaptureCalled)
        HookLog("Netplay: the once-a-frame input read was never called; local input was read at "
                "the first character's read\n");
    NoteGameDelay(g_delayFrames);
    const GameNetStats s = g_gameNetStats;
    g_gameNetStats = GameNetStats{};
    uint32_t suggestionsSent = 0, suggestionModelMisses = 0;
    InputSuggest_TakeStats(&suggestionsSent, &suggestionModelMisses);
    const bool realGame = s.frames >= 60 && g_qpcFrequency && !Netplay_IsSpectator();
    Rollback_LogSoundSummary(realGame);
    if (!realGame) return;
    FramePacing_LogGameSummary();
    EnvironmentLog_Screens();
    InputDropCheck_LogGameSummary();
    LogTakeBackSummary();
    const double toMs = 1000.0 / static_cast<double>(g_qpcFrequency);
    char delay[24];
    if (s.lowestDelay == s.highestDelay) snprintf(delay, sizeof(delay), "%d", s.highestDelay);
    else snprintf(delay, sizeof(delay), "%d-%d", s.lowestDelay, s.highestDelay);
    HookLog("Netplay: game summary: %u frames, delay %s | rollbacks %u (avg %.1f, deepest %u, "
            "%u at the %d-frame limit, %.1f%% of frames resimulated) | input waits %u "
            "(%u over a frame, %.0f ms in all, longest %.0f ms) | controller read %u times "
            "under 14 ms after the frame before (%u under 10 ms, shortest %.1f ms) of %u | "
            "input decided %.1f ms before the frame, and on %u frames it came after that and "
            "before the frame, %u corrections were made then | input suggestions: sent %u (none on %u "
            "frames the prediction did not match the game), received %u, %u of %u checked "
            "were right\n",
            s.frames, delay, s.rollbacks,
            s.rollbacks ? static_cast<double>(s.resimulatedFrames) / s.rollbacks : 0.0,
            s.deepest, s.atLimit, g_rollbackFrames,
            100.0 * s.resimulatedFrames / s.frames, s.waits, s.longWaits,
            s.waitQpc * toMs, s.longestWaitQpc * toMs,
            s.padReadsUnder14, s.padReadsUnder10, s.shortestPadGapQpc * toMs, s.padReads,
            FrameSchedule_DecisionMarginMs(), s.inputsAtFrameStart, s.correctionsAtFrameStart,
            suggestionsSent,
            suggestionModelMisses,
            s.suggestions, s.suggestionsRight, s.suggestionsChecked);
    // Whether the controller is read at the same point of every frame: the
    // frame's deadline is the reference. A correction made as the frame
    // starts comes after the read, and holds up the tick for as long as it
    // takes.
    uint32_t padReads = 0, takes = 0, corrections = 0;
    for (uint32_t count : s.padOffset) padReads += count;
    for (uint32_t count : s.takeOffset) takes += count;
    for (uint32_t count : s.correctionTime) corrections += count;
    if (padReads)
        HookLog("Netplay: input read timing: pads read %.2f ms after the frame's deadline on "
                "average, <0.25/<0.5/<1/<2/<4/<8/8+ ms=%u/%u/%u/%u/%u/%u/%u | input taken and "
                "sent %.2f ms after on average, %u/%u/%u/%u/%u/%u/%u | %u frames had no "
                "deadline | %u corrections made after the read took %.2f ms on average, "
                "%.2f at most, <0.5/<1/<2/<4/<8/8+ ms=%u/%u/%u/%u/%u/%u\n",
                s.padOffsetSumMs / padReads,
                s.padOffset[0], s.padOffset[1], s.padOffset[2], s.padOffset[3], s.padOffset[4],
                s.padOffset[5], s.padOffset[6],
                takes ? s.takeOffsetSumMs / takes : 0.0,
                s.takeOffset[0], s.takeOffset[1], s.takeOffset[2], s.takeOffset[3],
                s.takeOffset[4], s.takeOffset[5], s.takeOffset[6],
                s.readsWithoutDeadline, corrections,
                corrections ? s.correctionSumMs / corrections : 0.0, s.longestCorrectionMs,
                s.correctionTime[0], s.correctionTime[1], s.correctionTime[2],
                s.correctionTime[3], s.correctionTime[4], s.correctionTime[5]);
    // Which game ran ahead, and what was done about it. The side ahead gets
    // the other's input late and does the rolling back; the opponent's log
    // shows the same figure with the sign turned. With the picks, one side's
    // log says whether a one-sided game came of the clocks or of the delays.
    char picks[64] = "";
    char localPick[8], opponentPick[8];
    if (LobbyFlow_GetDelayPicks(localPick, sizeof(localPick), opponentPick, sizeof(opponentPick)))
        snprintf(picks, sizeof(picks), " | delay picks: this player %s, the opponent %s",
                 localPick, opponentPick);
    char opponentDelay[24] = "unknown";
    if (s.lowestOpponentDelay == s.highestOpponentDelay)
        snprintf(opponentDelay, sizeof(opponentDelay), "%d", s.highestOpponentDelay);
    else if (s.lowestOpponentDelay <= s.highestOpponentDelay)
        snprintf(opponentDelay, sizeof(opponentDelay), "%d-%d", s.lowestOpponentDelay,
                 s.highestOpponentDelay);
    if (s.advantageFrames)
        HookLog("Netplay: game clocks: this game ran %.2f frames %s the opponent's on average "
                "(between %+.2f and %+.2f, ahead is positive; measured on %u of %u frames) | "
                "frames lengthened to let the opponent catch up: %u, by %.1f%% on average, "
                "%.1f%% at most | aimed at %+.2f on average (the opponent's delay less this "
                "player's; opponent's delay %s)%s\n",
                std::fabs(s.advantageSum / s.advantageFrames),
                s.advantageSum >= 0.0 ? "ahead of" : "behind",
                s.lowestAdvantage, s.highestAdvantage, s.advantageFrames, s.frames,
                s.stretchedFrames,
                s.stretchedFrames ? 100.0 * s.stretchSum / s.stretchedFrames : 0.0,
                100.0 * s.longestStretch, s.aimSum / s.advantageFrames, opponentDelay, picks);
    else
        HookLog("Netplay: game clocks: never measured against the opponent's%s\n", picks);
}

// The game reads the controller once a frame, as its frame begins, and takes
// two buttons as pressed together when they turn up on the same frame or the
// next (cChrInput::mSame, 0x14002E5A0). Offline the reads are a frame time
// apart, so presses up to a frame time apart always qualify. In netplay a
// frame that begins late (a long rollback, a wait for the opponent's input)
// is followed by one that begins early, sMain::move keeping to its schedule:
// two reads close together, and presses further apart than that gap can land
// two frames apart. Counted per game to see how often (tester report:
// L~M giving M, A1~A2 an assist, X-Factor not coming out).
static void NotePadRead()
{
    static int32_t lastFrame = -1;
    static int64_t lastQpc = 0;
    if (!Netplay_IsActive() || g_isResimulating || g_netFrameCount < 0 || !g_qpcFrequency) {
        lastFrame = -1;
        return;
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    // Only a read for the frame after the last one: a held game reads the
    // controller again for the same frame.
    if (g_netFrameCount == lastFrame + 1 && lastFrame >= 0) {
        GameNetStats& s = g_gameNetStats;
        const int64_t gap = now.QuadPart - lastQpc;
        if (!s.padReads || gap < s.shortestPadGapQpc) s.shortestPadGapQpc = gap;
        ++s.padReads;
        if (gap * 1000 < g_qpcFrequency * 14) ++s.padReadsUnder14;
        if (gap * 1000 < g_qpcFrequency * 10) ++s.padReadsUnder10;
    }
    if (g_netFrameCount != lastFrame) {
        lastFrame = g_netFrameCount;
        lastQpc = now.QuadPart;
    }
}

static void RecordRollbackDepth(int32_t depth)
{
    GameNetStats& s = g_gameNetStats;
    ++s.rollbacks;
    s.resimulatedFrames += static_cast<uint32_t>(depth);
    g_totalResimulatedFrames.fetch_add(static_cast<uint32_t>(depth), std::memory_order_relaxed);
    if (static_cast<uint32_t>(depth) > s.deepest) s.deepest = static_cast<uint32_t>(depth);
    if (depth >= g_rollbackFrames) ++s.atLimit;
    g_rollbackStatTick[g_rollbackStatHead % ROLLBACK_STAT_SIZE] = GetTickCount64();
    g_rollbackStatDepth[g_rollbackStatHead % ROLLBACK_STAT_SIZE] = depth;
    ++g_rollbackStatHead;
}

// Game thread, once a frame.
static void UpdateAverageRollbackFrames()
{
    const uint64_t now = GetTickCount64();
    int32_t total = 0, count = 0;
    for (int i = 0; i < ROLLBACK_STAT_SIZE; ++i) {
        if (!g_rollbackStatTick[i] || now - g_rollbackStatTick[i] >= 1000) continue;
        total += g_rollbackStatDepth[i];
        ++count;
    }
    g_averageRollbackFrames.store(count ? static_cast<float>(total) / count : 0.0f,
                                  std::memory_order_relaxed);
}

extern "C" float Controller_GetAverageRollbackFrames()
{
    return g_averageRollbackFrames.load(std::memory_order_relaxed);
}

// The window is fixed (kNetplayRollbackFrames); the argument only says
// whether there is one. Only a spectator runs without.
extern "C" void Controller_SetRollbackFrames(int32_t n)
{
    n = n <= 0 && Netplay_IsSpectator() ? 0 : kNetplayRollbackFrames;
    if (n == g_rollbackFrames)
        return;

    g_rollbackFrames = n;
    if (n == 0)
    {
        std::memset(g_predictedInput, 0, sizeof(g_predictedInput));
        std::memset(g_predictedFrame, -1, sizeof(g_predictedFrame));
        Rollback_ClearPendingReSimulation();
    }

    // Discard checksums produced under the previous rollback setting.
    Controller_ClearDesyncDetection();
}

// ---------------------------------------------------------------------------
// Controller state save/restore for rollback snapshots
// ---------------------------------------------------------------------------
static uint32_t g_savedOldInputs[MAX_HISTORY];
static uint32_t g_savedLocalPending;

extern "C" void Controller_SaveRollbackState()
{
    memcpy(g_savedOldInputs, g_oldInputs, sizeof(g_oldInputs));
    g_savedLocalPending = g_localPending;
}

extern "C" void Controller_RestoreRollbackState()
{
    memcpy(g_oldInputs, g_savedOldInputs, sizeof(g_oldInputs));
    g_localPending = g_savedLocalPending;
}

// Return scheduled input for the current frame, or neutral if none is queued.
extern "C" uint32_t Controller_GetCurrentFrameInput()
{
    int32_t frame = GetGameFrameCount();
    if (frame < 0) return 0;
    uint32_t idx = (uint32_t)frame % RING_SIZE;
    return g_scheduledLocalFrame[idx] == frame ? g_scheduledLocalInput[idx] : 0;
}

// Override offline input history; netplay replay reads pre-facing snapshot input.
extern "C" void Controller_InjectLocalInput(int32_t frame, uint32_t input)
{
    uint32_t idx = (uint32_t)(frame >= 0 ? frame : 0) % RING_SIZE;
    uint32_t localTeam = Netplay_IsHost() ? 0 : 1;
    g_recordedGameInput[localTeam][idx] = input;
}

// Set the remote input slot used by resimulation fallback.
extern "C" void Controller_InjectRemoteInput(int32_t frame, uint32_t input)
{
    uint32_t idx = (uint32_t)(frame >= 0 ? frame : 0) % RING_SIZE;
    g_usedRemoteInput[idx] = input;
}

// Preserve live capture history and pending input across resimulation.
static uint32_t g_savedInputHistory[MAX_HISTORY];
static uint32_t g_savedLocalPendingReSim;
static int64_t g_saveRestorePairId = 0; // pairs Save/Restore calls for log analysis

// Helper: format g_oldInputs buffer into a HookLog line
static void LogOldInputs(const char* label)
{
    return;
    HookLog("[g_oldInputs %s] %08X %08X %08X %08X  %08X %08X %08X %08X  "
            "%08X %08X %08X %08X  %08X %08X %08X %08X  pending=%08X\n",
            label,
            g_oldInputs[0], g_oldInputs[1], g_oldInputs[2], g_oldInputs[3],
            g_oldInputs[4], g_oldInputs[5], g_oldInputs[6], g_oldInputs[7],
            g_oldInputs[8], g_oldInputs[9], g_oldInputs[10], g_oldInputs[11],
            g_oldInputs[12], g_oldInputs[13], g_oldInputs[14], g_oldInputs[15],
            g_localPending);
}

extern "C" void Controller_DumpOldInputs(const char* label)
{
    return;
    LogOldInputs(label);
}

extern "C" void Controller_SaveInputHistory()
{
    int64_t pairId = g_saveRestorePairId++;
    //HookLog("[InputHistory] Save #%lld — saving g_oldInputs before re-sim\n", pairId);
    LogOldInputs("pre-save");
    memcpy(g_savedInputHistory, g_oldInputs, sizeof(g_oldInputs));
    g_savedLocalPendingReSim = g_localPending;
}

extern "C" void Controller_RestoreInputHistory()
{
    //HookLog("[InputHistory] Restore — restoring g_oldInputs after re-sim\n");
    memcpy(g_oldInputs, g_savedInputHistory, sizeof(g_oldInputs));
    g_localPending = g_savedLocalPendingReSim;
    LogOldInputs("post-restore");
}

static void QueueInboundChecksum(const InputPacket& packet)
{
    if (!FrameStepper_IsDesyncCheckReady() ||
        g_netFrameCount < DESYNC_SKIP_FRAMES)
        return;

    int32_t frame = (int32_t)packet.checksum_frame;
    if (frame < 0)
        return;

    uint32_t idx = (uint32_t)frame % RING_SIZE;
    if (g_remoteChecksumFrame[idx] == frame &&
        g_remoteChecksum[idx] != packet.checksum &&
        g_desyncChecked[idx] == frame)
    {
        g_desyncChecked[idx] = -1;
        g_desyncMismatch[idx] = false;
    }
    g_remoteChecksum[idx] = packet.checksum;
    g_remoteChecksumFrame[idx] = frame;
}

// The opponent's input for a frame that has not arrived: what they last sent,
// or their suggestion where it is newer than that. `sourceFrame` is the frame
// the last input came from, -1 if there was none to go by.
static uint32_t PredictRemoteInput(int32_t frame, int32_t* sourceFrame,
                                   bool* suggested = nullptr)
{
    uint32_t prediction = g_lastRemoteInput;
    int32_t source = -1;
    for (int32_t f = frame - 1; f >= 0 && f >= frame - 250; f--)
    {
        if (IsFrameConfirmed(f))
        {
            prediction = g_receivedInput[f % RING_SIZE];
            source = f;
            break;
        }
    }
    const RemoteSuggestion& suggestion = g_remoteSuggestion;
    const bool useSuggestion = suggestion.valid &&
        suggestion.target <= frame && suggestion.target > source;
    if (useSuggestion)
        prediction = suggestion.input;
    if (suggested) *suggested = useSuggestion;
    if (sourceFrame) *sourceFrame = source;
    return prediction;
}

// Select confirmed or predicted remote input for a live or resimulated frame.
extern "C" void Controller_ResolveRemoteInput(int32_t frame)
{
    uint32_t idx = (uint32_t)frame % RING_SIZE;
    if (IsFrameConfirmed(frame))
    {
        g_predictedInput[idx] = false;
        g_usedRemoteInput[idx] = g_receivedInput[idx];
        if (INPUT_PROVENANCE_TRACE) {
            HookLog("IPUSE phase=%s frame=%d source=confirmed value=%08X\n",
                    g_isResimulating ? "resim" : "live", frame,
                    g_usedRemoteInput[idx]);
        }
    }
    else
    {
        // Drain any inbound packets that arrived since last check
        InputPacket pkt;
        while (Netplay_GetInboundPacket(pkt))
        {
            if (pkt.battle_generation != FrameStepper_GetBattleGeneration())
                continue;

            // Stale input packets may still carry a new checksum.
            QueueInboundChecksum(pkt);

            int32_t pktMaxFrame = (int32_t)pkt.start_frame + NET_HISTORY_SIZE - 1;
            if (pktMaxFrame <= g_lastRemoteFrame) {
                TraceInputPacket("IPRX", "resolve-checksum-only", g_netFrameCount, pkt,
                                 0, 0, 0, 0);
                continue;
            }
            uint16_t acceptedMask = 0;
            uint16_t changedMask = 0;
            uint16_t priorConfirmedMask = 0;
            for (size_t i = 0; i < NET_HISTORY_SIZE; i++)
            {
                int32_t targetFrame = (int32_t)pkt.start_frame + (int32_t)i;
                if (targetFrame >= 0)
                {
                    uint32_t targetIdx = (uint32_t)targetFrame % RING_SIZE;
                    bool wasConfirmed = IsFrameConfirmed(targetFrame);
                    uint32_t previous = g_receivedInput[targetIdx];
                    if (wasConfirmed) priorConfirmedMask |= (uint16_t)(1u << i);
                    if (!wasConfirmed || previous != pkt.inputs[i])
                        changedMask |= (uint16_t)(1u << i);
                    acceptedMask |= (uint16_t)(1u << i);
                    g_receivedInput[targetIdx] = pkt.inputs[i];
                    g_confirmedFrame[targetIdx] = targetFrame;
                    if (targetFrame > g_lastRemoteFrame)
                    {
                        g_lastRemoteFrame = targetFrame;
                        g_lastRemoteInput = pkt.inputs[i];
                    }
                }
            }

            LogReceivedPacket(pkt);
            TraceInputPacket("IPRX", "resolve", g_netFrameCount, pkt, 0,
                             acceptedMask, changedMask, priorConfirmedMask);
        }

        if (IsFrameConfirmed(frame))
        {
            g_predictedInput[idx] = false;
            g_usedRemoteInput[idx] = g_receivedInput[idx];
            if (INPUT_PROVENANCE_TRACE) {
                HookLog("IPUSE phase=%s frame=%d source=confirmed-after-drain value=%08X\n",
                        g_isResimulating ? "resim" : "live", frame,
                        g_usedRemoteInput[idx]);
            }
            return;
        }

        // Delay-only mode waits for confirmation; never predict for other callers.
        if (g_rollbackFrames == 0)
        {
            g_predictedInput[idx] = false;
            g_predictedFrame[idx] = -1;
            HookLog("Netplay: refusing to predict unconfirmed frame %d with rollback disabled\n",
                    frame);
            return;
        }

        int32_t predictionSourceFrame = -1;
        const uint32_t prediction = PredictRemoteInput(frame, &predictionSourceFrame);
        bool alreadyPredicted = (g_predictedFrame[idx] == frame);
        g_predictedInput[idx] = true;
        g_predictedFrame[idx] = frame;
        g_usedRemoteInput[idx] = prediction;

        if (INPUT_PROVENANCE_TRACE) {
            HookLog("IPUSE phase=%s frame=%d source=prediction sourceFrame=%d "
                    "value=%08X lastRemoteFrame=%d lastRemoteInput=%08X\n",
                    g_isResimulating ? "resim" : "live", frame,
                    predictionSourceFrame, prediction, g_lastRemoteFrame,
                    g_lastRemoteInput);
        }

        if (!alreadyPredicted)
        {
            //HookLog("Predicting for frame %d using input 0x%08X (lastRemote=%d)\n",
                    //frame, prediction, g_lastRemoteFrame);
        }
    }
}

extern "C" void Controller_MarkFrameInputProcessed(int32_t frame)
{
    if (frame < 0)
        return;
    uint32_t idx = (uint32_t)frame % RING_SIZE;
    g_processedRemoteInput[idx] = g_usedRemoteInput[idx];
    g_processedRemoteFrame[idx] = frame;
}

// Log the inputs used during a re-simmed frame for debugging.
extern "C" void Controller_LogReSimFrame(int32_t frame)
{
    return;
    uint32_t idx = (uint32_t)frame % RING_SIZE;
    HookLog("[%s] ReSim frame %d: local=0x%08X remote=0x%08X recv=0x%08X\n",
            Netplay_IsHost() ? "host" : "client",
            frame,
            g_recordedLocalInput[idx],
            g_usedRemoteInput[idx],
            IsFrameConfirmed(frame) ? g_receivedInput[idx] : 0);
}

// Update capture history during resimulation without exchanging packets.
extern "C" void Controller_SilentFrameStart()
{
    g_localPending = 0;
}

extern "C" void Controller_SilentFrameEnd()
{
    memmove(&g_oldInputs[0], &g_oldInputs[1],
            (MAX_HISTORY - 1) * sizeof(uint32_t));
    g_oldInputs[MAX_HISTORY - 1] = g_localPending;
}

extern "C" void Controller_SetDelayFrames(int32_t delay)
{
    if (delay < 0)                  delay = 0;
    if (delay > MAX_HISTORY - 1)    delay = MAX_HISTORY - 1;
    if (delay == 0 && g_rollbackFrames == 0)
        delay = 1;

    if (delay == g_delayFrames)
        return;

    if (g_gameNetStats.frames) NoteGameDelay(g_delayFrames);
    g_delayFrames = delay;
    HookLog("Netplay: delay changed to %d\n", delay);
}

extern "C" void Controller_ScheduleDelayFrames(int32_t delay, int32_t effectiveFrame)
{
    if (delay < 0) delay = 0;
    if (delay > MAX_HISTORY - 1) delay = MAX_HISTORY - 1;
    if (delay == 0 &&
        (g_rollbackFrames == 0 || g_pendingRollbackFrames == 0))
        delay = 1;
    g_pendingDelayFrames = delay;
    g_pendingDelayEffectiveFrame = effectiveFrame;
    HookLog("Netplay: delay change to %d scheduled for frame %d\n", delay, effectiveFrame);
}

static void ApplyScheduledDelayIfReady()
{
    if (g_pendingDelayFrames < 0 || g_netFrameCount < g_pendingDelayEffectiveFrame)
        return;

    const int32_t newDelay = g_pendingDelayFrames;

    // Fill the gap from a delay increase with the newest queued input.
    // These frames have not been sent yet.
    if (newDelay > g_delayFrames)
    {
        const int32_t sourceFrame = g_netFrameCount + g_delayFrames - 1;
        const uint32_t sourceIdx = (uint32_t)sourceFrame % RING_SIZE;
        const uint32_t fillInput =
            g_scheduledLocalFrame[sourceIdx] == sourceFrame
                ? g_scheduledLocalInput[sourceIdx] : 0;
        for (int32_t frame = g_netFrameCount + g_delayFrames;
             frame < g_netFrameCount + newDelay; ++frame)
        {
            const uint32_t idx = (uint32_t)frame % RING_SIZE;
            g_scheduledLocalInput[idx] = fillInput;
            g_scheduledLocalFrame[idx] = frame;
        }
    }

    if (g_gameNetStats.frames) NoteGameDelay(g_delayFrames);
    g_delayFrames = newDelay == 0 && g_rollbackFrames == 0 ? 1 : newDelay;
    g_pendingDelayFrames = -1;
    g_pendingDelayEffectiveFrame = -1;
    HookLog("Netplay: applied delay %d at frame %d\n",
            g_delayFrames, g_netFrameCount);
}

static bool IsRollbackChangeDue()
{
    return g_pendingRollbackFrames >= 0 &&
           g_netFrameCount >= g_pendingRollbackEffectiveFrame;
}

static void ApplyScheduledRollbackIfReady()
{
    if (!IsRollbackChangeDue())
        return;

    const int32_t rollbackFrames = g_pendingRollbackFrames;
    g_pendingRollbackFrames = -1;
    g_pendingRollbackEffectiveFrame = -1;
    Controller_SetRollbackFrames(rollbackFrames);
    HookLog("Netplay: applied rollback %d after frame %d\n",
            rollbackFrames, g_netFrameCount);
}

// ===========================================================================
// Hooked functions
// ===========================================================================

extern "C" bool Controller_RemapSyntheticInput(uint32_t rawInput,
                                                 uint32_t* outInput)
{
    if (!obuttonRemap || !outInput)
        return false;

    // Index 1 remaps the supplied mask without P1's focus/menu shortcut.
    *outInput = obuttonRemap(1, rawInput, 0);
    return true;
}

// The intro under rollback. Its camera (sAction+0x1D8, a uMayaMotionCamera
// that also takes viewport 0) is a unit a rollback neither restores nor
// replays. It lives until the game enters the countdown: sAction::move runs
// sAction__executeMatchPhase(3) at the top of the tick after the intro
// reports it is over, which kills the camera, clears the pointer and gives
// the viewport back. A snapshot taken while sAction is still in step 2, that
// tick's included, holds those pointers and cannot be gone back to (crash of
// 2026-11-24: sCamera::move called through a viewport camera that had become
// a uBattleUiHit). Nothing in those ticks needs a rollback either:
//   - the characters are given neutral input in them, so a mispredicted
//     input changes nothing (the skip is read from confirmed frames, see
//     hkStepIntro);
//   - no replay starts in them (Controller_FirstRollbackFrame, used where a
//     replay is begun).
// The tick after the last of them is the countdown's second, with live
// input: the players can move through "READY... FIGHT" as in the game itself.
// (Until 2026-11-25 twenty more frames were kept neutral as a margin, which
// took a third of a second of movement off the start of every game.)
//
// The step is read at the top of the tick, before anything in it runs, so
// the frame noted is the one this tick's snapshot and inputs are filed under.
static bool IsIntroQuietFrame(int32_t frame)
{
    return g_introLastFrame >= 0 && frame <= g_introLastFrame;
}

extern "C" int32_t Controller_FirstRollbackFrame()
{
    return g_introLastFrame >= 0 ? g_introLastFrame + 1 : 0;
}

extern "C" bool FrameStepper_IsBattleSynchronized();

extern "C" void Controller_NoteTickStart(int32_t frame)
{
    if (frame < 0 || !Netplay_IsActive() || !FrameStepper_IsBattleSynchronized())
        return;
    using GetActionFn = uint64_t(__fastcall*)();
    static GetActionFn getAction = (GetActionFn)_addr(0x140001A90);
    const uint64_t action = getAction();
    // mStep: 2 is the intro, 3 and 4 the countdown, 5 the fight.
    if (action && *(int32_t*)(action + 0xD8) <= 2)
        g_introLastFrame = frame;
}

// A bit of the timeline's input word that no logical action uses: "an attack
// was pressed", for the intro and outro skip. It travels with the inputs
// (packets, snapshots, the spectator log) and is stripped before a character
// sees them.
static constexpr uint32_t TIMELINE_SKIP_FLAG = 0x80000000u;

struct FrameInputRemapContext {
    uint32_t ownerTeam;
    uint32_t timelineTeam;
    int32_t frame;
    uint32_t timelineInput;
    bool timelineResolved;
    bool injectedAtButtonRemap;
    bool givenAtNetRead; // the timeline's input was given where the game takes network input
};

static thread_local FrameInputRemapContext* g_frameInputRemapContext = nullptr;

static void PublishInputAtCapture(int32_t frame);
static void PublishSuggestionFrame(int32_t frame, uint32_t team, uint32_t padInput,
                                   uint8_t alternateMap, uint32_t padLogical,
                                   uint32_t keyboardInput);

static uint32_t ResolveTimelineInput(FrameInputRemapContext* context,
                                     uint32_t inputTeam, uint32_t currentInput,
                                     bool captureCurrent)
{
    if (context->timelineResolved && context->timelineTeam == inputTeam)
        return context->timelineInput;

    context->timelineTeam = inputTeam;
    uint32_t idx = (uint32_t)context->frame % RING_SIZE;
    bool isLocal = Netplay_IsHost() ? (inputTeam == 0) : (inputTeam == 1);
    uint32_t resolved;

    if (Spectate_IsViewing()) {
        // Both teams are played from the spectate log, drawn or not.
        resolved = Spectate_GetInput(inputTeam, context->frame);
    } else if (g_isResimulating) {
        uint32_t snapLocal = 0;
        uint32_t snapRemote = 0;
        if (Rollback_GetSnapshotInputs(context->frame, &snapLocal, &snapRemote))
            resolved = isLocal ? snapLocal : snapRemote;
        else
            resolved = isLocal ? g_recordedLocalInput[idx] : g_usedRemoteInput[idx];
    } else if (!isLocal) {
        resolved = g_usedRemoteInput[idx];
    } else if (context->frame <= NeutralStartFrames()) {
        resolved = 0;
    } else {
        if (captureCurrent)
            g_localPending |= currentInput;
        resolved = g_scheduledLocalFrame[idx] == context->frame
            ? g_scheduledLocalInput[idx]
            : (g_delayFrames == 0 ? currentInput : 0);
    }

    // Not an input: the intro / outro skip's own bit (see TimelineSkipPressed).
    resolved &= ~TIMELINE_SKIP_FLAG;
    // Through the intro the characters are given nothing (see above); what
    // was pressed is still captured and sent, which is what the skip reads.
    if (IsIntroQuietFrame(context->frame))
        resolved = 0;
    else if (kInputDropCheck && isLocal && !Spectate_IsViewing() && !AutoTest_IsActive() &&
             context->frame > NeutralStartFrames())
        InputDropCheck_Resolved(context->frame, resolved, g_isResimulating,
                                g_recordedLocalInput[idx] & ~TIMELINE_SKIP_FLAG);

    context->timelineInput = resolved;
    context->timelineResolved = true;
    return resolved;
}

// sMvc3Pad+0xC30: 0 while the game takes player 1 from the keyboard, 1 from
// the pad. sMvc3SyncPad (0x1402B42C0) sets it on a press on the hardware slot
// player 1 is mapped to and clears it on any key or mouse button. While it is
// 0 the native getters and cChrInput__buttonRemap give player 1 the keyboard
// alone: a pad on another slot, or one that never flips the byte, does nothing.
static constexpr uint32_t PAD_INPUT_SOURCE = 0xC30;

// A netplay player owns one team, on whichever hardware slot their controller
// is and whichever source the game believes player 1 is using. (Until
// 2026-11-26 only the client read every slot; the host read slot 0 through
// the native getter, and a player whose pad was elsewhere could play as P2
// and not as P1.) Reads what the native poll already decoded.
// An XInput controller is a HID device as well, so DirectInput lists it too.
// The game keeps such a device out of its DirectInput slots with the WMI
// lookup from Microsoft's sample (root\cimv2, Win32_PNPEntity, "IG_"); where
// that lookup fails the one controller sits in two slots, once per API, with
// two different button layouts. Natively that goes unnoticed, since a player
// is read from one slot. Here every slot is read, and a press arrived twice:
// A in the lobby was also X (watch), L in a match was also an assist.
// (Reported 2026-11-28 with a log showing slot 0 XInput, slot 1 DirectInput
// and one controller plugged in.)
//
// The device says which it is: the interface path of an XInput device has
// "IG_" in it, which is what the WMI lookup was after. Such a DirectInput
// slot is left out while an XInput slot is open. With no XInput slot it is
// the only way to the controller and is read as before.
//
// A second way to the same end, which the path cannot show: a wrapper that
// makes a virtual Xbox controller out of another pad (DS4Windows, Steam Input,
// the drivers for Switch pads) and leaves the pad itself visible. Two devices
// then, one of each API, and every press arrives twice with two layouts
// (logs of 2026-12-15/16: a DualShock 4, a Razer Panthera and a Pokken pad,
// each beside an "XBOX 360 For Windows"). They are told by what they do:
// a DirectInput slot whose presses come with an XInput slot's, kPairPresses
// times running, is that controller again and is left out the same way.
// Two people on two pads do not press together that many times in a row.
// It has to hold both ways: an XInput press with nothing from the DirectInput
// slot starts the count again, so an XInput pad that presses by itself all
// the time (a stick that drifts) does not get a real pad left out. The
// sticks and the triggers are not counted: analog, and the copy's dead zones
// are its own.
static constexpr uint32_t kPairBits = ~(0x00FF0000u | 0x00000C00u);
static constexpr uint32_t PAD_SLOT_PRESSED = PAD_SLOT_INPUT + 8; // rising edges of the last poll
static constexpr uint8_t kPairPresses = 16;
static uint64_t g_pairedDevice[PAD_MAX_SLOTS] = {}; // the DirectInput device found to be a copy

// Once a pad poll (hkpadPollAllSlots).
static void NotePadPairs(uint64_t pad)
{
    static uint8_t since[PAD_MAX_SLOTS] = {250, 250, 250, 250}; // polls since the slot's last press
    static uint8_t run[PAD_MAX_SLOTS] = {};
    static bool pending[PAD_MAX_SLOTS] = {}; // pressed at the last poll, not judged yet
    bool alone = false; // an XInput press of the poll before that no DirectInput slot had
    uint8_t kind[PAD_MAX_SLOTS];
    bool pressed[PAD_MAX_SLOTS];
    for (uint32_t slot = 0; slot < PAD_MAX_SLOTS; ++slot) {
        const uint64_t slotBase = pad + slot * PAD_SLOT_STRIDE;
        kind[slot] = *(const uint8_t*)(slotBase + PAD_SLOT_ACTIVE)
            ? *(const uint8_t*)(slotBase + PAD_SLOT_DEVICE_KIND) : 0;
        pressed[slot] = kind[slot] && (*(const uint32_t*)(slotBase + PAD_SLOT_PRESSED) & kPairBits) != 0;
        since[slot] = pressed[slot] ? 0 : since[slot] < 250 ? since[slot] + 1 : 250;
        if (!kind[slot]) { since[slot] = 250; run[slot] = 0; pending[slot] = false; }
    }
    for (uint32_t slot = 0; slot < PAD_MAX_SLOTS; ++slot) {
        if (!kind[slot] || kind[slot] == 2) continue;
        if (pending[slot]) {
            bool matched = false;
            for (uint32_t d = 0; d < PAD_MAX_SLOTS; ++d)
                if (kind[d] == 2 && since[d] <= 2) matched = true;
            if (!matched) alone = true;
        }
        pending[slot] = pressed[slot];
    }
    for (uint32_t slot = 0; slot < PAD_MAX_SLOTS; ++slot) {
        if (kind[slot] != 2) { g_pairedDevice[slot] = 0; continue; }
        if (alone) run[slot] = 0;
        const uint64_t slotBase = pad + slot * PAD_SLOT_STRIDE;
        const uint32_t index = *(const uint32_t*)(slotBase + PAD_SLOT_DEVICE_INDEX);
        const uint64_t device = index < 4 ? *(const uint64_t*)(pad + PAD_DIRECTINPUT_DEVICES + index * 8) : 0;
        if (g_pairedDevice[slot] && g_pairedDevice[slot] != device) { g_pairedDevice[slot] = 0; run[slot] = 0; }
        if (pending[slot] && !g_pairedDevice[slot]) {
            // Its press of the poll before: an XInput press at that poll, the
            // one before it or this one is the same press (the copy runs a
            // few milliseconds behind or ahead).
            int other = -1;
            for (uint32_t x = 0; x < PAD_MAX_SLOTS; ++x)
                if (kind[x] && kind[x] != 2 && since[x] <= 2) other = (int)x;
            run[slot] = other >= 0 ? run[slot] + 1 : 0;
            if (run[slot] >= kPairPresses && device) {
                g_pairedDevice[slot] = device;
                HookLog("Input: pad slot %u (DirectInput) pressed together with XInput slot %d %u times "
                        "running: one controller on both, and the DirectInput side is left out\n",
                        slot, other, kPairPresses);
            }
        }
        pending[slot] = pressed[slot];
    }
}

extern "C" bool Pad_SlotIsXInputTwin(uint64_t pad, uint32_t slot)
{
    struct Known {
        uint64_t device;
        bool xinput;
    };
    static Known known[PAD_MAX_SLOTS] = {};
    static bool ignoredLogged[PAD_MAX_SLOTS] = {};
    if (!pad || slot >= PAD_MAX_SLOTS) return false;
    const uint64_t slotBase = pad + slot * PAD_SLOT_STRIDE;
    const uint32_t index = *(const uint32_t*)(slotBase + PAD_SLOT_DEVICE_INDEX);
    if (!*(const uint8_t*)(slotBase + PAD_SLOT_ACTIVE) ||
        *(const uint8_t*)(slotBase + PAD_SLOT_DEVICE_KIND) != 2 || index >= 4) {
        known[slot].device = 0;
        return false;
    }
    const uint64_t device = *(const uint64_t*)(pad + PAD_DIRECTINPUT_DEVICES + index * 8);
    if (!device) {
        known[slot].device = 0;
        return false;
    }
    if (known[slot].device != device) {
        // IDirectInputDevice8::GetProperty(DIPROP_GUIDANDPATH), declared here
        // so that dinput.h is not needed for one call.
        struct GuidAndPath {
            DWORD size, headerSize, object, how; // DIPROPHEADER, how 0: the device
            GUID guidClass;
            WCHAR path[MAX_PATH];
        } property = {};
        property.size = sizeof(property);
        property.headerSize = 16;
        using GetPropertyFn = HRESULT(__stdcall*)(void*, const GUID*, void*);
        const GetPropertyFn getProperty = (*(GetPropertyFn**)device)[5];
        const HRESULT result = getProperty((void*)device, (const GUID*)(uintptr_t)12, &property);
        char path[MAX_PATH] = {};
        bool xinput = false;
        if (SUCCEEDED(result)) {
            for (int i = 0; i < MAX_PATH - 1 && property.path[i]; ++i) {
                const WCHAR c = property.path[i];
                path[i] = c < 0x80 ? (char)(c >= 'A' && c <= 'Z' ? c + 32 : c) : '?';
            }
            xinput = strstr(path, "ig_") != nullptr;
        }
        known[slot] = {device, xinput};
        // A device that drops out is closed and found again a second later:
        // the same one coming back is not worth another line.
        static char loggedPath[PAD_MAX_SLOTS][MAX_PATH] = {};
        static bool everLogged[PAD_MAX_SLOTS] = {};
        if (!everLogged[slot] || strcmp(loggedPath[slot], path) != 0) {
            everLogged[slot] = true;
            memcpy(loggedPath[slot], path, sizeof(path));
            ignoredLogged[slot] = false;
            HookLog("Input: pad slot %u is a DirectInput device, %s (path result 0x%08lx, %s)\n",
                    slot, xinput ? "one that XInput has too" : "not an XInput one",
                    (unsigned long)result, path[0] ? path : "no path");
        }
    }
    if (!known[slot].xinput && g_pairedDevice[slot] != device) return false;
    for (uint32_t other = 0; other < PAD_MAX_SLOTS; ++other) {
        const uint64_t otherBase = pad + other * PAD_SLOT_STRIDE;
        const uint8_t kind = *(const uint8_t*)(otherBase + PAD_SLOT_DEVICE_KIND);
        if (!*(const uint8_t*)(otherBase + PAD_SLOT_ACTIVE) || kind == 0 || kind == 2) continue;
        if (!ignoredLogged[slot]) {
            ignoredLogged[slot] = true;
            HookLog("Input: pad slot %u left out: it is the DirectInput side of a controller "
                    "that XInput slot %u already reads\n", slot, other);
        }
        return true;
    }
    return false;
}

static uint32_t ReadAllPadSlots(uint64_t pad)
{
    static uint32_t loggedSlots = 0;
    uint32_t mergedInput = 0;
    for (uint32_t slot = 0; slot < PAD_MAX_SLOTS; ++slot) {
        const uint64_t slotBase = pad + slot * PAD_SLOT_STRIDE;
        if (!*(const uint8_t*)(slotBase + PAD_SLOT_ACTIVE) ||
            !*(const uint8_t*)(slotBase + PAD_SLOT_DEVICE_KIND) ||
            Pad_SlotIsXInputTwin(pad, slot))
            continue;
        const uint32_t input = *(const uint32_t*)(slotBase + PAD_SLOT_INPUT);
        if (input && !(loggedSlots & (1u << slot))) {
            loggedSlots |= 1u << slot;
            HookLog("Input: match input from the controller on pad slot %u (the game's "
                    "player 1 source is %s)\n", slot,
                    *(const uint8_t*)(pad + PAD_INPUT_SOURCE) ? "the pad" : "the keyboard");
        }
        mergedInput |= input;
    }
    return ApplySOCD(mergedInput);
}

// The local player's pad through their own bindings, with the keyboard added.
// Player 1's remap is the one that gives way to the keyboard, so the source
// byte is held on "pad" for it; a remap of nothing as player 1 is then the
// keyboard's part (nothing while the pad is the source). The client's team
// carries a copy of the player's own bindings (TrainingBoot).
static uint32_t RemapLocalPad(uint32_t team, uint32_t rawInput, uint8_t alternateMap)
{
    uint32_t logical;
    using GetInstanceFn = uint64_t(__fastcall*)();
    const uint64_t pad = ((GetInstanceFn)_addr(ADDR_PAD_GET_INSTANCE))();
    if (team == 0 && pad) {
        uint8_t* source = (uint8_t*)(pad + PAD_INPUT_SOURCE);
        const uint8_t saved = *source;
        *source = 1;
        logical = obuttonRemap(0, rawInput, alternateMap);
        *source = saved;
    } else {
        logical = obuttonRemap(team, rawInput, alternateMap);
    }
    return logical;
}

static uint32_t LocalKeyboardInput(uint8_t alternateMap)
{
    // Keys typed into another window are not the player's.
    return IsGameProcessForeground() ? obuttonRemap(0, 0, alternateMap) : 0;
}

static uint32_t RemapLocalInput(uint32_t team, uint32_t rawInput, uint8_t alternateMap)
{
    return RemapLocalPad(team, rawInput, alternateMap) | LocalKeyboardInput(alternateMap);
}

// ============================================================================
//   FALLBACK INPUT PATH (marked 2026-12-16). LIABLE TO BE REMOVED.
//
//   Until 2026-12-16 this hook was where a netplay player's input was both
//   read and given to the character. Both now have a place of their own:
//     - read:  Controller_CaptureLocalInput, once a frame after the pads and
//              the keyboard (CaptureLocalInputAtPadRead);
//     - given: NetInputRead, at the game's own network input read.
//   Two pieces of the old way are still in this function and are marked
//   "FALLBACK" where they stand:
//     1. FALLBACK READ: the local pad and keyboard read at the first
//        character's processing, taken only on a frame the once-a-frame read
//        did not cover.
//     2. FALLBACK GIVE: the timeline's input returned from here for a human
//        player's character. NetInputRead stores the same value a few
//        instructions later; this one only matters if that patch is not in
//        (PatchNetInputRead found other bytes).
//   REMOVE BOTH once a bucket of sessions shows, for every game:
//     - "timeline to character: N local character reads, N given at the
//       game's network input read" with the two numbers equal;
//     - "0 frames after a run played as neutral with the pad held";
//     - no "the once-a-frame input read was never called" line.
//   With them go: g_padCapture's frame test below, the blank-frame tracking
//   in input_drop_check.cpp (InputDropCheck_Unread's `blank`, CloseRun's
//   neutralAfter) and the second pad read that feeds it in PublishFrameInput.
//
//   NOT fallback, and staying whatever happens to the above: the opening
//   members' answer, the replay takeover's recording, the autotest's input,
//   and ResolveTimelineInput being called here so that NetInputRead has a
//   value to give. hkswapLRIfFaceLeft is not fallback either: it is the only
//   way to a CPU-played character.
// ============================================================================
static uint32_t __fastcall hkbuttonRemap(uint64_t playerIndex, uint32_t rawInput,
                                         uint8_t alternateMap)
{
    RollbackHookProfileScope profile(RollbackHookProfileId::ButtonRemap);
    uintptr_t caller = (uintptr_t)__builtin_return_address(0);
    if (Netplay_IsActive() && g_openingMembersValid && playerIndex < 2 &&
        caller == (uintptr_t)_addr(ADDR_OPENING_REMAP_RETURN)) {
        uint32_t member = g_openingMembers[playerIndex];
        return member == 2 ? IN_RB : (member == 1 ? IN_LB : 0);
    }

    FrameInputRemapContext* context = g_frameInputRemapContext;
    if (!context || !Netplay_IsActive())
        return obuttonRemap(playerIndex, rawInput, alternateMap);

    uint32_t inputTeam = playerIndex < 2 ? (uint32_t)playerIndex
                                         : context->ownerTeam;
    if (Spectate_IsViewing()) {
        // Nothing local reaches the characters of a match being watched,
        // unless it is a replay and the player has taken a team over: then
        // what they press becomes that team's input in the replay's log from
        // this frame on, and is read back from it like any other.
        const int taken = Replay_PlayTakeoverTeam();
        if (taken >= 0 && !g_isResimulating && inputTeam == (uint32_t)taken &&
            context->ownerTeam == inputTeam && playerIndex == inputTeam)
            Replay_PlayRecordInput(taken, context->frame,
                                   RemapLocalInput(inputTeam, rawInput, alternateMap));
        uint32_t watched = ResolveTimelineInput(context, inputTeam, 0, false);
        context->injectedAtButtonRemap = true;
        return watched;
    }
    uint32_t currentInput = 0;
    uint32_t rawTestInput = 0;
    bool localPadRead = false;
    uint32_t localPadInput = 0, localKeyboardInput = 0;
    if (g_isResimulating) {
        // A resimulated frame takes its input from the snapshot or the
        // recorded history (ResolveTimelineInput); what is pressed now is
        // not read at all.
    } else if (AutoTest_GetInput(context->frame, inputTeam, &rawTestInput)) {
        // Remap test input without P1's focus/menu shortcut.
        currentInput = obuttonRemap(1, rawTestInput, alternateMap);
    } else {
        const uint32_t localTeam = Netplay_IsHost() ? 0u : 1u;
        if (context->ownerTeam == localTeam && playerIndex == localTeam &&
            g_padCapture.frame == context->frame) {
            // Read and sent already, once for the frame, before the units move
            // (CaptureLocalInputAtPadRead).
            currentInput = g_padCapture.input;
        } else if (context->ownerTeam == localTeam && playerIndex == localTeam) {
            // ---- FALLBACK READ (liable to be removed; see the banner) ----
            // A frame the once-a-frame read did not cover: as it was before
            // 2026-12-16, at the first character's read.
            // RemapLocalInput, its two parts kept for the input suggestion.
            localPadInput = RemapLocalPad(localTeam, rawInput, alternateMap);
            localKeyboardInput = LocalKeyboardInput(alternateMap);
            currentInput = localPadInput | localKeyboardInput;
            localPadRead = true;
        } else {
            currentInput = obuttonRemap(playerIndex, rawInput, alternateMap);
        }
    }

    uint32_t resolved = ResolveTimelineInput(
        context, inputTeam, currentInput, true);
    context->injectedAtButtonRemap = true;
    // ---- FALLBACK READ, its other half (liable to be removed) ----
    // The local player's input for this frame is now known: it leaves here.
    if (localPadRead) {
        PublishInputAtCapture(context->frame);
        PublishSuggestionFrame(context->frame, inputTeam, rawInput, alternateMap,
                               localPadInput, localKeyboardInput);
    }
    // ---- FALLBACK GIVE (liable to be removed; see the banner) ----
    // NetInputRead gives this same value where the game takes network input.
    // What is to go is the reliance on this return, not the resolving above.
    return resolved;
}

static uint32_t __fastcall hkswapLRIfFaceLeft(uint64_t cChrInput,
                                              uint32_t input)
{
    FrameInputRemapContext* context = g_frameInputRemapContext;
    if (!context || !Netplay_IsActive())
        return oswapLRIfFaceLeft(cChrInput, input);

    // Do not replace native transformations made after timeline injection.
    if (context->injectedAtButtonRemap)
        return oswapLRIfFaceLeft(cChrInput, input);

    // Inject bypass paths before facing conversion and update mHeld explicitly.
    // Only the CPU-generation callsite may capture new local input here.
    uintptr_t caller = (uintptr_t)__builtin_return_address(0);
    bool captureCpuInput = caller == (uintptr_t)_addr(ADDR_CPU_INPUT_SWAP_RETURN);
    if (captureCpuInput && !g_isResimulating) {
        const bool isLocal = Netplay_IsHost() ? context->timelineTeam == 0 : context->timelineTeam == 1;
        if (isLocal) g_cpuInputFrame = context->frame;
    }
    uint32_t resolved = ResolveTimelineInput(
        context, context->timelineTeam, input, captureCpuInput);
    *(uint32_t*)(cChrInput + 0x14) = resolved;
    return oswapLRIfFaceLeft(cChrInput, resolved);
}

// ---------------------------------------------------------------------------
// Route physical input locally; replay raw masks only in offline resimulation.
// ---------------------------------------------------------------------------
static uint64_t __fastcall hkGetsCurrentInput_withSOCD(uint64_t pad, uint32_t playerIndex)
{
    RollbackHookProfileScope profile(RollbackHookProfileId::GetCurrentInput);

    bool is_active = Netplay_IsActive();
    if (is_active && Spectate_IsViewing()) {
        // A replay's taken-over team is played from every pad there is.
        const int taken = Replay_PlayTakeoverTeam();
        if (taken < 0 || g_isResimulating || playerIndex != (uint32_t)taken)
            return 0;
        return ReadAllPadSlots(pad);
    }

    // Suppress the remote slot during live netplay.
    uint64_t raw;
    if (is_active && !g_isResimulating)
    {
        if (Netplay_IsHost())
        {
            if (playerIndex == 1)
            {
                raw = 0;
            }
            else if (playerIndex == 0)
            {
                // The keyboard is merged after the remap (RemapLocalInput).
                raw = ReadAllPadSlots(pad);
            }
            else
            {
                raw = oGetsCurrentInput_withSOCD(pad, playerIndex);
            }
        }
        else
        {
            if (playerIndex == 0)
            {
                raw = 0;
            }
            else if (playerIndex == 1)
            {
                raw = ReadAllPadSlots(pad);
            }
            else
            {
                raw = oGetsCurrentInput_withSOCD(pad, playerIndex);
            }
        }
    }
    else
    {
        if (playerIndex == 1)
            raw = oGetsCurrentInput_withSOCD(pad, 1);
        else
            raw = oGetsCurrentInput_withSOCD(pad, playerIndex);
    }

    // Capture raw input for offline resimulation and input diagnostics.
    if (!g_isResimulating)
    {
        int32_t frame = GetGameFrameCount();
        if (frame >= 0 && playerIndex < 2)
        {
            g_rawLocalInput[playerIndex][(uint32_t)frame % RING_SIZE] = (uint32_t)raw;
        }
    }

    // Offline replay uses raw history; netplay injects logical input after remapping.
    if (g_isResimulating)
    {
        uint32_t idx = (uint32_t)g_resimulateCurrentFrame % RING_SIZE;
        if (is_active)
        {
            // Netplay input is injected later, not interpreted as a physical mask.
            return 0;
        }
        else
        {
            // Raw history is recorded even when netplay is inactive.
            if (playerIndex < 2)
                return g_rawLocalInput[playerIndex][idx];
            else
                return raw;
        }
    }

    return raw;
}

// The local player's buttons as the characters would be given them, read
// outside any character's input processing: the pad through the player's
// bindings and the keyboard, kept apart for the input suggestion.
struct LocalRead {
    uint32_t team, padRaw, padLogical, keyboard;
    uint8_t alternateMap;
};
static bool ReadLocalParts(LocalRead& read)
{
    if (!Netplay_IsActive() || !obuttonRemap || !oGetsCurrentInput_withSOCD)
        return false;

    const uint32_t team = Netplay_IsHost() ? 0u : 1u;
    using GetInstanceFn = uint64_t(__fastcall*)();
    using GetTeamFn = uint64_t(__fastcall*)(uint64_t, uint32_t);
    using GetTeamFlagsFn = uint32_t(__fastcall*)(uint64_t);
    using GetPlayerPadFn = uint32_t(__fastcall*)(uint64_t, uint32_t);

    uint64_t sCharacter = ((GetInstanceFn)_addr(0x140001AA0))();
    uint64_t manager = ((GetInstanceFn)_addr(ADDR_MVC3_MGR_GET_INSTANCE))();
    uint64_t pad = ((GetInstanceFn)_addr(ADDR_PAD_GET_INSTANCE))();
    if (!sCharacter || !manager || !pad)
        return false;

    uint64_t chrTeam = ((GetTeamFn)_addr(0x140001B60))(sCharacter, team);
    if (!chrTeam)
        return false;

    uint32_t teamFlags = ((GetTeamFlagsFn)_addr(0x1406D1C80))(chrTeam);
    uint8_t alternateMap = (uint8_t)((teamFlags >> 12) & 1);
    uint32_t playerIndex =
        ((GetPlayerPadFn)_addr(ADGR_MGR_GET_PLAYER_CHAR))(manager, team);
    read.team = team;
    read.alternateMap = alternateMap;
    read.padRaw = (uint32_t)hkGetsCurrentInput_withSOCD(pad, playerIndex);
    read.padLogical = RemapLocalPad(team, read.padRaw, alternateMap);
    read.keyboard = LocalKeyboardInput(alternateMap);
    return true;
}

static uint32_t ReadLocalLogicalInput()
{
    LocalRead read;
    return ReadLocalParts(read) ? read.padLogical | read.keyboard : 0;
}

// What the game was doing, for the input check's runs of unread frames.
static void ReadInputDropState(InputDropGameState& state)
{
    using GetInstanceFn = uint64_t(__fastcall*)();
    using GetActiveFn = uint64_t(__fastcall*)(uint64_t, int32_t);
    state = {};
    const uint64_t action = ((GetInstanceFn)_addr(0x140001A90))();
    state.step = action ? *(int32_t*)(action + 0xD8) : -1;
    const uint64_t sCharacter = ((GetInstanceFn)_addr(0x140001AA0))();
    const int32_t localTeam = Netplay_IsHost() ? 0 : 1;
    for (int i = 0; i < 2; ++i) {
        // sCharacter__getActiveCharacter
        const uint64_t chr = sCharacter
            ? ((GetActiveFn)_addr(0x140004530))(sCharacter, i == 0 ? localTeam : localTeam ^ 1) : 0;
        state.action[i] = chr ? *(int32_t*)(chr + 0x1310) : -1;
        state.chrFlags[i] = chr ? *(uint32_t*)(chr + 0x14F0) : 0;
        state.unitFlags[i] = chr ? *(uint32_t*)(chr + 0x10) : 0;
    }
}

// ---------------------------------------------------------------------------
// Moves a rollback took back. A press can reach its frame and still give
// nothing: the frame was played on a guess of the opponent's input, and once
// the guess is corrected the local character is somewhere else (in blockstun,
// hit) and the move that had started is gone. To the player that is an eaten
// input, and no check of the input path sees it. Counted here: rollbacks after
// which the local character's action on a replayed frame is not what it was
// when the frame was first played, for how many frames the old action had
// been shown, and how many local presses fell on those frames.
// ---------------------------------------------------------------------------
static int32_t g_playedActionFrame[RING_SIZE]; // frame + 1; 0: none
static int32_t g_playedAction[RING_SIZE];
static struct TakeBack {
    uint32_t rollbacks, changed, wrongFrames, presses, lines;
    int32_t first, was, now; // this rollback's first changed frame, -1 if none
} g_takeBack = {0, 0, 0, 0, 0, -1, 0, 0};

static int32_t LocalActionNow()
{
    using GetInstanceFn = uint64_t(__fastcall*)();
    using GetActiveFn = uint64_t(__fastcall*)(uint64_t, int32_t);
    const uint64_t sCharacter = ((GetInstanceFn)_addr(0x140001AA0))();
    const uint64_t chr = sCharacter
        ? ((GetActiveFn)_addr(0x140004530))(sCharacter, Netplay_IsHost() ? 0 : 1) : 0;
    return chr ? *(int32_t*)(chr + 0x1310) : -1;
}

static bool TakeBackChecked()
{
    return kInputDropCheck && Netplay_IsActive() && !Spectate_IsViewing() && !AutoTest_IsActive();
}

// The end of a frame, live or replayed.
static void NotePlayedAction(int32_t frame)
{
    if (!TakeBackChecked() || frame < 0) return;
    const uint32_t idx = (uint32_t)frame % RING_SIZE;
    const int32_t action = LocalActionNow();
    if (g_isResimulating && g_takeBack.first < 0 && g_playedActionFrame[idx] == frame + 1 &&
        g_playedAction[idx] != action) {
        g_takeBack.first = frame;
        g_takeBack.was = g_playedAction[idx];
        g_takeBack.now = action;
    }
    g_playedActionFrame[idx] = frame + 1;
    g_playedAction[idx] = action;
}

extern "C" void Controller_TakeBackBegin() { g_takeBack.first = -1; }
extern "C" void Controller_TakeBackFrame(int32_t frame) { NotePlayedAction(frame); }

extern "C" void Controller_TakeBackEnd(int32_t startFrame, int32_t endFrame)
{
    if (!TakeBackChecked()) return;
    ++g_takeBack.rollbacks;
    const int32_t first = g_takeBack.first;
    g_takeBack.first = -1;
    if (first < 0) return;
    // Buttons, not directions: a press is a step up from the frame before.
    uint32_t presses = 0;
    for (int32_t frame = first; frame < endFrame; ++frame) {
        if (frame < 1) continue;
        const uint32_t now = g_recordedLocalInput[(uint32_t)frame % RING_SIZE];
        const uint32_t before = g_recordedLocalInput[(uint32_t)(frame - 1) % RING_SIZE];
        if (now & ~before & ~0xFu & ~TIMELINE_SKIP_FLAG) ++presses;
    }
    ++g_takeBack.changed;
    g_takeBack.wrongFrames += endFrame - first;
    g_takeBack.presses += presses;
    if (g_takeBack.lines < 12) {
        ++g_takeBack.lines;
        HookLog("Rollback check: frames %d-%d replayed: the local character's action at frame %d was %d "
                "and is now %d, %d frame(s) shown on the old one | %u local press(es) on those frames\n",
                startFrame, endFrame - 1, first, g_takeBack.was, g_takeBack.now, endFrame - first,
                presses);
    }
}

static void LogTakeBackSummary()
{
    HookLog("Rollback check: game summary: %u rollbacks, %u changed the local character's action "
            "(%u frames had been shown on the old one) | %u local presses fell on those frames\n",
            g_takeBack.rollbacks, g_takeBack.changed, g_takeBack.wrongFrames, g_takeBack.presses);
}

static void ResetTakeBack()
{
    g_takeBack = {0, 0, 0, 0, 0, -1, 0, 0};
    memset(g_playedActionFrame, 0, sizeof(g_playedActionFrame));
}

extern "C" uint32_t Controller_CaptureOpeningMember()
{
    const uint32_t logicalInput = ReadLocalLogicalInput();
    if (logicalInput & IN_RB)
        return 2;
    if (logicalInput & IN_LB)
        return 1;
    return 0;
}

// ---------------------------------------------------------------------------
// Skipping the intro and the winner's outro
// ---------------------------------------------------------------------------
// Natively both end early on a button read straight from a pad. In netplay
// that read is outside the synchronized inputs: each machine would leave the
// intro or the outro on a frame of its own. The read is answered from the
// input timeline instead, the one both players (and their spectators)
// simulate from: a face button from either player.
//
// The frame looked at is SKIP_INPUT_LAG behind the current one. That is at
// least the rollback window, so both players' inputs for it are confirmed by
// the time it is read: the answer is the same live and in any replay, and no
// rollback can move the frame the intro or the outro ends on. Only a press
// counts, not a button held since the loading.
// What is read there is a bit of its own (TIMELINE_SKIP_FLAG, declared with
// the timeline), set on the frame the local player presses an attack and never
// given to a character. It was set for as long as one was held until
// 2026-12-28: a player holding a button for a charge kept it set, and no
// press of either player's could be told from it. The attacks themselves must
// not be added to the timeline here: with no input delay the local characters are simulated from what
// their own input hook read, before anything added here, while the other
// peer and every replay would get the added bits (the outro desync of
// 2026-11-24, where the winner acted on them on one side only).
// The four attacks are 0xF0 in the logical layout cChrInput__buttonRemap
// produces. The pad read the native skip makes is answered in the pad's
// layout, where it tests the face buttons, 0xF000.
static constexpr uint32_t SKIP_ACTIONS = 0xF0;
static constexpr uint32_t SKIP_PAD_BUTTONS = IN_X | IN_Y | IN_A | IN_B;
static constexpr int32_t SKIP_INPUT_LAG = 16; // the largest rollback window there is

static uint32_t ConfirmedInputs(int32_t frame)
{
    if (frame < 0)
        return 0;
    if (Spectate_IsViewing())
        return Spectate_GetInput(0, frame) | Spectate_GetInput(1, frame);
    // Both sides start on neutral input.
    if (frame <= NeutralStartFrames())
        return 0;
    const uint32_t idx = (uint32_t)frame % RING_SIZE;
    const uint32_t remote = IsFrameConfirmed(frame) ? g_receivedInput[idx] : 0;
    return g_recordedLocalInput[idx] | remote;
}

static bool TimelineSkipPressed()
{
    const int32_t frame =
        (g_isResimulating ? g_resimulateCurrentFrame : GetGameFrameCount()) - SKIP_INPUT_LAG;
    if (frame < 1)
        return false;
    return (ConfirmedInputs(frame) & TIMELINE_SKIP_FLAG) != 0 &&
           (ConfirmedInputs(frame - 1) & TIMELINE_SKIP_FLAG) == 0;
}

// Characters do not necessarily read their pads during the intro or the
// outro, and the local side of the timeline is captured where they do. The
// local buttons are added here so a press reaches the timeline regardless.
static void CaptureLocalSkipInput()
{
    if (g_isResimulating || Spectate_IsViewing())
        return;
    static SkipPress press;
    if (press.Sample(GetGameFrameCount(), ReadLocalLogicalInput() & SKIP_ACTIONS))
        g_localPending |= TIMELINE_SKIP_FLAG;
}

// The same two for the result screen (native_result.cpp), whose own skips
// (the winner's quote, the score board's count-up) are taken from the
// timeline as well so that both players' screens move on together.
extern "C" bool Controller_TimelineSkipPressed()
{
    return Netplay_IsActive() && FrameStepper_IsBattleSynchronized() && TimelineSkipPressed();
}

extern "C" void Controller_CaptureSkipInput()
{
    if (Netplay_IsActive() && FrameStepper_IsBattleSynchronized())
        CaptureLocalSkipInput();
}

// While set, the raw pad read answers with this in place of any pad: the
// native skip test sees the timeline's press or nothing.
static bool g_padReadOverridden = false;
static uint32_t g_padReadValue = 0;

extern "C" void Controller_SetOpeningMembers(uint32_t team0Member,
                                               uint32_t team1Member)
{
    g_openingMembers[0] = team0Member <= 2 ? team0Member : 0;
    g_openingMembers[1] = team1Member <= 2 ? team1Member : 0;
    g_openingMembersValid = true;
}

extern "C" void Controller_ClearOpeningMembers()
{
    g_openingMembers[0] = 0;
    g_openingMembers[1] = 0;
    g_openingMembersValid = false;
}

// ---------------------------------------------------------------------------
// Allow native intro setup, but hold the countdown until both peers are ready.
// ---------------------------------------------------------------------------
static void(__fastcall* oStepIntro)(uint64_t param_1) = nullptr;
static void(__fastcall* oStepFighting)(uint64_t param_1) = nullptr;
static void(__fastcall* oStepResult8)(uint64_t param_1) = nullptr;
static void(__fastcall* oStepResult9_10_11)(uint64_t param_1) = nullptr;
extern "C" bool FrameStepper_IsBattleSynchronized();
extern "C" uint32_t FrameStepper_GetBattleGeneration();
extern "C" bool FrameStepper_IsMatchRestartPending();
extern "C" bool FrameStepper_IsDesyncCheckReady();
extern "C" void FrameStepper_NotifyFighting();

static void __fastcall hkStepIntro(uint64_t param_1)
{
    RollbackHookProfileScope profile(RollbackHookProfileId::StepIntro);
    if (!Netplay_IsActive()) {
        oStepIntro(param_1);
        return;
    }

    auto setNextStep = (void(__fastcall*)(uint64_t, int))_addr(0x14000AE00);
    if (FrameStepper_IsBattleSynchronized()) {
        if (AutoTest_IsActive()) {
            setNextStep(param_1, 3);
            return;
        }
        // The intro plays, and the game's own skip is taken on a face button
        // from either player, read from confirmed frames of the timeline.
        CaptureLocalSkipInput();
        g_padReadOverridden = true;
        g_padReadValue = TimelineSkipPressed() ? SKIP_PAD_BUTTONS : 0;
        oStepIntro(param_1);
        g_padReadOverridden = false;
        return;
    }

    oStepIntro(param_1);

    // Cancel any native transition queued before the battle barrier releases.
    if (*(int32_t*)(param_1 + 0xDC) >= 0)
        setNextStep(param_1, -1);
}

// Use shared-frame time for native checks, then undo the offline delta increment.
static void ApplySynchronizedFightTime(uint64_t sAction)
{
    if (!sAction || !Netplay_IsActive() || !FrameStepper_IsBattleSynchronized())
        return;

    int32_t frame = g_isResimulating ? g_resimulateCurrentFrame : GetGameFrameCount();
    if (frame < 0)
        return;

    if (g_fightFrameBase < 0)
    {
        g_fightFrameBase = frame;
        //HookLog("Netplay: captured sAction fight-time baseline at frame %d\n", frame);
    }

    int32_t elapsedFrames = frame - g_fightFrameBase;
    if (elapsedFrames < 0)
        elapsedFrames = 0;

    // Match native online timing: integer frame division yields whole seconds.
    float elapsedSeconds = (float)(elapsedFrames / 60);
    float remainingSeconds = 180.0f - elapsedSeconds;
    if (remainingSeconds < 0.0f)
        remainingSeconds = 0.0f;

    *(float*)(sAction + 0xF8)  = remainingSeconds; // mRTimeLimit
    *(float*)(sAction + 0xFC)  = elapsedSeconds;   // mRTimePass
    *(float*)(sAction + 0x100) = elapsedSeconds;   // mRTimePass2
    *(float*)(sAction + 0x104) = elapsedSeconds;   // mTimePass
}

static void __fastcall hkStepFighting(uint64_t sAction)
{
    RollbackHookProfileScope profile(RollbackHookProfileId::StepFighting);
    FrameStepper_NotifyFighting();
    ApplySynchronizedFightTime(sAction);
    oStepFighting(sAction);
    ApplySynchronizedFightTime(sAction);
}

static bool IsEitherPlayerResultContinuePressed()
{
    auto getManager = (uint64_t(__fastcall*)())_addr(ADDR_MVC3_MGR_GET_INSTANCE);
    auto getPlayerPad = (int32_t(__fastcall*)(uint64_t, uint32_t))
        _addr(ADGR_MGR_GET_PLAYER_CHAR);
    auto getPad = (uint64_t(__fastcall*)())_addr(ADDR_PAD_GET_INSTANCE);
    auto getRawInput = (uint32_t(__fastcall*)(uint64_t, uint32_t))
        _addr(ADDR_PAD_RAW_INPUT);
    auto getUnitFlags = (uint32_t(__fastcall*)(uint64_t))
        _addr(ADDR_PAD_UNIT_FLAGS);

    const uint64_t manager = getManager();
    const uint64_t pad = getPad();
    if (!manager || !pad)
        return false;

    const uint32_t continueMask = getUnitFlags(pad);
    for (uint32_t team = 0; team < 2; ++team) {
        const int32_t padIndex = getPlayerPad(manager, team);
        if (padIndex >= 0 && (getRawInput(pad, (uint32_t)padIndex) & continueMask))
            return true;
    }
    return false;
}


static void __fastcall hkStepResult8(uint64_t sAction)
{
    if (Netplay_IsActive() && !Spectate_IsViewing()) {
        Replay_RecResult(*(int32_t*)(sAction + 0x114));
        Spectate_RecResult(*(int32_t*)(sAction + 0x114));
    }
    if (Netplay_IsActive() && (LobbyFlow_InRoomMatch() || Spectate_IsViewing())) {
        // Room matches are sets: the lobby counts this game, and what follows
        // it is chosen by both players on the game's own result menu
        // (native_result.h). Nothing restarts from a button here. A spectator
        // runs the same outro from the same inputs.
        if (!Spectate_IsViewing()) {
            LobbyFlow_OnResultPhase(*(int32_t*)(sAction + 0x114));
            if (FrameStepper_IsMatchRestartPending())
                return;
        }
        // The outro's own skip, on a face button from either player read
        // from the input timeline (the game tests its confirm mask).
        CaptureLocalSkipInput();
        g_padReadOverridden = true;
        g_padReadValue = 0;
        if (FrameStepper_IsBattleSynchronized() && TimelineSkipPressed()) {
            using GetInstanceFn = uint64_t(__fastcall*)();
            using GetMaskFn = uint32_t(__fastcall*)(uint64_t);
            const uint64_t pad = ((GetInstanceFn)_addr(ADDR_PAD_GET_INSTANCE))();
            g_padReadValue = pad ? ((GetMaskFn)_addr(ADDR_PAD_UNIT_FLAGS))(pad) : 0;
        }
        oStepResult8(sAction);
        g_padReadOverridden = false;
        return;
    }
    if (Netplay_IsActive()) {
        LobbyFlow_OnResultPhase(*(int32_t*)(sAction + 0x114));
        if (!FrameStepper_IsMatchRestartPending() && LobbyFlow_AllowResultRestart() &&
            IsEitherPlayerResultContinuePressed()) {
            FrameStepper_RequestMatchRestart();
        }
        if (FrameStepper_IsMatchRestartPending())
            return;
    }

    oStepResult8(sAction);
}

static void __fastcall hkStepResult9_10_11(uint64_t sAction)
{
    // A spectator has no say on the result screen: its menu never runs, and
    // the restart or the end of the match arrives with the feed.
    if (Netplay_IsActive() && Spectate_IsViewing())
        return;
    if (Netplay_IsActive() && LobbyFlow_InRoomMatch()) {
        // The result menu is up: the rematch waits for both players' choice
        // there (LobbyFlow_GameTick acts on it) and is then the synchronized
        // restart. The native handler is never run: in versus all it does is
        // restart the match by itself (restart mode 1, step 12) once it is
        // let through, and what holds it back while the menu is up is not
        // part of a rollback. A replay of these frames ran it, and that peer
        // alone went back into the intro (desync of 2026-11-24).
        LobbyFlow_OnResultPhase(*(int32_t*)(sAction + 0x114));
        return;
    } else if (Netplay_IsActive()) {
        LobbyFlow_OnResultPhase(*(int32_t*)(sAction + 0x114));
        if (!FrameStepper_IsMatchRestartPending() && LobbyFlow_AllowResultRestart() &&
            IsEitherPlayerResultContinuePressed()) {
            FrameStepper_RequestMatchRestart();
        }
        if (FrameStepper_IsMatchRestartPending())
            return;
    }

    oStepResult9_10_11(sAction);
}

// ---------------------------------------------------------------------------
// Frame boundaries: receive/resolve input before the tick; schedule/send captures after it.
// ---------------------------------------------------------------------------
// Since the hold began (BeginInputHold).
static uint32_t g_inputPacketsSeen = 0;
static uint32_t g_inputRequestsSeen = 0;
static uint32_t g_inputRequestsAnswered = 0;

static void TakeRemoteSuggestion()
{
    InputSuggestionPacket packet;
    if (!Netplay_TakeInputSuggestion(&packet) ||
        packet.battle_generation != FrameStepper_GetBattleGeneration() ||
        packet.target_frame < 0 || packet.target_frame > g_netFrameCount + 2 * MAX_HISTORY)
        return;
    g_remoteSuggestion = {true, packet.target_frame, packet.input};
    g_suggestionsToCheck[g_suggestionsToCheckNext++ % 8] = {packet.target_frame, packet.input};
    ++g_gameNetStats.suggestions;
}

static void DrainAndProcessPackets()
{
    TakeRemoteSuggestion();
    InputPacket inPkt;
    int64_t arrivalQpc = 0;
    while (Netplay_GetInboundPacket(inPkt, &arrivalQpc))
    {
        if (inPkt.battle_generation != FrameStepper_GetBattleGeneration())
            continue;
        ++g_inputPacketsSeen;
        SampleTimeSync(inPkt, arrivalQpc);

        QueueInboundChecksum(inPkt);

        uint16_t acceptedMask = 0;
        uint16_t changedMask = 0;
        uint16_t priorConfirmedMask = 0;
        // Packet slots map to consecutive absolute execution frames.
        size_t framesToProcess = NET_HISTORY_SIZE;
        for (size_t i = 0; i < framesToProcess; i++)
        {
            int32_t targetFrame = (int32_t)inPkt.start_frame + (int32_t)i;
            if (targetFrame >= 0)
            {
                bool wasConfirmed = IsFrameConfirmed(targetFrame);
                if (wasConfirmed) priorConfirmedMask |= (uint16_t)(1u << i);
                // Accept revisions to future input, but keep confirmed past input fixed.
                if (!IsFrameConfirmed(targetFrame) || targetFrame > g_netFrameCount)
                {
                    uint32_t idx = (uint32_t)targetFrame % RING_SIZE;
                    uint32_t previous = g_receivedInput[idx];
                    if (!wasConfirmed || previous != inPkt.inputs[i])
                        changedMask |= (uint16_t)(1u << i);
                    acceptedMask |= (uint16_t)(1u << i);
                    g_receivedInput[idx] = inPkt.inputs[i];
                    g_confirmedFrame[idx] = targetFrame;
                    Rollback_UpdateRemoteInput(targetFrame, inPkt.inputs[i]);
                    // The newest suggestion for this frame, against what came.
                    for (uint32_t back = 1; back <= 8; ++back) {
                        auto& suggestion = g_suggestionsToCheck[(g_suggestionsToCheckNext - back) % 8];
                        if (suggestion.target != targetFrame) continue;
                        ++g_gameNetStats.suggestionsChecked;
                        if (suggestion.input == inPkt.inputs[i])
                            ++g_gameNetStats.suggestionsRight;
                        for (auto& other : g_suggestionsToCheck)
                            if (other.target == targetFrame) other.target = -1;
                        break;
                    }
                }

                // Track the newest remote frame for prediction.
                if (targetFrame > g_lastRemoteFrame)
                {
                    g_lastRemoteFrame = targetFrame;
                    g_lastRemoteInput = inPkt.inputs[i];
                }
            }
        }

        LogReceivedPacket(inPkt);
        TraceInputPacket("IPRX", "frame-start", g_netFrameCount, inPkt, 0,
                         acceptedMask, changedMask, priorConfirmedMask);
    }
}

// ---------------------------------------------------------------------------
// Input repair. An input packet carries the sender's newest NET_HISTORY_SIZE
// frames. A game held up for a while (a hitch, a dragged window) can come back
// to find the peer's packets have moved on past frames it never saw: the peer
// ran on to the end of its rollback budget, and only the newest packets were
// kept while nobody was reading them. Those frames were never sent again, so
// this game could not go on, the peer was waiting for this game, and both sat
// in "waiting for opponent" until one left.
//
// Now the game that finds such a hole asks for it, and the peer answers with
// the frames from there on.
// ---------------------------------------------------------------------------
static constexpr uint64_t INPUT_REQUEST_INTERVAL_MS = 50;

// `frame` is unconfirmed and holding the game up. A hole only if the peer has
// already sent input for a later frame; otherwise it just has not got there.
static void RequestMissingInput(int32_t frame)
{
    static uint64_t lastRequest = 0;
    // Called after a drain, which may just have brought the frame.
    if (frame < 0 || g_lastRemoteFrame <= frame || IsFrameConfirmed(frame)) return;
    const uint64_t now = GetTickCount64();
    if (now - lastRequest < INPUT_REQUEST_INTERVAL_MS) return;
    lastRequest = now;
    static int32_t lastLogged = -1;
    if (lastLogged != frame) {
        lastLogged = frame;
        HookLog("Netplay: asking the peer to resend input from frame %d (newest seen %d, local %d)\n",
                frame, g_lastRemoteFrame, g_netFrameCount);
    }
    Netplay_SendInputRequest(FrameStepper_GetBattleGeneration(), frame);
}

// The peer asked for our input from a frame on: send that span once.
static void AnswerInputRequest()
{
    uint32_t generation = 0;
    int32_t first = -1;
    if (!Netplay_TakeInputRequest(&generation, &first)) return;
    ++g_inputRequestsSeen;
    if (generation != FrameStepper_GetBattleGeneration() || first < 0 || g_netFrameCount < 0)
        return;
    // Every frame of a packet is taken as real input by the receiver, so the
    // span must hold only frames that have been scheduled. If it would run
    // past the newest one, the ordinary packets already cover the request.
    int32_t newest = -1;
    for (int32_t frame = g_netFrameCount + MAX_HISTORY - 1; frame >= first; --frame) {
        if (g_scheduledLocalFrame[(uint32_t)frame % RING_SIZE] == frame) {
            newest = frame;
            break;
        }
    }
    if (newest < 0 || first + MAX_HISTORY - 1 > newest) return;

    InputPacket packet = {};
    packet.battle_generation = generation;
    packet.checksum_frame = 0xFFFFFFFFu;
    packet.start_frame = (uint32_t)first;
    packet.flags = INPUT_FLAG_REAL;
    packet.sender_delay = g_delayFrames;
    for (int i = 0; i < MAX_HISTORY; ++i) {
        const int32_t frame = first + i;
        const uint32_t idx = (uint32_t)frame % RING_SIZE;
        if (g_scheduledLocalFrame[idx] != frame) return; // older than we still hold
        packet.inputs[i] = g_scheduledLocalInput[idx];
    }
    static int32_t lastLogged = -1;
    if (lastLogged != first) {
        lastLogged = first;
        HookLog("Netplay: resending input frames [%d-%d] at the peer's request (local %d)\n",
                first, first + MAX_HISTORY - 1, g_netFrameCount);
    }
    Netplay_SendRepairPacket(packet);
    ++g_inputRequestsAnswered;
}

// The hold log: what arrived while the game stood still for the opponent's
// input. Their newest frame not moving while their packets arrive means their
// game was not advancing; it jumping ahead means they played on and their
// packets did not get here (Steam silent: the connection; the bridge thread
// paused: this machine).
void SteamTransport_TakeGaps(char* out, size_t size);
static int32_t g_holdRemoteFrame = -1;
static uint64_t g_holdNextReport = 0;

static void BeginInputHold()
{
    g_holdRemoteFrame = g_lastRemoteFrame;
    g_holdNextReport = GetTickCount64() + 5000;
    g_inputPacketsSeen = g_inputRequestsSeen = g_inputRequestsAnswered = 0;
    SteamTransport_TakeGaps(nullptr, 0);
}

static void LogInputHold(uint64_t since, bool ended)
{
    char steam[160];
    SteamTransport_TakeGaps(steam, sizeof(steam));
    HookLog("Netplay: %s %llu ms for the opponent's input | frame %d needs their %d; their newest "
            "went %d -> %d | %u input packets from them, %u requests to resend (%u answered)%s | "
            "ping %u ms t=%lu\n",
            ended ? "held" : "still held after",
            static_cast<unsigned long long>(GetTickCount64() - since), g_netFrameCount,
            g_netFrameCount - g_rollbackFrames, g_holdRemoteFrame, g_lastRemoteFrame,
            g_inputPacketsSeen, g_inputRequestsSeen, g_inputRequestsAnswered, steam,
            Netplay_GetRTT(), GetTickCount());
}

static bool WaitForConfirmedFrame(int32_t frame, const char* reason)
{
    if (IsFrameConfirmed(frame) || !Netplay_IsActive())
        return true;

    LagDiagnosticScope diagnostic(LagMetric::InputWait);
    const int32_t remoteBefore = g_lastRemoteFrame;
    LARGE_INTEGER waitStart;
    QueryPerformanceCounter(&waitStart);
    Rollback_FreezeWatchdogHeartbeat(reason, g_netFrameCount);
    //HookLog("Netplay: waiting for remote input frame %d (%s, local=%d, lastRemote=%d)\n",
    //        frame, reason, g_netFrameCount, g_lastRemoteFrame);
    while (!IsFrameConfirmed(frame) && Netplay_IsActive() &&
           !Netplay_HasInboundRestartMatch())
    {
        SwitchToThread();
        DrainAndProcessPackets();
        AnswerInputRequest();
        RequestMissingInput(frame);
    }
    LagDiagnostics_RecordWait(LagMetric::InputWait, frame, remoteBefore, g_lastRemoteFrame,
                              g_delayFrames, g_rollbackFrames);
    NoteInputWait(waitStart.QuadPart);
    if (!IsFrameConfirmed(frame) && Netplay_HasInboundRestartMatch()) {
        Rollback_FreezeWatchdogHeartbeat("restart pending", g_netFrameCount);
        HookLog("Netplay: interrupted %s wait for pending match restart at frame %d\n",
                reason, g_netFrameCount);
        return false;
    }
    Rollback_FreezeWatchdogHeartbeat("confirmed-frame-wait-complete",
                                     g_netFrameCount);
    //HookLog("Netplay: remote input frame %d wait complete (active=%d, lastRemote=%d)\n",
    //        frame, Netplay_IsActive() ? 1 : 0, g_lastRemoteFrame);
    return IsFrameConfirmed(frame) || !Netplay_IsActive();
}

static bool WaitForPredictionBudgetFrame(int32_t frame)
{
    LagDiagnosticScope diagnostic(LagMetric::PredictionWait);
    const int32_t remoteBefore = g_lastRemoteFrame;
    LARGE_INTEGER waitStart;
    QueryPerformanceCounter(&waitStart);
    SetPredictionBudgetExhausted();
    Rollback_FreezeWatchdogHeartbeat("prediction budget exhausted",
                                     g_netFrameCount);
    // Asked for before the loop as well: once the popup is up the loop is not
    // entered any more, and this is then called once a frame.
    RequestMissingInput(frame);
    if (GetTickCount64() >= g_holdNextReport) {
        g_holdNextReport += 5000;
        LogInputHold(g_predictionBudgetExhaustedSince, false);
    }
    while (!IsFrameConfirmed(frame) && Netplay_IsActive() &&
           !Netplay_HasInboundRestartMatch() &&
           !Controller_ShouldShowPredictionBudgetExhausted())
    {
        SwitchToThread();
        DrainAndProcessPackets();
        AnswerInputRequest();
        RequestMissingInput(frame);
    }

    LagDiagnostics_RecordWait(LagMetric::PredictionWait, frame, remoteBefore, g_lastRemoteFrame,
                              g_delayFrames, g_rollbackFrames);
    NoteInputWait(waitStart.QuadPart);
    if (IsFrameConfirmed(frame)) {
        ClearPredictionBudgetExhausted();
        Rollback_FreezeWatchdogHeartbeat("prediction-budget-wait-complete",
                                         g_netFrameCount);
        return true;
    }
    if (!Netplay_IsActive() || Netplay_HasInboundRestartMatch())
        ClearPredictionBudgetExhausted();
    return false;
}

// sAction's step (+0xD8) from which frames are checked for a rollback.
static bool IsPastIntroStep()
{
    typedef uint64_t(__fastcall* GetAction_t)();
    static GetAction_t getAction = (GetAction_t)_addr(0x140001A90);
    const uint64_t action = getAction();
    return (action ? *(int*)(action + 0xD8) : 0) >= 2;
}

// The earliest frame in [checkStart, checkEnd) that was played on input the
// opponent's packets have since disproved, or on a guess a suggestion has
// since replaced; -1 if there is none.
static int32_t FindEarliestConflict(int32_t checkStart, int32_t checkEnd)
{
    // The intro's frames are played on neutral input and no replay begins in
    // them (Controller_FirstRollbackFrame). A guess of theirs that proved
    // wrong is no conflict: it was found again at every look until it left
    // the window, counted as a rollback each time and never played, and once
    // the intro was over the frames after it were played again for nothing.
    const int32_t firstFrame = Controller_FirstRollbackFrame();
    if (checkStart < firstFrame) checkStart = firstFrame;
    for (int32_t f = checkStart; f < checkEnd; f++)
    {
        if (IsFrameConfirmed(f))
        {
            if (g_receivedInput[(uint32_t)f % RING_SIZE] != g_usedRemoteInput[(uint32_t)f % RING_SIZE])
                return f;
        }
        else if (g_remoteSuggestion.valid && f >= g_remoteSuggestion.target &&
                 f >= Controller_FirstRollbackFrame())
        {
            // A suggestion came for a frame already played on the old
            // guess: it is played again on the new one now, a frame
            // or so before the real input would have forced it. Only
            // ever towards a suggestion: a frame played on one that
            // has since been replaced waits for its real input.
            bool suggested = false;
            const uint32_t predicted = PredictRemoteInput(f, nullptr, &suggested);
            if (suggested && predicted != g_usedRemoteInput[(uint32_t)f % RING_SIZE])
                return f;
        }
    }
    return -1;
}

// Asks for the frames from `earliestConflict` to the current one to be played
// again, on the opponent's input where it has come.
static void RequestCorrection(int32_t earliestConflict)
{
    // Patch snapshots with confirmed remote input where available.
    for (int32_t f = earliestConflict; f < g_netFrameCount; f++)
    {
        uint32_t idx = (uint32_t)f % RING_SIZE;
        uint32_t trueLocal = 0;
        Rollback_GetSnapshotInputs(f, &trueLocal, nullptr);
        uint32_t trueRemote = IsFrameConfirmed(f)
            ? g_receivedInput[idx]
            : g_usedRemoteInput[idx];
        Rollback_UpdateSnapshotInputs(f, trueLocal, trueRemote);
    }

    RecordRollbackDepth(g_netFrameCount - earliestConflict);
    Rollback_RequestReSimulate(earliestConflict, g_netFrameCount);
}

// ---------------------------------------------------------------------------
extern "C" void Controller_OnFrameStart()
{
    g_preRenderInputReady = false;
    g_frameStartLookDue = false;
    LagDiagnosticScope diagnostic(LagMetric::ControllerStart);
    if (!Netplay_IsActive()) {
        ClearPredictionBudgetExhausted();
        return;
    }

    g_netFrameCount = GetGameFrameCount();
    // If sReplay isn't ready yet, skip packet processing this frame.
    if (g_netFrameCount < 0) return;
    ++g_gameNetStats.frames;

    // Keep the native replay cursor on the shared frame epoch.
    uint64_t sReplay = *(uint64_t*)_addr(G_PSREPLAY_PTR);
    if (sReplay) {
        *(int32_t*)(sReplay + 0x54) = g_netFrameCount;
        g_gameFrameBase = 0;
    }

    // The frame clock: this frame begins now, where its input is decided
    // (shortly before its pacing deadline, FrameSchedule_WaitForDecision).
    // Outgoing packets are stamped from it and arriving ones are measured
    // against it (time sync).
    {
        LARGE_INTEGER qpc;
        if (!g_qpcFrequency) {
            QueryPerformanceFrequency(&qpc);
            g_qpcFrequency = qpc.QuadPart;
        }
        QueryPerformanceCounter(&qpc);
        g_frameStartQpc = qpc.QuadPart;
        Netplay_SetFrameClock(FrameStepper_IsBattleSynchronized() ? g_netFrameCount : -1,
                              g_frameStartQpc);
    }

    ApplyScheduledDelayIfReady();

    g_localPending = 0;

    // Use the same packet acceptance rules here and inside waits.
    {
        LagDiagnosticScope packetDiagnostic(LagMetric::PacketDrain);
        DrainAndProcessPackets();
        AnswerInputRequest();
    }

    // Confirm completed frames before changing the rollback window.
    // Do not wait for current-frame input: zero-delay peers have not sent it yet.
    if (IsRollbackChangeDue())
    {
        const int32_t lastCompletedFrame = g_netFrameCount - 1;
        if (lastCompletedFrame >= 0) {
            if (!WaitForConfirmedFrame(lastCompletedFrame,
                                       "rollback setting transition"))
                return;
        }
    }

    if (g_rollbackFrames > 0)
    {
        // Check rollback only after the intro step begins.
        if (IsPastIntroStep())
        {
            // Input delay does not extend the prediction window.
            int32_t predictionBudget = g_rollbackFrames;
            if (g_netFrameCount > predictionBudget)
            {
                int32_t oldestRequiredFrame = g_netFrameCount - predictionBudget;
                if (!IsFrameConfirmed(oldestRequiredFrame)) {
                    if (!WaitForPredictionBudgetFrame(oldestRequiredFrame))
                        return;
                }
            }

        // The whole rollback window is scanned every frame: a frame in it is
        // played again as soon as its input is known to have been wrong, and
        // again if a later packet corrects more of it.
        if (g_netFrameCount > 0)
        {
            // Include the oldest frame covered by the prediction-budget wait.
            int32_t checkStart = g_netFrameCount - predictionBudget;
            if (checkStart < 0) checkStart = 0;
            const int32_t earliestConflict = FindEarliestConflict(checkStart, g_netFrameCount);
            if (earliestConflict >= 0)
            {
                // Placeholder for committing confirmed frames before the conflict.
                for (int32_t f = checkStart; f < earliestConflict; f++)
                {
                    if (IsFrameConfirmed(f))
                    {
                    }
                }

                RequestCorrection(earliestConflict);
            }
            else
            {
                // Clear prediction flags for confirmed inputs that matched.
                int32_t correctPredictions = 0;
                for (int32_t f = checkStart; f < g_netFrameCount; f++)
                {
                    uint32_t idx = (uint32_t)f % RING_SIZE;
                    if (IsFrameConfirmed(f) &&
                        g_predictedInput[idx] && g_predictedFrame[idx] == f)
                    {
                        //HookLog("Prediction confirmed frame %d: input=0x%08X\n",
                        //        f, g_receivedInput[idx]);
                        correctPredictions++;
                        g_predictedInput[idx] = false;
                    }
                }
                if (correctPredictions > 0)
                {
                    //HookLog("  >>> All predictions correct for frames [%d, %d) (%d frames verified)\n",
                            //checkStart, g_netFrameCount, correctPredictions);
                }

                for (int32_t f = checkStart; f <= g_netFrameCount; f++)
                {
                    if (IsFrameConfirmed(f))
                    {
                    }
                }
            }
            }
        }
        ClearPredictionBudgetExhausted();
    }
    else
    {
        ClearPredictionBudgetExhausted();
        // Delay-only mode must confirm the current frame before simulation.
        int32_t neededFrame = g_netFrameCount;
        if (!WaitForConfirmedFrame(neededFrame, "delay mode"))
            return;
    }

    // Resolve remote input once for all characters in this tick.
    Controller_ResolveRemoteInput(g_netFrameCount);
    Controller_MarkFrameInputProcessed(g_netFrameCount);

    // Attach resolved input to the snapshot saved before this hook.
    if (g_rollbackFrames > 0)
    {
        uint32_t idx = (uint32_t)g_netFrameCount % RING_SIZE;
        uint32_t localInput = g_scheduledLocalFrame[idx] == g_netFrameCount
            ? g_scheduledLocalInput[idx] : 0;
        Rollback_UpdateSnapshotInputs(
            g_netFrameCount, localInput, g_usedRemoteInput[idx]);
    }

    UpdateTimeSync();
    UpdateAverageRollbackFrames();
    g_preRenderInputReady = true;
    g_frameStartLookDue = true;
}

// The second look for the opponent's input, as the frame starts.
//
// Controller_OnFrameStart decides a margin before the frame's deadline
// (frame_schedule.cpp). Packets that come in that margin and in the wait for
// the deadline are taken here, after the wait, after the controller has been
// read and the local input sent (hkNativeInput, rollback_hooks.cpp), and
// before anything of the tick runs:
//  - where they bring this frame's own input, it is played instead of a
//    guess, and the one-frame rollback the guess would have cost at the next
//    frame does not happen;
//  - where they disprove earlier frames, those are played again now
//    (Rollback_CorrectAtFrameStart) instead of at the next frame's decision:
//    the wrong frame is not drawn once more, and the rollback is a frame
//    shorter. That correction takes its time after the frame has started,
//    and the frame is that much late.
extern "C" void Controller_ResolveInputAtFrameStart()
{
    // Controller_OnFrameStart decided this frame, and nothing has ended or
    // reset it since. Once a frame.
    const bool due = g_frameStartLookDue;
    g_frameStartLookDue = false;
    if (!due || g_isResimulating || !Netplay_IsActive() ||
        g_rollbackFrames <= 0 || g_netFrameCount < 0 ||
        !FrameStepper_IsBattleSynchronized() || FrameStepper_IsMatchRestartPending())
        return;
    const bool correct = g_netFrameCount > 0 && IsPastIntroStep();
    const bool inputMissing = !IsFrameConfirmed(g_netFrameCount);
    if (!correct && !inputMissing) return;
    {
        LagDiagnosticScope packetDiagnostic(LagMetric::PacketDrain);
        DrainAndProcessPackets();
    }
    bool corrected = false;
    if (correct) {
        int32_t checkStart = g_netFrameCount - g_rollbackFrames;
        if (checkStart < 0) checkStart = 0;
        const int32_t conflict = FindEarliestConflict(checkStart, g_netFrameCount);
        if (conflict >= 0) {
            LARGE_INTEGER started;
            QueryPerformanceCounter(&started);
            RequestCorrection(conflict);
            // Plays the frames again and takes this frame's snapshot anew.
            corrected = Rollback_CorrectAtFrameStart();
            if (corrected) {
                GameNetStats& s = g_gameNetStats;
                ++s.correctionsAtFrameStart;
                const double ms = MsSince(started.QuadPart);
                ++s.correctionTime[TimeBucket(ms, 0.5, 5)];
                s.correctionSumMs += ms;
                if (ms > s.longestCorrectionMs) s.longestCorrectionMs = static_cast<float>(ms);
            }
        }
    }
    // The decision settled this frame's input and nothing has changed it.
    if (!inputMissing && !corrected) return;
    // Their input if it came, otherwise the guess again (a suggestion may
    // have come instead).
    Controller_ResolveRemoteInput(g_netFrameCount);
    Controller_MarkFrameInputProcessed(g_netFrameCount);
    const uint32_t idx = (uint32_t)g_netFrameCount % RING_SIZE;
    const uint32_t localInput = g_scheduledLocalFrame[idx] == g_netFrameCount
        ? g_scheduledLocalInput[idx] : 0;
    Rollback_UpdateSnapshotInputs(g_netFrameCount, localInput, g_usedRemoteInput[idx]);
    if (inputMissing && IsFrameConfirmed(g_netFrameCount)) ++g_gameNetStats.inputsAtFrameStart;
}

// ---------------------------------------------------------------------------
// Sum integer-truncated positions/HP, action IDs, and per-character RNG hashes.
// Character order does not affect the sum.
// ---------------------------------------------------------------------------
// cChr::mChrF bit 0 closes cChr::isMoveActive (0x14F0); mParentChrInfo's
// character pointer is at 0x6690 + 8.
static constexpr uint64_t CHR_FLAGS_OFFSET = 0x14F0;
static constexpr uint32_t CHR_FLAG_MOVE_STOPPED = 1;
static constexpr uint64_t CHR_PARENT_OFFSET = 0x6698;

// The checksum is the sum of four parts, kept apart for diagnosis: positions,
// life, action ids and the per-character RNG hashes.
static uint32_t g_checksumParts[4] = {};
// ...and the RNG hash of each team member on its own (team * 3 + member).
static uint32_t g_checksumRng[6] = {};

static uint32_t ComputeChecksum()
{
    std::memset(g_checksumParts, 0, sizeof(g_checksumParts));
    std::memset(g_checksumRng, 0, sizeof(g_checksumRng));
    uint64_t sCharacter = *(uint64_t*)_addr(PTR_SCHARACTER);
    if (!sCharacter) return 0;

    uint32_t cs = 0;
    for (int ti = 0; ti < 2; ++ti)
    {
        uint64_t team = sCharacter + (ti == 0 ? TEAM0_OFFSET : TEAM1_OFFSET);
        uint64_t node = team + TEAM_FIRST_NODE_OFFSET;
        while (node)
        {
            uint64_t character = *(uint64_t*)(node + NODE_CHR_OFFSET);
            // A helper character (Frank West's zombies) sits in the team list
            // with its move gate closed until its parent uses it. The game
            // parks it while the match loads, before the peers synchronize, so
            // its frozen action and clock depend on local load timing. Nothing
            // simulates it in that state; it rejoins the sum when it wakes.
            const bool dormantHelper = character &&
                (*(uint32_t*)(character + CHR_FLAGS_OFFSET) & CHR_FLAG_MOVE_STOPPED) &&
                *(uint64_t*)(character + CHR_PARENT_OFFSET);
            if (character && !dormantHelper)
            {
                int32_t qx = (int32_t)*(float*)(character + 0x50);
                int32_t qy = (int32_t)*(float*)(character + 0x54);
                int32_t hp = (int32_t)*(float*)(character + 0x1550);
                cs += (uint32_t)(qx < 0 ? -qx : qx);
                cs += (uint32_t)(qy < 0 ? -qy : qy);
                cs += (uint32_t)(hp < 0 ? -hp : hp);
                cs += *(uint32_t*)(character + 0x1310); // actionId
                g_checksumParts[0] += (uint32_t)(qx < 0 ? -qx : qx) + (uint32_t)(qy < 0 ? -qy : qy);
                g_checksumParts[1] += (uint32_t)(hp < 0 ? -hp : hp);
                g_checksumParts[2] += *(uint32_t*)(character + 0x1310);

                // Hash each character's RNG separately to keep the sum order-independent.
                const uint32_t* characterRng =
                    (const uint32_t*)(character + 0x2D80);
                uint32_t rngHash = 2166136261u;
                for (int i = 0; i < 4; ++i)
                    rngHash = (rngHash ^ characterRng[i]) * 16777619u;
                cs += rngHash;
                g_checksumParts[3] += rngHash;
                const int32_t member = *(int32_t*)(character + 0x2DAC); // mDefMemberId
                if (member >= 0 && member < 3 && !*(uint64_t*)(character + CHR_PARENT_OFFSET))
                    g_checksumRng[ti * 3 + member] = rngHash;
            }
            node = *(uint64_t*)(node + NODE_NEXT_OFFSET);
        }
    }

    return cs;
}

// Whether every frame of the rollback window before `frame` was played on the
// input the opponent sent. Where one was not, the frames after it stand on a
// wrong state until it is played again, whatever their own input was: a packet
// taken while a rollback is replaying confirms later frames of that replay as
// played and leaves an earlier one wrong until the next look for conflicts
// (the false desync of 2026-12-17, d56c75286ef095ff-g7).
static bool EarlierInputsSettled(int32_t frame)
{
    int32_t first = frame - g_rollbackFrames;
    if (first < Controller_FirstRollbackFrame()) first = Controller_FirstRollbackFrame();
    for (int32_t f = first; f < frame; ++f)
    {
        const uint32_t idx = (uint32_t)f % RING_SIZE;
        if (!IsFrameConfirmed(f) || g_processedRemoteFrame[idx] != f ||
            g_processedRemoteInput[idx] != g_receivedInput[idx])
            return false;
    }
    return true;
}

extern "C" void Controller_RecordFrameChecksum(int32_t frame)
{
    LagDiagnosticScope diagnostic(LagMetric::Checksum);
    if (!FrameStepper_IsDesyncCheckReady() ||
        FrameStepper_IsMatchRestartPending() ||
        frame < DESYNC_SKIP_FRAMES)
        return;
    uint32_t idx = (uint32_t)frame % RING_SIZE;
    g_localChecksum[idx] = ComputeChecksum();
    std::memcpy(g_localChecksumParts[idx], g_checksumParts, sizeof(g_checksumParts));
    std::memcpy(g_localChecksumRng[idx], g_checksumRng, sizeof(g_checksumRng));
    g_localChecksumFrame[idx] = frame;
    g_localChecksumRemoteInput[idx] = g_processedRemoteInput[idx];
    g_localChecksumAdvertisedFrame[idx] = -1;
    g_localChecksumConfirmed[idx] =
        g_processedRemoteFrame[idx] == frame && IsFrameConfirmed(frame) &&
        g_localChecksumRemoteInput[idx] == g_receivedInput[idx] &&
        EarlierInputsSettled(frame);

    // Re-recording a frame invalidates its previous checksum comparison.
    if (g_desyncChecked[idx] == frame)
    {
        g_desyncChecked[idx] = -1;
        g_desyncMismatch[idx] = false;
    }
}

// Both sides' checksums of a frame, for a desync's replay. Bit 0 of the result:
// the local one is there; bit 1: the remote one.
extern "C" int Controller_GetChecksumPair(int32_t frame, uint32_t* local, uint32_t* remote)
{
    if (frame < 0)
        return 0;
    const uint32_t idx = (uint32_t)frame % RING_SIZE;
    int valid = 0;
    if (g_localChecksumFrame[idx] == frame) {
        *local = g_localChecksum[idx];
        valid |= 1;
    }
    if (g_remoteChecksumFrame[idx] == frame) {
        *remote = g_remoteChecksum[idx];
        valid |= 2;
    }
    return valid;
}

// This side's checksum of a frame with its parts (positions, life, actions,
// RNG) and each team member's RNG hash, while the ring still holds it.
extern "C" bool Controller_GetChecksumDetail(int32_t frame, uint32_t* checksum, uint32_t parts[4],
                                             uint32_t rng[6])
{
    if (frame < 0)
        return false;
    const uint32_t idx = (uint32_t)frame % RING_SIZE;
    if (g_localChecksumFrame[idx] != frame)
        return false;
    *checksum = g_localChecksum[idx];
    std::memcpy(parts, g_localChecksumParts[idx], sizeof(g_localChecksumParts[idx]));
    std::memcpy(rng, g_localChecksumRng[idx], sizeof(g_localChecksumRng[idx]));
    return true;
}

extern "C" bool Controller_GetFrameChecksum(int32_t frame, uint32_t* outChecksum)
{
    if (frame < DESYNC_SKIP_FRAMES || !outChecksum)
        return false;
    uint32_t idx = (uint32_t)frame % RING_SIZE;
    if (g_localChecksumFrame[idx] != frame)
        return false;
    *outChecksum = g_localChecksum[idx];
    return true;
}

static void UpdateConfirmedChecksums()
{
    if (!FrameStepper_IsDesyncCheckReady() || FrameStepper_IsMatchRestartPending())
        return;

    // Confirm records independently so missing checksums do not block later frames.
    int32_t first = g_netFrameCount - RING_SIZE + 1;
    if (first < DESYNC_SKIP_FRAMES) first = DESYNC_SKIP_FRAMES;
    for (int32_t frame = first; frame <= g_netFrameCount; ++frame)
    {
        uint32_t idx = (uint32_t)frame % RING_SIZE;
        if (g_localChecksumFrame[idx] != frame || !IsFrameConfirmed(frame))
            continue;

        // Confirm against the input that produced this checksum, not a later selection.
        if (!g_localChecksumConfirmed[idx] &&
            g_processedRemoteFrame[idx] == frame &&
            g_localChecksumRemoteInput[idx] == g_receivedInput[idx] &&
            EarlierInputsSettled(frame))
            g_localChecksumConfirmed[idx] = true;

        if (!g_localChecksumConfirmed[idx] ||
            g_remoteChecksumFrame[idx] != frame ||
            g_desyncChecked[idx] == frame)
            continue;

        uint32_t local = g_localChecksum[idx];
        uint32_t remote = g_remoteChecksum[idx];
        uint32_t diff = local > remote ? local - remote : remote - local;
        g_desyncChecked[idx] = frame;
        g_desyncMismatch[idx] = diff > DESYNC_THRESHOLD;
        if (diff > DESYNC_THRESHOLD && !g_desyncSeen && !g_desyncDetected)
            HookLog("Note frame %d: local=0x%08X remote=0x%08X\n",
                    frame, local, remote);
    }
}

// ---------------------------------------------------------------------------
// Spectators
// ---------------------------------------------------------------------------
static constexpr int32_t SPECTATE_CHECKSUM_INTERVAL = 60;
static int32_t g_spectateChecksumNext = SPECTATE_CHECKSUM_INTERVAL;
static int32_t g_spectateLoggedLastTick = 0;

// Appends every frame whose inputs are now final to the log spectators play
// from: one pair per frame, in order. A frame is final once the remote input
// for it has arrived; the local one was fixed when it was scheduled.
static void RecordSpectateFrames()
{
    int32_t next = Spectate_RecFrameCount();
    if (next < 0)
        return;
    if (next == 0) {
        g_spectateChecksumNext = SPECTATE_CHECKSUM_INTERVAL;
        g_spectateLoggedLastTick = 0;
    }
    const bool localIsP1 = Netplay_IsHost();
    const int32_t loggedBefore = next;
    for (; next <= g_netFrameCount && IsFrameConfirmed(next); ++next) {
        const uint32_t idx = (uint32_t)next % RING_SIZE;
        uint32_t local = 0;
        uint32_t remote = 0;
        // The neutral start-up frames run on zero input on both peers, and
        // anything older than the rings has been overwritten (it never is
        // while the prediction budget holds).
        if (next > NeutralStartFrames() && g_netFrameCount - next < RING_SIZE) {
            local = g_recordedLocalInput[idx];
            remote = g_confirmedFrame[idx] == next ? g_receivedInput[idx] : 0;
        } else if (next > NeutralStartFrames()) {
            Replay_RecIncomplete(next); // logged as neutral: not what was played
        }
        Spectate_RecFrame(localIsP1 ? local : remote, localIsP1 ? remote : local);
    }

    // A checksum for spectators, taken straight from the state: only when it
    // is certain to be final. That is when this tick's frame is the one frame
    // that became final now (so everything before it was final a tick ago,
    // and any correction of it ran at the start of this tick) and it was
    // simulated with the input that arrived.
    const int32_t frame = g_netFrameCount;
    const uint32_t frameIdx = (uint32_t)frame % RING_SIZE;
    if (frame > 0 && frame % SPECTATE_CHECKSUM_INTERVAL == 0 && loggedBefore == frame &&
        next == frame + 1 && !g_isResimulating &&
        (frame <= NeutralStartFrames() ||
         g_usedRemoteInput[frameIdx] == g_receivedInput[frameIdx])) {
        const uint32_t checksum = ComputeChecksum();
        Spectate_RecChecksum(frame, checksum, g_checksumParts, g_checksumRng);
    }
    g_spectateLoggedLastTick = loggedBefore;
    Replay_RecPump();
}


// A spectator's frame boundaries: no packets, no prediction, no schedule.
extern "C" int32_t Controller_SpectatorFrameStart()
{
    g_preRenderInputReady = false;
    g_frameStartLookDue = false;
    ClearPredictionBudgetExhausted();
    g_netFrameCount = GetGameFrameCount();
    if (g_netFrameCount < 0)
        return -1;
    uint64_t sReplay = *(uint64_t*)_addr(G_PSREPLAY_PTR);
    if (sReplay) {
        *(int32_t*)(sReplay + 0x54) = g_netFrameCount;
        g_gameFrameBase = 0;
    }
    g_localPending = 0;
    return g_netFrameCount;
}

extern "C" void Controller_SpectatorFrameEnd(int32_t frame, int32_t fastForwarded)
{
    if (Spectate_WantsChecksum(frame)) {
        const uint32_t checksum = ComputeChecksum();
        Spectate_OnChecksum(frame, checksum, g_checksumParts, g_checksumRng,
                            fastForwarded != 0);
    }
}

// A replay jumped: the frame the game is on, whatever the cursor said.
extern "C" void Controller_SetFrameCounter(int32_t frame)
{
    uint64_t sReplay = *(uint64_t*)_addr(G_PSREPLAY_PTR);
    if (sReplay && frame >= 0)
        *(int32_t*)(sReplay + 0x54) = frame + g_gameFrameBase;
}

// The checksum of the state as it is now, and its four parts.
extern "C" uint32_t Controller_ChecksumNow(uint32_t parts[4])
{
    const uint32_t checksum = ComputeChecksum();
    if (parts) memcpy(parts, g_checksumParts, sizeof(g_checksumParts));
    return checksum;
}

// The state as text for a replay's trace (replay.cpp, doc/desync_repro.md):
// nothing in it is an address, so two runs of one game can be compared line by
// line. Far more than the checksum sums up: every character of both team
// lists on its own with its position and life as the floats they are, the
// team meters, the global RNG and every shot in the game's lists.
//   g=<global RNG>  e=<effect RNG>  m=<meter P1>,<meter P2>
//   c<team>.<place in the list>=<member>,<has parent>,<mChrF>,<x>,<y>,<z>,
//       <life>,<action>,<RNG hash>
//   s<list>=<vtable RVA>,<x>,<y>,<z>
// Returns the length written.
extern "C" size_t Controller_TraceState(char* out, size_t size)
{
    size_t used = 0;
    const auto put = [&](const char* format, auto... values) {
        if (used >= size) return;
        const int written = snprintf(out + used, size - used, format, values...);
        if (written > 0) used = std::min(size, used + static_cast<size_t>(written));
    };
    const auto bits = [](uint64_t address) { return *(uint32_t*)address; };
    const uint32_t* globalRng = (const uint32_t*)_addr(0x140D765D8);
    put(" g=%08X%08X%08X%08X", globalRng[0], globalRng[1], globalRng[2], globalRng[3]);
    // sEffect's own stream (+0x3C of the singleton at 0x140E17A38): what
    // effects draw from, and through their lengths what shots end on.
    if (const uint64_t sEffect = *(uint64_t*)_addr(0x140E17A38)) {
        const uint32_t* effectRng = (const uint32_t*)(sEffect + 0x3C);
        put(" e=%08X%08X%08X%08X", effectRng[0], effectRng[1], effectRng[2], effectRng[3]);
    }
    // The main viewport's projection scales (sCamera +0x50 +0xE0 and +0xF4):
    // the picture's shape, which gameplay must not follow (rollback_runtime.cpp).
    if (const uint64_t sCamera = *(uint64_t*)_addr(0x140E17930))
        put(" v=%08X,%08X", bits(sCamera + 0x50 + 0xE0), bits(sCamera + 0x50 + 0xF4));
    const uint64_t sCharacter = *(uint64_t*)_addr(PTR_SCHARACTER);
    if (!sCharacter) return used;
    put(" m=%08X,%08X", bits(sCharacter + TEAM0_OFFSET + 0x78), bits(sCharacter + TEAM1_OFFSET + 0x78));
    for (int ti = 0; ti < 2; ++ti) {
        uint64_t node = sCharacter + (ti == 0 ? TEAM0_OFFSET : TEAM1_OFFSET) + TEAM_FIRST_NODE_OFFSET;
        for (int place = 0; node && place < 32; ++place, node = *(uint64_t*)(node + NODE_NEXT_OFFSET)) {
            const uint64_t character = *(uint64_t*)(node + NODE_CHR_OFFSET);
            if (!character) continue;
            const uint32_t* rng = (const uint32_t*)(character + 0x2D80);
            uint32_t rngHash = 2166136261u;
            for (int i = 0; i < 4; ++i) rngHash = (rngHash ^ rng[i]) * 16777619u;
            put(" c%d.%d=%d,%d,%X,%08X,%08X,%08X,%08X,%X,%08X", ti, place,
                *(int32_t*)(character + 0x2DAC), *(uint64_t*)(character + CHR_PARENT_OFFSET) ? 1 : 0,
                bits(character + CHR_FLAGS_OFFSET), bits(character + 0x50), bits(character + 0x54),
                bits(character + 0x58), bits(character + 0x1550), bits(character + 0x1310), rngHash);
        }
    }
    // sShot's ten lists; a shot's node is at +0x1450 of it (doc/shot.md).
    const uint64_t image = _addr(0x140000000);
    for (int list = 0; list < 10; ++list) {
        const uint64_t sentinel = _addr(0x140D47F90) + list * 0x28;
        uint64_t node = *(uint64_t*)(sentinel + 0x10);
        for (int safety = 128; node && node != sentinel + 0x08 && safety-- > 0;
             node = *(uint64_t*)(node + 0x08)) {
            const uint64_t shot = node - 0x1450;
            put(" s%d=%llX,%08X,%08X,%08X", list, (unsigned long long)(*(uint64_t*)shot - image),
                bits(shot + 0x50), bits(shot + 0x54), bits(shot + 0x58));
        }
    }
    return used;
}

// Moves the native frame cursor past frames simulated without it.
extern "C" void Controller_AdvanceFrameCounter(int32_t frames)
{
    uint64_t sReplay = *(uint64_t*)_addr(G_PSREPLAY_PTR);
    if (sReplay && frames > 0)
        *(int32_t*)(sReplay + 0x54) += frames;
}

// sAction's step: 3 and 4 are the countdown, 5 the fight.
static bool InFightSteps()
{
    using GetActionFn = uint64_t(__fastcall*)();
    const uint64_t action = ((GetActionFn)_addr(0x140001A90))();
    const int32_t step = action ? *(int32_t*)(action + 0xD8) : 0;
    return step >= 3 && step <= 5;
}

static void PublishFrameInput(bool frameComplete)
{
    if (!Netplay_IsActive() || g_isResimulating || g_netFrameCount < 0)
        return;

    // Send history even during neutral startup so delay-only peers can progress.

    // Record every live frame, even when no character-input hook ran.
    if (frameComplete) {
        uint32_t idx = (uint32_t)g_netFrameCount % RING_SIZE;
        g_recordedLocalInput[idx] =
            g_scheduledLocalFrame[idx] == g_netFrameCount
                ? g_scheduledLocalInput[idx]
                : (g_delayFrames == 0 ? g_localPending : 0);

        // Zero-delay input is captured after snapshot save; attach it now for replay.
        if (g_delayFrames == 0 && g_rollbackFrames > 0)
            Rollback_UpdateSnapshotInputs(g_netFrameCount,
                                          g_recordedLocalInput[idx],
                                          g_usedRemoteInput[idx]);
    }

    // Schedule captured input without moving or replacing existing queued values.
    int32_t scheduledFrame = g_netFrameCount + g_delayFrames;
    uint32_t scheduledIdx = (uint32_t)scheduledFrame % RING_SIZE;
    if (g_scheduledLocalFrame[scheduledIdx] != scheduledFrame)
    {
        g_scheduledLocalInput[scheduledIdx] = g_localPending;
        g_scheduledLocalFrame[scheduledIdx] = scheduledFrame;
    }
    // After a delay decrease, already-advertised input takes precedence over new captures.
    // Whatever the reason, a frame that plays something other than what was
    // collected for it is said (input_drop_check.h).
    if (kInputDropCheck && frameComplete && !AutoTest_IsActive() && !Netplay_IsSpectator()) {
        const bool unread = InputDropCheck_Frame(g_netFrameCount, g_delayFrames,
            g_localPending & ~TIMELINE_SKIP_FLAG,
            g_scheduledLocalInput[scheduledIdx] & ~TIMELINE_SKIP_FLAG,
            g_recordedLocalInput[(uint32_t)g_netFrameCount % RING_SIZE] & ~TIMELINE_SKIP_FLAG,
            !IsIntroQuietFrame(g_netFrameCount) && g_netFrameCount > NeutralStartFrames(),
            InFightSteps());
        // The frames no character read the pad in, with what the game was
        // doing: the pad is read here only on those.
        if (unread || InputDropCheck_UnreadOpen()) {
            InputDropGameState state;
            ReadInputDropState(state);
            // FALLBACK'S CHECK (liable to be removed with the fallback read,
            // see the banner at hkbuttonRemap): what was held, and whether
            // the frame queued a blank all the same. Not since the pad is
            // read once a frame, unless that read was not made.
            const uint32_t held = unread ? ReadLocalLogicalInput() & ~TIMELINE_SKIP_FLAG : 0;
            InputDropCheck_Unread(g_netFrameCount, g_delayFrames, unread, held,
                                  held && !(g_localPending & ~TIMELINE_SKIP_FLAG), &state);
        }
    }

    // Keep the legacy history populated for rollback save/restore diagnostics.
    if (frameComplete) {
        memmove(&g_oldInputs[0], &g_oldInputs[1],
                (MAX_HISTORY - 1) * sizeof(uint32_t));
        g_oldInputs[MAX_HISTORY - 1] = g_localPending;
    }

    // Send consecutive input history ending at the newest queued frame.
    // Each slot maps to start_frame + index; optionally include a confirmed checksum.
    InputPacket outPkt = {};
    outPkt.battle_generation = FrameStepper_GetBattleGeneration();
    outPkt.checksum_frame = 0xFFFFFFFFu;
    int32_t packetEndFrame = g_netFrameCount + g_delayFrames;
    for (int32_t frame = g_netFrameCount; frame < g_netFrameCount + MAX_HISTORY; ++frame)
    {
        uint32_t idx = (uint32_t)frame % RING_SIZE;
        if (g_scheduledLocalFrame[idx] == frame && frame > packetEndFrame)
            packetEndFrame = frame;
    }
    outPkt.start_frame = (uint32_t)(packetEndFrame - MAX_HISTORY + 1);
    uint16_t validMask = 0;
    for (size_t i = 0; i < MAX_HISTORY; i++)
    {
        int32_t frame = (int32_t)outPkt.start_frame + (int32_t)i;
        uint32_t idx = (uint32_t)frame % RING_SIZE;
        if (g_scheduledLocalFrame[idx] == frame) {
            validMask |= (uint16_t)(1u << i);
            outPkt.inputs[i] = g_scheduledLocalInput[idx];
        } else {
            outPkt.inputs[i] = 0;
        }
    }

    const bool checksumsRunning = FrameStepper_IsDesyncCheckReady() &&
        !FrameStepper_IsMatchRestartPending() &&
        g_netFrameCount >= DESYNC_SKIP_FRAMES;
    if (frameComplete && checksumsRunning)
    {
        Controller_RecordFrameChecksum(g_netFrameCount);
        uint32_t liveChecksum = 0;
        if (Controller_GetFrameChecksum(g_netFrameCount, &liveChecksum))
            AutoTest_OnLiveFrame(g_netFrameCount, liveChecksum);
        UpdateConfirmedChecksums();
    }

    // The same history already left during this frame: nothing to send.
    if (frameComplete && g_publishedFrame == g_netFrameCount &&
        g_publishedGeneration == outPkt.battle_generation &&
        g_publishedStartFrame == outPkt.start_frame &&
        memcmp(g_publishedInputs, outPkt.inputs, sizeof(g_publishedInputs)) == 0)
        return;
    g_publishedFrame = g_netFrameCount;
    g_publishedGeneration = outPkt.battle_generation;
    g_publishedStartFrame = outPkt.start_frame;
    memcpy(g_publishedInputs, outPkt.inputs, sizeof(g_publishedInputs));

    if (checksumsRunning)
    {
        // Send the oldest unsent confirmed checksum; corrected frames can be sent again.
        int32_t first = g_netFrameCount - RING_SIZE + 1;
        if (first < DESYNC_SKIP_FRAMES) first = DESYNC_SKIP_FRAMES;
        for (int32_t checksumFrame = first;
             checksumFrame <= g_netFrameCount; ++checksumFrame)
        {
            uint32_t idx = (uint32_t)checksumFrame % RING_SIZE;
            if (g_localChecksumFrame[idx] == checksumFrame &&
                g_localChecksumConfirmed[idx] &&
                g_localChecksumAdvertisedFrame[idx] != checksumFrame)
            {
                outPkt.checksum_frame = (uint32_t)checksumFrame;
                outPkt.checksum = g_localChecksum[idx];
                g_localChecksumAdvertisedFrame[idx] = checksumFrame;
                break;
            }
        }
    }

    // Our lead, for the peer's time sync. The frame clock is added to the flags as the packet leaves (netplay.cpp).
    outPkt.frame_advantage = static_cast<int32_t>(g_localLead * 256.0f);
    outPkt.sender_delay    = g_delayFrames;
    outPkt.flags           = INPUT_FLAG_REAL; // seed packets have flags = 0

    if (INPUT_PROVENANCE_TRACE) {
        uint32_t executedIdx = (uint32_t)g_netFrameCount % RING_SIZE;
        HookLog("IPSCHEDULE frame=%d delay=%d captured=%08X scheduledFrame=%d "
                "scheduledValue=%08X executed=%08X\n",
                g_netFrameCount, g_delayFrames, g_localPending, scheduledFrame,
                g_scheduledLocalInput[scheduledIdx],
                g_recordedLocalInput[executedIdx]);
        TraceInputPacket("IPTX", frameComplete ? "frame-end" : "pre-render", g_netFrameCount, outPkt,
                         validMask, 0, 0, 0);
    }

    Netplay_SendPacket(outPkt);
}

// The frame's local input, sent the moment the game has it: where the first
// of the local player's characters reads the pad (hkbuttonRemap), which is at
// the start of the frame's simulation. Until 2026-12-04 it left as rendering
// began, after the whole of the simulation, a millisecond or two later; the
// opponent's game decides on its input only a few milliseconds before its own
// frame, so that much can be the difference between a frame and the next.
//
// Every one of the local player's characters reads the same pad state through
// the same bindings in a frame, so the first read is the frame's input. The
// other ways input gets onto the timeline are left to the publication before
// rendering, as before:
//   - a team played by the CPU or by the autotest: each character brings its
//     own input, and the frame's is all of them together;
//   - the intro, the outro and the result screen, where the skip's bit is
//     added from sAction's step (CaptureLocalSkipInput), after the characters;
//   - the neutral frames a game starts on, in which nothing is captured.
static int32_t g_capturePublishedFrame = -1;
static uint32_t g_capturePublishedInput = 0;

static void PublishInputAtCapture(int32_t frame)
{
    if (!g_preRenderInputReady || g_isResimulating || frame != g_netFrameCount ||
        frame <= NeutralStartFrames() || AutoTest_IsActive() ||
        !FrameStepper_IsBattleSynchronized() || FrameStepper_IsMatchRestartPending())
        return;
    using GetActionFn = uint64_t(__fastcall*)();
    static GetActionFn getAction = (GetActionFn)_addr(0x140001A90);
    const uint64_t action = getAction();
    // mStep: 3 and 4 are the countdown, 5 the fight.
    const int32_t step = action ? *(int32_t*)(action + 0xD8) : 0;
    if (step < 3 || step > 5)
        return;
    g_preRenderInputReady = false;
    g_capturePublishedFrame = frame;
    g_capturePublishedInput = g_localPending;
    PublishFrameInput(false);
}

// At the frame's end: what was sent at the capture is what the whole frame
// collected. Anything else means some input reached the timeline after the
// first pad read and was left out of this frame.
static void CheckCapturePublication()
{
    if (g_capturePublishedFrame != g_netFrameCount ||
        g_capturePublishedInput == g_localPending)
        return;
    static uint32_t logged = 0;
    if (logged < 8) {
        ++logged;
        HookLog("Netplay: frame %d sent input %08X at the pad read, and collected %08X "
                "by its end\n", g_netFrameCount, g_capturePublishedInput, g_localPending);
    }
}

// Input suggestions (input_suggest.h): what the controller poller needs to
// tell the opponent of a change before the next pad read. Once a frame, from
// the same pad read the frame's input is sent at, and under the same
// conditions; with no XInput pad in use it comes to nothing.
static void PublishSuggestionFrame(int32_t frame, uint32_t team, uint32_t padInput,
                                   uint8_t alternateMap, uint32_t padLogical,
                                   uint32_t keyboardInput)
{
    static int32_t publishedFrame = -1;
    static uint32_t publishedGeneration = 0;
    const uint32_t generation = FrameStepper_GetBattleGeneration();
    if (g_capturePublishedFrame != frame || g_rollbackFrames <= 0 ||
        (publishedFrame == frame && publishedGeneration == generation))
        return;

    // What each pad bit maps to alone. The bindings do not change during a
    // game, so the table is asked of the game once per game and again only
    // if it stops giving what the game gave for this frame's pad state.
    static uint32_t remap[InputSuggestLogic::RemapBits];
    static uint32_t remapGeneration = 0, remapTeam = ~0u;
    static uint8_t remapAlternate = 0;
    if (remapGeneration != generation || remapTeam != team || remapAlternate != alternateMap ||
        InputSuggestLogic::Remap(padInput, remap) != padLogical) {
        for (int bit = 0; bit < InputSuggestLogic::RemapBits; ++bit)
            remap[bit] = RemapLocalPad(team, 1u << bit, alternateMap);
        remapGeneration = generation;
        remapTeam = team;
        remapAlternate = alternateMap;
    }
    publishedFrame = frame;
    publishedGeneration = generation;

    InputSuggestFrame suggest{};
    using GetInstanceFn = uint64_t(__fastcall*)();
    suggest.pad = ((GetInstanceFn)_addr(ADDR_PAD_GET_INSTANCE))();
    suggest.generation = generation;
    // The next read is frame + 1's, and plays after the input delay.
    suggest.targetFrame = frame + 1 + g_delayFrames;
    suggest.padInput = padInput;
    suggest.logicalInput = padLogical | keyboardInput;
    suggest.keyboardInput = keyboardInput;
    memcpy(suggest.remap, remap, sizeof(remap));
    // The keyboard's bindings, as sGameConfig (0x140251F10) reads them: a
    // code per action from the table in use, its key from the code, and the
    // action's bits from one of two fixed tables.
    const uint64_t config = ((GetInstanceFn)_addr(0x140001AB0))(); // sGameConfig::getInstance
    if (config) {
        const uint32_t* custom = *(const uint32_t* const*)(config + 0x330);
        const uint32_t* codes = custom ? custom
            : (const uint32_t*)(config + (alternateMap ? 0x20C : 0x1BC));
        const uint32_t* keyOfCode = (const uint32_t*)_addr(0x140CA6AC0);
        const uint32_t* inputs = (const uint32_t*)_addr(alternateMap ? 0x140C9E490 : 0x140C9E440);
        for (int action = 0; action < InputSuggestLogic::KeyActionCount; ++action) {
            const uint32_t code = codes[action];
            // Codes from 0x60 on are mouse buttons: not followed.
            const uint32_t key = code > 0 && code < 0x60 ? keyOfCode[code] : 0;
            suggest.keys[action] = {static_cast<uint8_t>(key < 256 ? key : 0), inputs[action]};
        }
        InputLatch_SetDirectionKeys(InputSuggestLogic::DirectionKeysOf(suggest.keys).key);
    }
    InputSuggest_PublishFrame(suggest);
}

extern "C" void Controller_PublishInputBeforeRender()
{
    if (!g_preRenderInputReady || g_isResimulating || !Netplay_IsActive() ||
        !FrameStepper_IsBattleSynchronized() || FrameStepper_IsMatchRestartPending())
        return;
    g_preRenderInputReady = false;
    PublishFrameInput(false);
}

extern "C" void Controller_OnFrameEnd()
{
    LagDiagnosticScope diagnostic(LagMetric::ControllerEnd);
    g_preRenderInputReady = false;
    g_frameStartLookDue = false;
    if (!Netplay_IsActive() || g_isResimulating || g_netFrameCount < 0)
        return;
    CheckCapturePublication();
    // Sends only what has not left already: frames that published nothing
    // earlier, or whose history changed since.
    PublishFrameInput(true);
    NotePlayedAction(g_netFrameCount);
    RecordSpectateFrames();

    ApplyScheduledRollbackIfReady();

    // Count consecutive mismatches backward from the newest compared frame.
    if (!g_isResimulating && FrameStepper_IsDesyncCheckReady() &&
        !FrameStepper_IsMatchRestartPending() &&
        g_netFrameCount >= DESYNC_SKIP_FRAMES)
    {
        int32_t newestChecked = -1;
        for (int i = 0; i < RING_SIZE; i++)
        {
            if (g_desyncChecked[i] > newestChecked)
                newestChecked = g_desyncChecked[i];
        }

        if (newestChecked >= 0)
        {
            int consecutive = 0;
            for (int32_t f = newestChecked;
                 f >= 0 && consecutive < DESYNC_CONSECUTIVE_MIN; --f)
            {
                int32_t idx = f % RING_SIZE;
                if (g_desyncChecked[idx] != f || !g_desyncMismatch[idx])
                    break;
                consecutive++;
            }
            // Autotest uses move-scoped checks; suppress session-wide verdicts during tests.
            if (consecutive >= DESYNC_CONSECUTIVE_MIN && !AutoTest_IsActive())
            {
                if (!g_desyncSeen && !g_desyncDetected)
                {
                    g_desyncDetected = true;
                    g_desyncFrame    = newestChecked;
                    g_desyncLocalCS  = g_localChecksum[newestChecked % RING_SIZE];
                    g_desyncRemoteCS = g_remoteChecksum[newestChecked % RING_SIZE];
                    Netplay_SendDesyncTrigger(g_desyncFrame, g_desyncLocalCS,
                                               g_desyncRemoteCS);
                    Rollback_NotifyDesyncTriggered(newestChecked);
                    HookLog("DESYNC TRIGGER at frame %d: %d consecutive mismatches\n",
                            newestChecked, consecutive);
                }
            }
        }
    }

    // Log this frame's local input and what was sent.
    {
        uint32_t localFrame = (uint32_t)g_netFrameCount % RING_SIZE;
        //HookLog("Frame %d: local=0x%08X\n", g_netFrameCount, g_recordedLocalInput[localFrame]);
        //for (size_t i = 0; i < MAX_HISTORY; i++)
        //    HookLog(" 0x%04X", outPkt.inputs[i] & 0xFFFF);
        //HookLog("]\n");
    }
}

// ---------------------------------------------------------------------------
// Scope timeline injection to this character, leaving native input processing intact.
// ---------------------------------------------------------------------------
static void __fastcall hkprocessFrameInput(uint64_t cChrInput)
{
    RollbackHookProfileScope profile(RollbackHookProfileId::ProcessFrameInput);
    uint64_t character = *(uint64_t*)(cChrInput + 0x8);
    typedef uint32_t(__fastcall* getTeamIdx_t)(uint64_t);
    static getTeamIdx_t fnGetTeamIdx = (getTeamIdx_t)_addr(ADDR_GET_TEAM_INDEX);
    uint32_t teamIdx = character ? fnGetTeamIdx(character) : 0;
    int32_t lookupFrame = g_isResimulating ? g_resimulateCurrentFrame
                                            : GetGameFrameCount();

    // A helper or clone (mChrF bit 0x1000: Felicia's Kitty Helper, shadows) has
    // no pad. The game builds its input from its parent through virtual +0x328
    // and then runs the shared facing swap. Injecting the player's timeline
    // input there handed the helper the player's own buttons: it jumped and
    // could X-Factor on any press, and lost the forward input it leaves with.
    static constexpr uint32_t CCHR_FLAGS_OFFSET = 0x14F0;
    static constexpr uint32_t CHR_FLAG_PARENT_DRIVEN_INPUT = 0x1000;
    const bool parentDrivenInput = character &&
        (*(uint32_t*)(character + CCHR_FLAGS_OFFSET) & CHR_FLAG_PARENT_DRIVEN_INPUT);

    FrameInputRemapContext context = {
        teamIdx, teamIdx, lookupFrame, 0, false, false, false
    };
    FrameInputRemapContext* previousContext = g_frameInputRemapContext;
    // Cleared, not inherited, for a parent-driven object: no outer context may
    // inject into it either.
    g_frameInputRemapContext =
        Netplay_IsActive() && character && lookupFrame >= 0 && !parentDrivenInput
            ? &context : (parentDrivenInput ? nullptr : previousContext);
    oprocessFrameInput(cChrInput);
    g_frameInputRemapContext = previousContext;

    // Its input is derived state, not a player's: nothing to record or replay.
    if (!character || lookupFrame < 0 || parentDrivenInput)
        return;

    // Respect native gameplay eligibility before offline injection or diagnostics.
    typedef bool(__fastcall* isGameplayActive_t)(uint64_t);
    static isGameplayActive_t fnIsGameplayActive =
        (isGameplayActive_t)_addr(ADDR_IS_GAMEPLAY_ACTIVE);
    if (!fnIsGameplayActive(cChrInput))
        return;

    uint32_t idx = (uint32_t)lookupFrame % RING_SIZE;

    if (Netplay_IsActive())
    {
        // Record the final native result, after timeline injection and character processing.
        g_recordedGameInput[teamIdx & 1][idx] =
            *(uint32_t*)(cChrInput + 0x14);
        // What the character was left with against what the timeline gave
        // it (input_drop_check.h): mOrg +0x560, mPause +0x568.
        const bool local = Netplay_IsHost() ? teamIdx == 0 : teamIdx == 1;
        if (kInputDropCheck && local && !g_isResimulating && !Spectate_IsViewing() &&
            !AutoTest_IsActive())
            InputDropCheck_Applied(lookupFrame, context.timelineResolved, context.givenAtNetRead,
                                   context.timelineInput, *(uint32_t*)(cChrInput + 0x560),
                                   *(uint32_t*)(cChrInput + 0x568),
                                   g_recordedLocalInput[idx] & ~TIMELINE_SKIP_FLAG);
    }
    else // Offline / Singleplayer / F7 test
    {
        if (!g_isResimulating)
        {
            uint32_t rawTestInput = 0;
            if (AutoTest_GetInput(lookupFrame, teamIdx, &rawTestInput))
            {
                uint32_t resolved = 0;
                if (!Controller_RemapSyntheticInput(rawTestInput, &resolved))
                    resolved = 0;
                *(uint32_t*)(cChrInput + 0x14)  = resolved;
                *(uint32_t*)(cChrInput + 0x560) = resolved;
                *(uint32_t*)(cChrInput + 0x56C) = resolved;
                *(uint32_t*)(cChrInput + 0x568) = 0;
            }
        }

        uint32_t inputVal;
        if (g_isResimulating)
        {
            uint32_t snapLocal = 0;
            uint32_t snapRemote = 0;
            if (Rollback_GetSnapshotInputs(lookupFrame, &snapLocal, &snapRemote))
            {
                inputVal = (teamIdx == 0) ? snapLocal : snapRemote;
                //HookLog("[ResimInput] the local and remote input for this frame was local=0x%08X remote=0x%08X from the snapshot frame %d\n",
                //        snapLocal, snapRemote, lookupFrame);
            }
            else
            {
                // Fall back to recorded character input if no snapshot is available.
                inputVal = g_recordedGameInput[teamIdx & 1][idx];
            }
            *(uint32_t*)(cChrInput + 0x14)  = inputVal; // mHeld
            *(uint32_t*)(cChrInput + 0x560) = inputVal; // mRemapped
            *(uint32_t*)(cChrInput + 0x56C) = inputVal; // mProcessed
            *(uint32_t*)(cChrInput + 0x568) = 0;        // mMask
        }
        else
        {
            // Record native character input for offline replay.
            inputVal = *(uint32_t*)(cChrInput + 0x14);
            g_recordedGameInput[teamIdx & 1][idx] = inputVal;
        }
    }
}


// ---------------------------------------------------------------------------
// Device hooks
// ---------------------------------------------------------------------------
// The timeline's input, given where the game itself takes network input:
// cChrInput__processFrameInput, after the pad has been read and remapped and
// after its training and replay branches, has
//
//   14002E242  if (sBattleSetting__isLiveOnlineBattle() && g_sMvc3SyncPad &&
//                  g_sMvc3SyncPad->mReady /* +0xD10 */)
//   14002E272      mRawInput = sNetPad__readBufferedInputForTeam(syncPad, playerId);
//   14002E27A  ...ability inversion, mOrg, facing, pause mask
//
// The first 20 bytes of that test are replaced by a call to NetInputRead
// with the cChrInput (RSI) and the player id (R15D), and a jump to the store
// at 14002E277. NetInputRead answers with the timeline's input for a
// character of a netplay game, makes the native test and read otherwise, and
// where that test fails gives back what mRawInput already holds.
//
// The input is still returned from hkbuttonRemap as well, a few instructions
// earlier: the same value (ResolveTimelineInput keeps it for the character),
// there for a game whose bytes are not the ones expected here, and for
// anything that reads mRawInput between the two.
static constexpr uintptr_t ADDR_NET_INPUT_TEST = 0x14002E242;
static bool g_netInputReadPatched = false;

static uint32_t __fastcall NetInputRead(uint64_t cChrInput, uint32_t playerId)
{
    FrameInputRemapContext* context = g_frameInputRemapContext;
    if (context && context->timelineResolved && Netplay_IsActive()) {
        context->givenAtNetRead = true;
        return context->timelineInput;
    }
    using GetInstanceFn = uint64_t(__fastcall*)();
    using TestFn = bool(__fastcall*)(uint64_t);
    using ReadFn = uint32_t(__fastcall*)(uint64_t, uint32_t);
    const uint64_t setting = ((GetInstanceFn)_addr(0x140004700))(); // sBattleSetting
    if (((TestFn)_addr(0x140006A60))(setting)) {                    // isLiveOnlineBattle
        const uint64_t syncPad = ((GetInstanceFn)_addr(0x140004770))();
        if (syncPad && ((TestFn)_addr(0x1400049E0))(syncPad))       // its ready byte
            return ((ReadFn)_addr(0x140289520))(syncPad, playerId);
    }
    return *(const uint32_t*)(cChrInput + 0x14);
}

static void PatchNetInputRead()
{
    static constexpr uint8_t kExpected[20] = {
        0xE8, 0xB9, 0x64, 0xFD, 0xFF,       // call sBattleSetting__getInstance
        0x48, 0x8B, 0xC8,                   // mov rcx, rax
        0xE8, 0x11, 0x88, 0xFD, 0xFF,       // call sBattleSetting__isLiveOnlineBattle
        0x84, 0xC0,                         // test al, al
        0x74, 0x27,                         // jz 14002E27A
        0xE8, 0x18, 0x65,                   // call sMvc3SyncPad__getInstance (first 3 bytes)
    };
    uint8_t code[20] = {
        0x48, 0x89, 0xF1,                   // mov rcx, rsi
        0x44, 0x89, 0xFA,                   // mov edx, r15d
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, // mov rax, NetInputRead
        0xFF, 0xD0,                         // call rax
        0xEB, 0x21,                         // jmp 14002E277: mov [rsi+14h], eax
    };
    const uint64_t target = (uint64_t)(uintptr_t)&NetInputRead;
    memcpy(code + 8, &target, sizeof(target));
    uint8_t* site = (uint8_t*)_addr(ADDR_NET_INPUT_TEST);
    if (memcmp(site, kExpected, sizeof(kExpected)) != 0) {
        HookLog("Controller: the network input test at 0x%llX is not the code expected; the "
                "timeline is given at the button remap only\n", (unsigned long long)ADDR_NET_INPUT_TEST);
        return;
    }
    DWORD oldProtect = 0;
    if (!VirtualProtect(site, sizeof(code), PAGE_EXECUTE_READWRITE, &oldProtect)) {
        HookLog("Controller: could not patch the network input test\n");
        return;
    }
    GameplayHooks_RecordPatch(site, sizeof(code));
    memcpy(site, code, sizeof(code));
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(code));
    DWORD ignored = 0;
    VirtualProtect(site, sizeof(code), oldProtect, &ignored);
    g_netInputReadPatched = true;
}

// The local player's input, read once a frame, before anything of the tick
// is simulated and whether or not a character will read it.
//
// Where: at the end of sKeyboard::move (0x1406A9D40). sMvc3Main::move
// (0x1402594A0) runs, in this order: sMain::move; sNetPad__processOnlineInput
// (0x140289C30), which polls the pads; the renderer's frame start and
// sAction's step; the moves of the pad, mouse and keyboard systems; and only
// then sUnit's move, where the characters process their input. The keyboard
// is read in its own move, after the pads. From 2026-12-16 until the same
// evening the read was made right after the pad poll
// (sNetPad__sendOnlineInputFrame, the game's own netplay capture): the
// keyboard it found there was the frame before's, and every key was a frame
// late. A keyboard player felt it within two sessions.
//
// Since 2026-12-17 the keyboard's move is itself made right after the pad
// poll in netplay (KeyboardInput_MoveEarly, from hkNativeInput), so the read
// is there again, with this frame's keys, and ahead of the correction a
// frame may start with: a correction no longer makes the read late.
//
// Until 2026-12-16 the read was made where the first of the local player's
// characters processed its input (hkbuttonRemap). A frame in which none did
// (a character waiting to come in after a KO, 30 frames) collected nothing
// whatever was held, and queued that blank for `delay` frames later: the
// first frames after such a run played as neutral with the pad held (about
// 2,200 runs in the logs of 0.6.102 and 0.6.103, nine in ten with the pad
// held). Read here, every frame of a game has its input.
//
// The game's ring for the opponent's input is not used (NetInputRead above
// answers in its place): sNetPad__readBufferedInputForTeam takes 16 bits from
// a ring whose cursor (+0xD34) only the native sender (0x14028BC10) moves,
// and picks the ring by sAgentSession's slot.
//
// Left to the first character's read as before: a team played by the CPU
// (its characters bring their own input, after this point) and the autotest.
//
// sKeyboard::move is hooked once, in keyboard_input.cpp, which calls
// Controller_CaptureLocalInput after the game's own move.

static void CaptureLocalInputAtPadRead()
{
    // g_preRenderInputReady: Controller_OnFrameStart decided this frame, and
    // nothing of it has been sent yet.
    if (!g_preRenderInputReady || g_isResimulating || !Netplay_IsActive() ||
        g_netFrameCount < 0 || Spectate_IsViewing() || AutoTest_IsActive() ||
        !FrameStepper_IsBattleSynchronized() || FrameStepper_IsMatchRestartPending())
        return;
    if (g_cpuInputFrame >= g_netFrameCount - 1 && g_cpuInputFrame <= g_netFrameCount)
        return;
    // The neutral frames a game starts on collect nothing, as before.
    if (g_netFrameCount <= NeutralStartFrames())
        return;
    if (g_readDeadlineFrame == g_netFrameCount) {
        // The keyboard has just been read, and the input leaves from here.
        const double ms = MsSince(g_readDeadlineQpc);
        ++g_gameNetStats.takeOffset[TimeBucket(ms, 0.25, 6)];
        g_gameNetStats.takeOffsetSumMs += ms;
    }
    LocalRead read;
    if (!ReadLocalParts(read))
        return;
    g_padCapture = {g_netFrameCount, read.padLogical | read.keyboard};
    g_localPending |= g_padCapture.input;
    PublishInputAtCapture(g_netFrameCount);
    PublishSuggestionFrame(g_netFrameCount, read.team, read.padRaw, read.alternateMap,
                           read.padLogical, read.keyboard);
}

extern "C" void Controller_CaptureLocalInput()
{
    g_localCaptureCalled = true;
    CaptureLocalInputAtPadRead();
}

// How long after the frame's deadline the pads are read, once for each frame
// of a netplay game that has had its input decided. Called as the poll
// begins. Only sMain::move's own tail and the focus update run between the
// deadline and here; the second look for the opponent's input and its
// correction come after the read (hkNativeInput, rollback_hooks.cpp).
static void NoteReadOffset()
{
    g_readDeadlineFrame = -1;
    const int64_t deadline = FrameSchedule_TakeDeadlineQpc();
    if (!g_preRenderInputReady || g_isResimulating || !Netplay_IsActive() ||
        g_netFrameCount < 0 || !g_qpcFrequency || Spectate_IsViewing() ||
        !FrameStepper_IsBattleSynchronized() || FrameStepper_IsMatchRestartPending())
        return;
    GameNetStats& s = g_gameNetStats;
    if (!deadline) {
        ++s.readsWithoutDeadline;
        return;
    }
    g_readDeadlineQpc = deadline;
    g_readDeadlineFrame = g_netFrameCount;
    const double ms = MsSince(deadline);
    ++s.padOffset[TimeBucket(ms, 0.25, 6)];
    s.padOffsetSumMs += ms;
    // A read this late is a frame started late: where the time went. Times
    // are against this frame's deadline, negative before it. "Frame before"
    // is from that frame's deadline to this frame's first wait: its tick,
    // draw and present.
    static int64_t previousDeadline = 0;
    // Not a frame whose work between the waits was long: that is a hold for
    // the opponent's input, which the game summary counts as an input wait,
    // and a bad connection has hundreds of them.
    const FrameScheduleTimes& t = FrameSchedule_Times();
    const bool held = t.decisionWoke && t.deadlineEntered &&
        (double)(t.deadlineEntered - t.decisionWoke) * 1000.0 / (double)g_qpcFrequency > 4.0;
    if (ms > 4.0 && !held) {
        const double perMs = 1000.0 / (double)g_qpcFrequency;
        const auto at = [&](int64_t qpc) { return qpc ? (double)(qpc - deadline) * perMs : 0.0; };
        HookLog("Netplay: late input read: frame %d, pads read %.2f ms after the deadline | frame before took "
                "%.2f ms to reach this frame's first wait | first wait from %.2f to %.2f (aimed at %.2f)%s | "
                "work between the waits %.2f ms | second wait from %.2f to %.2f | then %.2f ms to the read | "
                "rollbacks so far %u\n",
                g_netFrameCount, ms,
                previousDeadline && t.decisionEntered ? (double)(t.decisionEntered - previousDeadline) * perMs : 0.0,
                at(t.decisionEntered), at(t.decisionWoke), at(t.decisionTarget),
                t.decisionTarget ? "" : " (not made: the frame was already late or not paced)",
                t.decisionWoke && t.deadlineEntered ? (double)(t.deadlineEntered - t.decisionWoke) * perMs : 0.0,
                at(t.deadlineEntered), at(t.deadlineWoke),
                t.deadlineWoke ? ms - at(t.deadlineWoke) : 0.0, s.rollbacks);
    }
    previousDeadline = deadline;
}

static void __fastcall hkpadPollAllSlots(uint64_t sPad)
{
    LagDiagnosticScope diagnostic(LagMetric::PadPoll);
    RollbackHookProfileScope profile(RollbackHookProfileId::PadPollAll);
    NoteReadOffset();
    InputSuggest_BeginPadRead();
    opadPollAllSlots(sPad);
    NotePadPairs(sPad);
    NotePadRead();
    // The netplay Esc menu reads this frame's decoded pad (Start toggles it)
    // and, while open, clears it before anything else consumes it.
    EscMenuImGui_OnPadPoll(sPad);
}

static uint64_t __fastcall hkpadSlotReadDevice(uint64_t slotBase)
{
    LagDiagnosticScope diagnostic(LagMetric::PadRead);
    if constexpr (LAG_BACKEND_TIMING_ENABLED) {
        if (*(uint8_t*)(slotBase + 0x0B) == 2) {
            LagDiagnosticScope backend(LagMetric::DirectInputRead);
            return opadSlotReadDevice(slotBase);
        }
    }
    RollbackHookProfileScope profile(RollbackHookProfileId::PadSlotRead);
    return opadSlotReadDevice(slotBase);
}

static void __fastcall hkxinputToGameMask(uint64_t sPad, uint64_t slotBase, const XInputState* pState)
{
    RollbackHookProfileScope profile(RollbackHookProfileId::XInputToMask);
    // Dual-training instances share devices; only the foreground instance receives XInput.
    if (GameplayHooks_IsActive() && GetLaunchOption() == LAUNCH_DUAL_TRAINING && !IsGameProcessForeground()) {
        static const XInputState kEmptyState = {};
        oxinputToGameMask(sPad, slotBase, &kEmptyState);
        return;
    }

    // Presses and releases that came and went since the last read are kept.
    XInputState latched = *pState;
    InputLatch_XInput(slotBase, &latched);
    InputSuggest_NoteXInputRead(slotBase, &latched);
    oxinputToGameMask(sPad, slotBase, &latched);
}

// sMain focus test (0x140259470): true when the window is foreground and not
// iconified. sMvc3Pad__stepFocusGated (0x1402B41B0) suppresses pad input while
// it is false, plus a 30-frame lockout after focus returns. Keep input live out
// of focus, except in dual training where the foreground instance owns the pads.
static constexpr uintptr_t ADDR_MAIN_HAS_INPUT_FOCUS = 0x140259470;
using MainHasInputFocus_t = bool(__fastcall*)(uint64_t);
static MainHasInputFocus_t oMainHasInputFocus = nullptr;

static bool __fastcall hkMainHasInputFocus(uint64_t sMain)
{
    if (GetLaunchOption() != LAUNCH_DUAL_TRAINING)
        return true;
    return oMainHasInputFocus(sMain);
}

// sPad__getRawStickInput_noSOCD: what the result screen and other native
// menus read. A spectator's pad must not reach the match being watched.
using PadRawInput_t = uint32_t(__fastcall*)(uint64_t, uint32_t);
static PadRawInput_t oPadRawInput = nullptr;

static uint32_t __fastcall hkPadRawInput(uint64_t sPad, uint32_t padIndex)
{
    // The intro's and the outro's skip test, answered from the timeline (for
    // a spectator too: it must leave them on the frame the players did).
    if (g_padReadOverridden)
        return g_padReadValue;
    if (Spectate_IsViewing() && Netplay_IsActive())
        return 0;
    return oPadRawInput(sPad, padIndex);
}

static void __fastcall hkpadSlotPostReadProcess(uint64_t sPad, uint64_t slotBase, uint32_t slotIdx)
{
    RollbackHookProfileScope profile(RollbackHookProfileId::PadPostRead);
    opadSlotPostReadProcess(sPad, slotBase, slotIdx);
}

static void __fastcall hkinputAutoRepeatTimerProcess(uint64_t slotBase)
{
    RollbackHookProfileScope profile(RollbackHookProfileId::InputAutoRepeat);
    oinputAutoRepeatTimerProcess(slotBase);
}

// ===========================================================================
// Hook installation
// ===========================================================================
void Controller_InitHooks()
{
    MH_STATUS s;

    // Route physical input to the local player.
    s = GameplayHooks_Create(
        (LPVOID)_addr(ADDR_GET_CURRENT_INPUT),
        (LPVOID)&hkGetsCurrentInput_withSOCD,
        (LPVOID*)&oGetsCurrentInput_withSOCD
    );
    if (s == MH_OK)
        GameplayHooks_QueueEnable((LPVOID)_addr(ADDR_GET_CURRENT_INPUT));
    else
        HookLog("Controller: Failed to hook GetsCurrentInput_withSOCD (%d)\n", s);

    // Hold the intro at the netplay battle barrier.
    s = GameplayHooks_Create(
        (LPVOID)_addr(ADDR_STEP_INTRO),
        (LPVOID)&hkStepIntro,
        (LPVOID*)&oStepIntro
    );
    if (s == MH_OK)
        GameplayHooks_QueueEnable((LPVOID)_addr(ADDR_STEP_INTRO));
    else
        HookLog("Controller: Failed to hook stepIntro (%d)\n", s);

    // Synchronize fight clocks.
    s = GameplayHooks_Create(
        (LPVOID)_addr(ADDR_STEP_FIGHTING),
        (LPVOID)&hkStepFighting,
        (LPVOID*)&oStepFighting
    );
    if (s == MH_OK)
        GameplayHooks_QueueEnable((LPVOID)_addr(ADDR_STEP_FIGHTING));
    else
        HookLog("Controller: Failed to hook stepFighting (%d)\n", s);

    // Either player's result confirmation requests a synchronized rematch.
    s = GameplayHooks_Create(
        (LPVOID)_addr(ADDR_STEP_RESULT8),
        (LPVOID)&hkStepResult8,
        (LPVOID*)&oStepResult8
    );
    if (s == MH_OK)
        GameplayHooks_QueueEnable((LPVOID)_addr(ADDR_STEP_RESULT8));
    else
        HookLog("Controller: Failed to hook stepResult8 (%d)\n", s);

    // Apply the same rematch handling to the result menu.
    s = GameplayHooks_Create(
        (LPVOID)_addr(ADDR_STEP_RESULT9_10_11),
        (LPVOID)&hkStepResult9_10_11,
        (LPVOID*)&oStepResult9_10_11
    );
    if (s == MH_OK)
        GameplayHooks_QueueEnable((LPVOID)_addr(ADDR_STEP_RESULT9_10_11));
    else
        HookLog("Controller: Failed to hook stepResult9_10_11 (%d)\n", s);

    // Cover input sources that bypass button remapping.
    s = GameplayHooks_Create(
        (LPVOID)_addr(ADDR_SWAP_LR_IF_FACE_LEFT),
        (LPVOID)&hkswapLRIfFaceLeft,
        (LPVOID*)&oswapLRIfFaceLeft
    );
    if (s == MH_OK)
        s = GameplayHooks_QueueEnable((LPVOID)_addr(ADDR_SWAP_LR_IF_FACE_LEFT));
    if (s != MH_OK)
        HookLog("Controller: Failed to hook swapLRIfFaceLeft (%d)\n", s);

    PatchNetInputRead();

    // Capture/inject logical input after button remapping.
    s = GameplayHooks_Create(
        (LPVOID)_addr(ADDR_BUTTON_REMAP),
        (LPVOID)&hkbuttonRemap,
        (LPVOID*)&obuttonRemap
    );
    if (s == MH_OK)
        s = GameplayHooks_QueueEnable((LPVOID)_addr(ADDR_BUTTON_REMAP));
    if (s != MH_OK)
        HookLog("Controller: Failed to hook buttonRemap (%d)\n", s);

    // Scope timeline injection to native character-input processing.
    s = GameplayHooks_Create(
        (LPVOID)_addr(ADDR_PROCESS_FRAME_INPUT),
        (LPVOID)&hkprocessFrameInput,
        (LPVOID*)&oprocessFrameInput
    );
    if (s == MH_OK)
        GameplayHooks_QueueEnable((LPVOID)_addr(ADDR_PROCESS_FRAME_INPUT));
    else
        HookLog("Controller: Failed to hook processFrameInput (%d)\n", s);

    // padSlotReadDevice
    s = GameplayHooks_Create(
        (LPVOID)_addr(ADDR_PAD_SLOT_READ_DEVICE),
        (LPVOID)&hkpadSlotReadDevice,
        (LPVOID*)&opadSlotReadDevice
    );
    if (s == MH_OK)
        GameplayHooks_QueueEnable((LPVOID)_addr(ADDR_PAD_SLOT_READ_DEVICE));
    else
        HookLog("Controller: Failed to hook padSlotReadDevice (%d)\n", s);

    // padPollAllSlots
    s = GameplayHooks_Create(
        (LPVOID)_addr(ADDR_PAD_POLL_ALL_SLOTS),
        (LPVOID)&hkpadPollAllSlots,
        (LPVOID*)&opadPollAllSlots
    );
    if (s == MH_OK)
        GameplayHooks_QueueEnable((LPVOID)_addr(ADDR_PAD_POLL_ALL_SLOTS));
    else
        HookLog("Controller: Failed to hook padPollAllSlots (%d)\n", s);

    // xinputToGameMask
    s = GameplayHooks_Create(
        (LPVOID)_addr(ADDR_XINPUT_TO_GAME_MASK),
        (LPVOID)&hkxinputToGameMask,
        (LPVOID*)&oxinputToGameMask
    );
    if (s == MH_OK)
        GameplayHooks_QueueEnable((LPVOID)_addr(ADDR_XINPUT_TO_GAME_MASK));
    else
        HookLog("Controller: Failed to hook xinputToGameMask (%d)\n", s);

    // Pad focus gate
    s = GameplayHooks_Create(
        (LPVOID)_addr(ADDR_MAIN_HAS_INPUT_FOCUS),
        (LPVOID)&hkMainHasInputFocus,
        (LPVOID*)&oMainHasInputFocus
    );
    if (s == MH_OK)
        GameplayHooks_QueueEnable((LPVOID)_addr(ADDR_MAIN_HAS_INPUT_FOCUS));
    else
        HookLog("Controller: Failed to hook input focus gate (%d)\n", s);

    // Raw pad reads, silenced while spectating
    s = GameplayHooks_Create(
        (LPVOID)_addr(ADDR_PAD_RAW_INPUT),
        (LPVOID)&hkPadRawInput,
        (LPVOID*)&oPadRawInput
    );
    if (s == MH_OK)
        GameplayHooks_QueueEnable((LPVOID)_addr(ADDR_PAD_RAW_INPUT));
    else
        HookLog("Controller: Failed to hook raw pad input (%d)\n", s);

    // padSlotPostReadProcess
    s = GameplayHooks_Create(
        (LPVOID)_addr(ADDR_PAD_SLOT_POST_READ),
        (LPVOID)&hkpadSlotPostReadProcess,
        (LPVOID*)&opadSlotPostReadProcess
    );
    if (s == MH_OK)
        GameplayHooks_QueueEnable((LPVOID)_addr(ADDR_PAD_SLOT_POST_READ));
    else
        HookLog("Controller: Failed to hook padSlotPostReadProcess (%d)\n", s);

    // inputAutoRepeatTimerProcess
    s = GameplayHooks_Create(
        (LPVOID)_addr(ADDR_INPUT_AUTOREPEAT),
        (LPVOID)&hkinputAutoRepeatTimerProcess,
        (LPVOID*)&oinputAutoRepeatTimerProcess
    );
    if (s == MH_OK)
        GameplayHooks_QueueEnable((LPVOID)_addr(ADDR_INPUT_AUTOREPEAT));
    else
        HookLog("Controller: Failed to hook inputAutoRepeatTimerProcess (%d)\n", s);

    AutoTest_InitHooks();
}
