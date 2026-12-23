// framestepper.cpp
// Frame advance mod for UMvC3 training mode.
// Ported from umvc3_framestep by Gneiss and EternalYoshi.
#include "../pch.h"
#include "../IniSafe.h"
#include "framestepper.h"
#include "hotkeys.h"
#include "rollback_unit.h"
#include "lag_diagnostics.h"
#include "escmenu_imgui.h"
#include "gameui.h"
#include "mk10utils.h"       // _addr
#include "../MemoryMgr.h"
#include "../utils/Trampoline.h"
#include <Windows.h>
#include <d3d9.h>
#include "../imgui/imgui.h"
#include "gameplay_hooks.h"
#include "netplay.h"
#include "LaunchMenu.h"
#include "LaunchMenu_settings.h"
#include "rollback.h"
#include "frame_schedule.h"
#include "slow_section.h" // DIAGNOSTIC: see that file.
#include "rollback_snapdump.h"
#include "controller.h"
#include "discord_presence.h"
#include "autotest.h"
#include "rollback_cleanup.h"
#include "rollback_diagnostics.h"
#include "rollback_profile.h"
#include "live_benchmark.h"
#include "chardata_check.h"
#include "keyboard_input.h"
#include "trainingboot.h"
#include "lobby_flow.h"
#include "lobby_local.h"
#include "spectate.h"
#include "steam_transport.h"
#include "replay.h"

extern void D3D9ResetDiagnostics_NoteGameThread();

// Netplay debug info from controller.cpp
extern "C" int32_t Controller_GetDelayFrames();
extern "C" int32_t Controller_GetNetFrameCount();
extern "C" int32_t Controller_GetLastRemoteFrame();
extern "C" int32_t Controller_GetRollbackFrames();
extern "C" uint32_t Controller_GetExpectedInput(uint32_t teamIdx, int32_t frame);

// Desync detection flags from controller.cpp
extern bool     g_desyncDetected;
extern bool     g_desyncSeen;
extern int32_t  g_desyncFrame;
extern uint32_t g_desyncLocalCS;
extern uint32_t g_desyncRemoteCS;

using namespace Memory::VP;

// HookLog from dllmain.cpp
extern void HookLog(const char* fmt, ...);
extern void HookLogFlush();
extern void BootTimer_Stamp(const char* label);
extern void ChrSelImGui_Update();
extern bool ChrSelImGui_ApplyRestart(int32_t targetFrame);
extern bool ChrSelImGui_TakeFullTransitionRequested();

// Netplay state queries from netplay.cpp
extern bool Netplay_HasRemoteInput();
extern bool Netplay_GetInboundDelay(int32_t& outDelay, int32_t& outEffectiveFrame);
extern bool Netplay_GetInboundRollback(int32_t& outRollback, int32_t& outEffectiveFrame);
extern void Netplay_SendDelay(int32_t delay, int32_t effectiveFrame);
extern void Netplay_SendRollback(int32_t rollbackFrames, int32_t effectiveFrame);
extern bool Netplay_GetInboundRestartMatch(int32_t& outTargetFrame, uint32_t& outRoundSeed,
                                           uint32_t& outKind, int32_t& outButtonRestart);
extern void Netplay_SendRestartMatch(int32_t targetFrame, uint32_t roundSeed);

// Controller setters from controller.cpp
extern "C" void Controller_SetDelayFrames(int32_t delay);
extern "C" void Controller_ScheduleDelayFrames(int32_t delay, int32_t effectiveFrame);
extern "C" void Controller_SetRollbackFrames(int32_t n);
extern "C" void Controller_ResetBuffers();
extern "C" void Controller_ResetFrameEpoch();

// True after both peers have reached the post-initialization intro barrier.
static bool g_battleSynchronized = false;
static int32_t g_restartTargetFrame = -1;
static uint32_t g_restartRoundSeed = 0;
static uint32_t g_restartKind = RESTART_FULL_MATCH;
static int32_t g_restartButtonMode = 0;
static bool g_nativeRestartTransitionPending = false;
static bool g_localReady = false;
static bool g_remoteReady = false;
static bool g_localRelease = false;
static bool g_remoteRelease = false;
// When g_localRelease was set (QueryPerformanceCounter).
static int64_t g_localReleaseQpc = 0;
static bool g_roundSeedReady = false;
static uint32_t g_roundSeed = 0;
// Start the first battle on an active generation. Advancing the generation at
// release can make the slower peer reject the faster peer's later READY retry.
static uint32_t g_battleGeneration = 1;
static uint32_t g_advertisedBattleFlags = 0;
static uint32_t g_battleAdvertiseTick = 0;
static bool g_trainingRestartBarrier = false;
static bool g_trainingRestartLeftFighting = false;
static bool g_localFighting = false;
static bool g_remoteFighting = false;
static bool g_desyncCheckReady = false;
static bool g_localOpeningReady = false;
static bool g_remoteOpeningReady = false;
static bool g_localOpeningRelease = false;
static bool g_remoteOpeningRelease = false;
static bool g_openingMembersApplied = false;
static uint32_t g_localOpeningMember = 0;
static uint32_t g_remoteOpeningMember = 0;
static bool g_autoTestLaunchPending = false;
static bool g_autoTestLaunchRunning = false;
static DWORD g_autoTestExitTick = 0;
static int32_t g_trainingFrameLimit = 0;
bool g_disableDesyncPause = false;
static int32_t g_trainingFramesElapsed = 0;
static int32_t g_trainingLastFrame = -1;
static uint32_t g_trainingLastGeneration = 0;
static bool g_trainingFrameCountingActive = false;
static bool g_trainingFrameLimitExitRequested = false;
static int g_statusHudMode = 1;
static float g_statusHudBottom = 0.0f;
static bool g_opponentDisconnected = false;

// Emit one compact diagnostic if a handshake generation remains blocked.
static DWORD g_handshakeStartTick = 0;
static uint32_t g_handshakeTraceGeneration = 0;
static bool g_handshakeStallLogged = false;
static uint8_t g_restartWaitTimedBarrier = 0;
static ULONGLONG g_restartWaitStartTick = 0;
static uint8_t g_restartWaitPopupBarrier = 0;

extern "C" bool FrameStepper_IsBattleSynchronized() { return g_battleSynchronized; }
extern "C" uint32_t FrameStepper_GetBattleGeneration() { return g_battleGeneration; }
extern "C" bool FrameStepper_IsDesyncCheckReady() { return g_desyncCheckReady; }
static void ResetOpeningMemberHandshake()
{
    g_localOpeningReady = false;
    g_remoteOpeningReady = false;
    g_localOpeningRelease = false;
    g_remoteOpeningRelease = false;
    g_openingMembersApplied = false;
    g_localOpeningMember = 0;
    g_remoteOpeningMember = 0;
    Controller_ClearOpeningMembers();
}
void FrameStepper_SetTrainingFrameLimit(int32_t frames)
{
    g_trainingFrameLimit = frames;
    g_trainingFramesElapsed = 0;
    g_trainingLastFrame = -1;
    g_trainingLastGeneration = 0;
    g_trainingFrameCountingActive = false;
    g_trainingFrameLimitExitRequested = false;
}
extern "C" void FrameStepper_NotifyFighting()
{
    if (!g_battleSynchronized || g_localFighting)
        return;

    g_localFighting = true;
    g_advertisedBattleFlags = 0;
    g_battleAdvertiseTick = 30;
    HookLog("Netplay: local fighting state reached (generation=%u frame=%d)\n",
            g_battleGeneration, Controller_GetNetFrameCount());
    if (g_trainingFrameLimit > 0) {
        HookLog("FrameStepper: training frame limit counting started "
                "(limit=%d elapsed=%d generation=%u)\n",
                g_trainingFrameLimit, g_trainingFramesElapsed,
                g_battleGeneration);
    }
}
extern "C" bool FrameStepper_IsMatchRestartPending()
{
    return g_restartTargetFrame >= 0 || g_trainingRestartBarrier ||
           g_nativeRestartTransitionPending;
}

static bool IsPastIntroStep()
{
    typedef uint64_t(__fastcall* GetAction_t)();
    const uint64_t action = ((GetAction_t)_addr(0x140001A90))();
    if (!action)
        return false;

    const int32_t step = *(int32_t*)(action + 0xD8);
    // Phase 12 is the native restart cleanup path and returns to intro.
    return step >= 3 && step != 12;
}

static bool RequestMatchRestart()
{
    // A spectator's restarts come from the match being watched.
    if (Spectate_IsViewing())
        return false;
    if (g_restartTargetFrame >= 0 || g_trainingRestartBarrier)
        return false;
    // The battle has given way to the character select: there is nothing to
    // restart until the next one is booted from it.
    if (TrainingBoot_IsSelectRestart())
        return false;
    if (!IsPastIntroStep())
        return false;

    Controller_ClearDesyncDetection();
    Rollback_ClearPendingReSimulation();
    int32_t targetFrame = Controller_GetNetFrameCount();
    uint64_t sReplay = *(uint64_t*)_addr(0x140D4D9D8);
    if (sReplay)
        g_restartRoundSeed = *(uint32_t*)(sReplay + 0x58);
    if (Netplay_IsActive()) {
        Netplay_SendRestartMatch(targetFrame, g_restartRoundSeed);
    }
    g_restartKind = RESTART_FULL_MATCH;
    g_restartButtonMode = 0;
    g_restartTargetFrame = targetFrame;
    HookLog("FrameStepper: scheduled match restart for frame %d (%s)\n",
            targetFrame, Netplay_IsActive() ? "netplay" : "offline");
    return true;
}

extern "C" bool FrameStepper_RequestMatchRestart()
{
    return RequestMatchRestart();
}

// The synchronized restart, with the battle giving way to the shared
// character select instead of starting over (RESTART_CHARSEL). Asked for by
// one player (the host); the other is sent the same frame.
extern "C" bool FrameStepper_RequestSelectRestart()
{
    if (Spectate_IsViewing() || !Netplay_IsActive())
        return false;
    if (g_restartTargetFrame >= 0 || g_trainingRestartBarrier ||
        g_nativeRestartTransitionPending)
        return false;
    if (!IsPastIntroStep())
        return false;

    Controller_ClearDesyncDetection();
    Rollback_ClearPendingReSimulation();
    const int32_t targetFrame = Controller_GetNetFrameCount();
    uint64_t sReplay = *(uint64_t*)_addr(0x140D4D9D8);
    if (sReplay)
        g_restartRoundSeed = *(uint32_t*)(sReplay + 0x58);
    Netplay_SendSelectRestart(targetFrame, g_restartRoundSeed);
    g_restartKind = RESTART_CHARSEL;
    g_restartButtonMode = 0;
    g_restartTargetFrame = targetFrame;
    HookLog("FrameStepper: scheduled the character select for frame %d\n", targetFrame);
    return true;
}

// The seed the last restart was given. The restart through the character
// select puts it in place again when the battle is finally booted.
extern "C" uint32_t FrameStepper_GetRestartSeed()
{
    return g_restartRoundSeed;
}

extern "C" void FrameStepper_SetRestartSeed(uint32_t seed)
{
    g_restartRoundSeed = seed;
    uint64_t sReplay = *(uint64_t*)_addr(0x140D4D9D8);
    if (sReplay) {
        *(uint32_t*)(sReplay + 0x23424) = seed;
        *(uint32_t*)(sReplay + 0x58) = seed;
    }
}

extern "C" void FrameStepper_ScheduleAutoTestRestart(uint32_t roundSeed)
{
    if (!Netplay_IsActive() || !Netplay_IsHost() || g_restartTargetFrame >= 0)
        return;
    g_restartRoundSeed = roundSeed;
    g_restartKind = RESTART_TRAINING;
    g_restartButtonMode = 12;
    g_restartTargetFrame = Controller_GetNetFrameCount() + 25;
    Netplay_SendTrainingRestart(g_restartTargetFrame, g_restartRoundSeed,
                                g_restartButtonMode);
    HookLog("AutoTestNet: synchronized mode-12 training restart scheduled for frame %d seed=0x%08X\n",
            g_restartTargetFrame, g_restartRoundSeed);
}

extern "C" bool FrameStepper_ScheduleRosterRestart(int32_t targetFrame,
                                                    uint32_t roundSeed)
{
    if (g_restartTargetFrame >= 0 || g_trainingRestartBarrier)
        return false;
    const int32_t currentFrame = Controller_GetNetFrameCount();
    if (Netplay_IsActive() && targetFrame < currentFrame + 3)
        return false;

    g_restartRoundSeed = roundSeed;
    // Use the full phase-12 restart path. The training-button path preserves
    // flagged game effects whose owning characters are replaced by the roster.
    g_restartKind = RESTART_FULL_MATCH;
    g_restartButtonMode = 0;
    g_restartTargetFrame = Netplay_IsActive() ? targetFrame : currentFrame;
    return true;
}

static int32_t GetNetplaySettingsEffectiveFrame()
{
    // Reliable setting changes need a common future boundary. Do not cap this
    // lead by the unrelated 15-frame input-delay limit.
    int32_t leadFrames = (int32_t)(Netplay_GetRTT() * 60 / 1000) + 3;
    if (leadFrames < 3) leadFrames = 3;
    leadFrames = (leadFrames + 1) / 2;
    return Controller_GetNetFrameCount() + leadFrames;
}

// Each player has their own input delay: a change is not sent to the other.
static void ScheduleNetplayDelay(int32_t delay)
{
    if (delay < 0) delay = 0;
    if (delay > kMaxInputDelay) delay = kMaxInputDelay;
    if (delay == 0 &&
        (Controller_GetRollbackFrames() == 0 ||
         Controller_IsRollbackChangePending()))
        return;

    Controller_ScheduleDelayFrames(delay, GetNetplaySettingsEffectiveFrame());
}

// The mid-match restart (F11, the pause menu's Restart Match), the character
// select (F8) and the delay keys and buttons. Off in a room match unless its
// host turned ALLOW HOTKEYS on: either player could restart the match on the
// other at any moment. This is the one place to read it. Outside a room they
// stay.
extern "C" bool FrameStepper_MidMatchChangesAllowed()
{
    // A lobby test build plays both sides on one machine, so they stay there.
    return LocalLobby_Enabled() || !LobbyFlow_InRoomMatch() || LobbyFlow_RoomAllowsHotkeys();
}

// A restart the other player sent: the ones this player could have asked of
// them in the same match, and no others.
static bool RemoteRestartAllowed(uint32_t kind)
{
    // The training-button restart is the test suite's, between two games
    // started for it; its button value is not checked for any other use.
    if (kind == RESTART_TRAINING)
        return GetLaunchOption() == LAUNCH_DUAL_TRAINING;
    if (kind != RESTART_FULL_MATCH && kind != RESTART_CHARSEL)
        return false;
    if (FrameStepper_MidMatchChangesAllowed())
        return true;
    // The way out of a desync, as F11 is on the desync screen. Also once the
    // screen has been dismissed here: the other player may still be on it.
    if (kind == RESTART_FULL_MATCH && (g_desyncDetected || g_desyncSeen))
        return true;
    return LobbyFlow_AcceptsResultRestart(kind == RESTART_CHARSEL);
}

static void AdjustNetplayDelay(int32_t delta)
{
    if (!FrameStepper_MidMatchChangesAllowed())
        return;
    if (Controller_IsDelayChangePending())
        return;
    ScheduleNetplayDelay(Controller_GetDelayFrames() + delta);
}

// ---------------------------------------------------------------------------
// Addresses (VAs, converted at runtime via _addr)
// ---------------------------------------------------------------------------

// vtable entry for sMvc3Main::move
static constexpr uintptr_t MOVE_VTABLE_ENTRY = 0x140B091F0;

// CALL at umvc3.exe+31CD59 calls sub_1402CE750 (SetText)
static constexpr uintptr_t HOOK_CALL_SITE = 0x14031CD59;

// Pointers
static constexpr uintptr_t MVC3_MAIN_PTR    = 0x140E177E8;
static constexpr uintptr_t MVC3_MANAGER_PTR = 0x140D510A0;
static constexpr uintptr_t CHARACTER_PTR    = 0x140D44A70;
static constexpr uintptr_t GAME_CONFIG_PTR  = 0x140D50F88;
static constexpr uintptr_t MEMORY_ALLOCATOR_TABLE = 0x140D762F0;
static constexpr uint32_t MEMORY_ALLOCATOR_COUNT = 64;
static constexpr uint32_t EFFECT_ALLOCATOR_SLOT = 12;

// Functions
static constexpr uintptr_t SHOW_LOADING_ADDR = 0x140253380;
static constexpr uintptr_t SET_TEXT_FUNC     = 0x1402CE750;
static constexpr uintptr_t REPLAY_ROUND_START_ADDR = 0x1401CFA90;

static bool SynchronizeRoundRng(uint32_t seed)
{
    uint64_t sReplay = *(uint64_t*)_addr(0x140D4D9D8);
    if (!sReplay) return false;

    *(uint32_t*)(sReplay + 0x23424) = seed;
    *(uint32_t*)(sReplay + 0x58) = seed;
    using ReplayRoundStartFn = void(__fastcall*)(uint64_t);
    ((ReplayRoundStartFn)_addr(REPLAY_ROUND_START_ADDR))(sReplay);
    return true;
}

static void MaybeLogHandshakeStall(uint64_t action, int32_t step,
                                   int32_t pendingStep, int32_t introSubstate)
{
    const DWORD now = GetTickCount();
    if (g_handshakeTraceGeneration != g_battleGeneration) {
        g_handshakeTraceGeneration = g_battleGeneration;
        g_handshakeStartTick = now;
        g_handshakeStallLogged = false;
    }
    if (g_handshakeStallLogged || now - g_handshakeStartTick < 5000)
        return;

    uint64_t replay = *(uint64_t*)_addr(0x140D4D9D8);
    int32_t replayFrame = replay ? *(int32_t*)(replay + 0x54) : -1;
    HookLog("Netplay: startup barrier stalled action=0x%llX step=%d pending=%d "
            "sub=%d replay=%d ready=%d/%d release=%d/%d seed=%d flags=0x%X "
            "generation=%u\n",
            action, step, pendingStep, introSubstate, replayFrame,
            g_localReady ? 1 : 0, g_remoteReady ? 1 : 0,
            g_localRelease ? 1 : 0, g_remoteRelease ? 1 : 0,
            g_roundSeedReady ? 1 : 0, g_advertisedBattleFlags,
            g_battleGeneration);
    g_handshakeStallLogged = true;
}

static void TryCaptureHostRoundSeed()
{
    if (!Netplay_IsHost() || g_roundSeedReady)
        return;

    uint64_t replay = *(uint64_t*)_addr(0x140D4D9D8);
    if (!replay)
        return;

    g_roundSeed = *(uint32_t*)(replay + 0x58);
    g_roundSeedReady = true;
    HookLog("Netplay: captured host round seed 0x%08X for generation=%u\n",
            g_roundSeed, g_battleGeneration);
}

// ---------------------------------------------------------------------------
// Offsets
// ---------------------------------------------------------------------------
static constexpr uintptr_t BattleSetting_offset = 0x40;
static constexpr uintptr_t GameMode_offset      = 0x34C;
// Battle type values at sBattleSetting+0x34C (confirmed via Ghidra):
//   1 = Arcade
//   2 = Attract mode
//   3 = Online (player match)
//   4 = Online spectator/watch battle
//   5 = Training
//   7 = Unknown mode 7
//   8 = Heroes & Heralds
//   9 = Online (alt)
static constexpr uintptr_t P1ChrNode_offset     = 0x58;

// ---------------------------------------------------------------------------
// Message IDs (from ColorExpand msg_sys_menu_en.msd)
// ---------------------------------------------------------------------------
static constexpr int32_t MSG_NOW_LOADING = 0x762; // "NOW LOADING"
static constexpr int32_t MSG_PAUSED      = 0xC59; // "PAUSED"

// ---------------------------------------------------------------------------
// Configurable keybinds
// ---------------------------------------------------------------------------
static int KEY_PAUSE   = VK_F2;
static int KEY_ADVANCE = VK_F3;

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
static bool isPaused     = false;
bool FrameStepper_IsPaused() { return isPaused; }
static bool advanceFrame = false;

// Frame counter: incremented each time a game frame actually advances while paused
static int frameCounter  = 0;

// aNextBattle tracker for one-time flag init
static uint64_t s_lastBattleObj = 0;

// Network input capture (captured from HookedMove after oMove runs)
static uint32_t g_netP1Input   = 0; // battleState+0xd58 — P1's processed input (what would be sent)
static uint32_t g_bsP2Input    = 0; // battleState+0xd60 — P2 input candidate
static uint32_t g_netP2Read    = 0; // GetsCurrentInput_withSOCD(pad,1)
static uint32_t g_padP2Input   = 0; // pad + 0x49c — raw pad slot 1 input
static bool     g_netDataValid = false;


// Input buffer data — captured from cChrInput__getInputBuffer (0x1401cc5d0)
// and the buffer reader FUN_1402894d0 (0x1402894d0)
static uint64_t   g_inputBufBase = 0;     // input buffer base pointer (cChrInput object)
static uint64_t   g_inputBufPtr  = 0;     // actual buffer pointer (from +0x2030)
static uint32_t   g_inputBuf[10] = {0};   // first 10 uint32 from buffer
static int        g_inputBufFrames = 0;   // how many frames of data seen
static bool       g_inputBufValid = false;

// D3D9 device pointer, set from FrameStepper_SetDevice
static LPDIRECT3DDEVICE9 g_pDevice = nullptr;

// Game window handle for forcing repaints
static HWND g_hWnd = nullptr;

// Pause frame snapshot: captures the back buffer once when pause starts
// and whenever a frame is advanced, so the frozen game image stays
// consistent across D3D9 buffer swaps.
static IDirect3DTexture9* g_pPauseTexture    = nullptr;
static bool               g_captureRequested = false;

static const char* DecodeDirection(uint32_t input)
{
    switch (input & 0x0F) {
    case 0x01: return "6";
    case 0x02: return "4";
    case 0x04: return "8";
    case 0x05: return "9";
    case 0x06: return "7";
    case 0x08: return "2";
    case 0x09: return "3";
    case 0x0A: return "1";
    default:   return "5";
    }
}

static void AppendButtons(char* buf, size_t len, uint32_t input)
{
    char tmp[128] = "";
    auto append = [&](const char* name, uint32_t bit) {
        if (input & bit) {
            if (tmp[0]) strcat(tmp, " ");
            strcat(tmp, name);
        }
    };
    append("L", 0x0010);
    append("M", 0x0020);
    append("H", 0x0040);
    append("S", 0x0080);
    append("A1", 0x0100);
    append("A2", 0x0200);
    append("L+M", 0x0400);
    append("L+H", 0x0800);
    append("M+H", 0x1000);
    append("L+M+H", 0x2000);
    strncpy(buf, tmp, len - 1);
    buf[len - 1] = '\0';
}

// ---------------------------------------------------------------------------
// Input display function pointers (used during pause to show current inputs)
// ---------------------------------------------------------------------------
typedef uint64_t(__fastcall* sPad__getInstance_t)();
static constexpr uintptr_t SPAD_GET_INSTANCE_ADDR = 0x140001B00;

typedef uint64_t(__fastcall* GetsCurrentInput_withSOCD_t)(uint64_t padInstance, uint32_t playerIndex);
static constexpr uintptr_t GET_CURRENT_INPUT_ADDR = 0x1402B3700;

// ---------------------------------------------------------------------------
// Original function pointer for the vtable-hooked move
// ---------------------------------------------------------------------------
typedef void(__fastcall* Move_t)(void*);
static Move_t oMove = nullptr;

static float GetGameUpdatesPerSecond(int32_t currentFrame)
{
    static ULONGLONG sampleStart = 0;
    static int32_t sampleFrame = -1;
    static float updatesPerSecond = 0.0f;

    const ULONGLONG now = GetTickCount64();
    if (sampleStart == 0 || currentFrame < sampleFrame) {
        sampleStart = now;
        sampleFrame = currentFrame;
        updatesPerSecond = 0.0f;
        return updatesPerSecond;
    }

    const ULONGLONG elapsedMs = now - sampleStart;
    if (elapsedMs >= 500) {
        updatesPerSecond = static_cast<float>(currentFrame - sampleFrame) *
                           (1000.0f / static_cast<float>(elapsedMs));
        sampleStart = now;
        sampleFrame = currentFrame;
    }
    return updatesPerSecond;
}

// Forward declarations
static void CaptureNetInput();
static bool IsTrainingMode();
// The waiting notice only comes up once a pre-match barrier has held this game
// for this long without a break. Shorter waits (the other side still loading)
// just hold the picture.
static constexpr ULONGLONG MATCH_START_WAIT_POPUP_DELAY_MS = 1500;

enum class PreMatchWaitBarrier : uint8_t {
    Opening = 1,
    Intro = 2,
};

static bool ShouldTickPreMatchWaitPopup(PreMatchWaitBarrier barrier)
{
    const uint8_t barrierId = static_cast<uint8_t>(barrier);
    if (g_restartWaitPopupBarrier != 0)
        return g_restartWaitPopupBarrier == barrierId;

    // Each barrier is timed on its own: the load between the two is not
    // waiting.
    const ULONGLONG now = GetTickCount64();
    if (g_restartWaitStartTick == 0 || g_restartWaitTimedBarrier != barrierId) {
        g_restartWaitStartTick = now;
        g_restartWaitTimedBarrier = barrierId;
    }
    if (now - g_restartWaitStartTick < MATCH_START_WAIT_POPUP_DELAY_MS)
        return false;

    g_restartWaitPopupBarrier = barrierId;
    return true;
}

// The game starts once both players have released the barrier, and each
// learns of the other's release one trip of the connection after it was made.
// Starting on that alone, the player who released last started first, by that
// one trip: the player whose game had been ready and waiting ran ahead of the
// other from frame 0, took all of the rollback, and time sync needed seconds
// to bring the two together (the jitter at the start of a round).
//
// So neither starts before its own release has had the time to arrive. With
// releases made at a and b and a trip taking L, both start at max(a, b) + L:
// the same moment, as far as the two directions take equally long and the
// round trip figure is right. What is left over is for time sync.
static bool StartMomentReached()
{
    static constexpr uint32_t kLongestTripMs = 250;
    uint32_t roundTrip = Netplay_GetAverageRTT();
    if (!roundTrip) roundTrip = Netplay_GetRTT();
    uint32_t trip = roundTrip / 2;
    if (trip > kLongestTripMs) trip = kLongestTripMs;
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    if ((now.QuadPart - g_localReleaseQpc) * 1000 < (int64_t)trip * frequency.QuadPart)
        return false;
    HookLog("Netplay: start held %lld ms after this side's release (one trip: %u ms)\n",
            (long long)((now.QuadPart - g_localReleaseQpc) * 1000 / frequency.QuadPart), trip);
    return true;
}

static void PresentFrozenFrame()
{
    if (!g_pDevice)
        return;
    if (SUCCEEDED(g_pDevice->BeginScene()))
        g_pDevice->EndScene();
    g_pDevice->Present(nullptr, nullptr, nullptr, nullptr);
}

extern "C" void Controller_OnFrameStart();
extern "C" void Controller_OnFrameEnd();

// A spectator's turn at the frame boundary: what the log of the watched match
// allows next. Returns false when no frame is to be simulated this tick.
static int32_t g_spectatorFrame = -1;
// Running dry for a moment just freezes the picture, as a player waiting on
// a late input does; a longer wait shows the game's own waiting notice.
static ULONGLONG g_spectatorHoldSince = 0;
static bool g_spectatorShowWait = false;
static constexpr ULONGLONG SPECTATOR_WAIT_NOTICE_MS = 1500;
static constexpr ULONGLONG SPECTATOR_CATCH_UP_BUDGET_MS = 24;
// Snapshots taken for a spectator's catch-up are still held.
static bool g_spectatorResimSnapshots = false;

// A replay is standing still (paused, or played to its end): the battle is
// paused natively and goes on being drawn, with no waiting notice.
static bool g_replayStandsStill = false;

static bool SpectatorFrameStart(void* sMvc3Main)
{
    g_spectatorFrame = -1;
    g_spectatorShowWait = false;
    g_replayStandsStill = false;
    int32_t frame = Controller_SpectatorFrameStart();
    if (frame < 0)
        return true; // the battle is not far enough along to have a frame yet

    typedef uint64_t(__fastcall* GetAction_t)();
    const uint64_t action = ((GetAction_t)_addr(0x140001A90))();
    const int32_t step = action ? *(int32_t*)(action + 0xD8) : 0;
    int32_t fastForward = 0;
    switch (Spectate_Next(frame, step, &fastForward)) {
    case SpectateStep::Hold: {
        if (Replay_IsPlaying()) {
            g_spectatorHoldSince = 0;
            g_replayStandsStill = true;
            return false;
        }
        const ULONGLONG now = GetTickCount64();
        if (!g_spectatorHoldSince)
            g_spectatorHoldSince = now;
        g_spectatorShowWait = now - g_spectatorHoldSince >= SPECTATOR_WAIT_NOTICE_MS;
        return false;
    }
    case SpectateStep::Leave:
        LobbyFlow_RequestReturnToLobby("");
        return false;
    case SpectateStep::Restart:
        // The same synchronized restart the players ran, due at once.
        if (g_restartTargetFrame < 0 && !g_trainingRestartBarrier &&
            !g_nativeRestartTransitionPending) {
            TrainingBootConfig config;
            uint32_t seed = 0;
            if (Spectate_GetRestart(&config, &seed)) {
                g_restartRoundSeed = seed;
                g_restartKind = RESTART_FULL_MATCH;
                g_restartButtonMode = 0;
                g_restartTargetFrame = frame;
                HookLog("FrameStepper: spectator follows the match restart at frame %d\n",
                        frame);
            }
        }
        return false;
    case SpectateStep::Select:
        // The players went to the character select: the same transition, with
        // both sides of the screen shown from the feed.
        if (g_restartTargetFrame < 0 && !g_trainingRestartBarrier &&
            !g_nativeRestartTransitionPending) {
            uint64_t sReplay = *(uint64_t*)_addr(0x140D4D9D8);
            if (sReplay)
                g_restartRoundSeed = *(uint32_t*)(sReplay + 0x58);
            g_restartKind = RESTART_CHARSEL;
            g_restartButtonMode = 0;
            g_restartTargetFrame = frame;
            HookLog("FrameStepper: spectator follows to the character select at frame %d\n",
                    frame);
        }
        return false;
    case SpectateStep::Play:
        break;
    }
    g_spectatorHoldSince = 0;
    if (fastForward < 0) {
        // Behind the feed: this frame starts a frame time late (the pacing
        // wait in the tick below takes it), so the last picture is shown twice.
        Rollback_DelayNextFrame(1);
        fastForward = 0;
    }
    if (Replay_IsPlaying()) {
        // The replay's own work at this frame: going back to a kept snapshot,
        // keeping a new one, running a recorded rollback again. The first of
        // these leaves the game on another frame.
        Replay_PlayBeforeFrame(frame, Replay_RollsBackInStep(step) && Rollback_CanReSimulate() &&
                                          !FrameStepper_IsMatchRestartPending());
        const int32_t now = Controller_SpectatorFrameStart();
        if (now < 0)
            return true;
        // Gone back: the snapshot's own frame was this tick's. The game goes
        // on from the frame after it at the next one.
        if (now != frame)
            return false;
    }
        // Whole native ticks, just not paced and not drawn; as many as fit
        // in the time one drawn frame can spare.
    // Catching up. In the fight, the rollback path itself: snapshot the frame
    // the game is on and re-simulate forward from it, the "present" being
    // `fastForward` frames on. Calling the headless tick on its own, without
    // the snapshot and restore around it, left the point characters' RNG
    // different from the players'. Re-simulation is a fight-time tool (its
    // clean-up touches the battle HUD, which the intro does not have yet),
    // so everywhere else the frames are run as undrawn live ticks.
    if (fastForward > 0 && step == 5 && Rollback_CanReSimulate()) {
        Rollback_SaveSnapshot(frame);
        Controller_AdvanceFrameCounter(fastForward);
        Rollback_ReSimulate(frame, frame + fastForward);
        g_spectatorResimSnapshots = true;
        frame = Controller_SpectatorFrameStart();
        if (frame < 0)
            return true;
    } else if (fastForward > 0) {
        const ULONGLONG started = GetTickCount64();
        Rollback_SetUndrawnLiveTicks(true);
        for (int32_t i = 0; i < fastForward && frame >= 0; ++i) {
            oMove(sMvc3Main);
            Controller_SpectatorFrameEnd(frame, 1);
            Replay_TraceFrame(frame, false);
            frame = Controller_SpectatorFrameStart();
            if (GetTickCount64() - started >= SPECTATOR_CATCH_UP_BUDGET_MS)
                break;
        }
        Rollback_SetUndrawnLiveTicks(false);
        if (frame < 0)
            return true;
    }
    if (fastForward == 0 && g_spectatorResimSnapshots && !Replay_IsPlaying()) {
        // Caught up: nothing will be rolled back to, so nothing is retained.
        // (A replay keeps snapshots to go back to.)
        g_spectatorResimSnapshots = false;
        Rollback_FreeSnapshots();
    }
    g_spectatorFrame = frame;
    return true;
}

// ---------------------------------------------------------------------------
// Hooked sMvc3Main::move — skips the call when paused unless advancing.
// ---------------------------------------------------------------------------
static void __fastcall HookedMove(void* sMvc3Main)
{
    if (!GameplayHooks_IsActive()) {
        oMove(sMvc3Main);
        return;
    }
    static bool firstMove = true;
    if (firstMove) {
        BootTimer_Stamp("First sMvc3Main move");
        firstMove = false;
        // Watch from the first game tick: a start-up can hang before its
        // first frame is even begun (seen 2026-11-18).
        D3D9ResetDiagnostics_NoteGameThread();
    }

    // Rollback_ReSimulate owns the input boundary while replaying frames.
    // Re-entering the live path here can spin waiting for confirmed input.
    if (g_isResimulating)
    {
        oMove(sMvc3Main);
        return;
    }

    LagDiagnosticScope diagnostic(LagMetric::Frame, Controller_GetNetFrameCount());
    ApplyAdvancedLaunchConfig();
    // In-game lobby: room upkeep during a match and the return-to-room request.
    { SlowSection slow("the lobby's game tick (LobbyFlow_GameTick)"); LobbyFlow_GameTick(); }
    { SlowSection slow("the replay command-line tick"); Replay_CommandLineTick(); }
    // Discord presence: a snapshot every 30 ticks, and the worker that
    // publishes it. Normal Launch never gets here (gameplay hooks are
    // inactive), so it publishes nothing.
    { SlowSection slow("the Discord presence tick"); DiscordPresence_GameTick(); }

    // These setters rewrite live sMain timing and subsystem state. Applying
    // them from the initialization thread can race native startup before the
    // first game tick, so perform them here on the game thread instead.
    static bool netplayDeterminismApplied = false;
    if (Netplay_IsActive() && !netplayDeterminismApplied) {
        Rollback_ApplyNetplayDeterminism();
        netplayDeterminismApplied = true;
    }

    { SlowSection slow("the character-select overlay update"); ChrSelImGui_Update(); }
    { SlowSection slow("the benchmark update"); LiveBenchmark_Update(); }

    if (!Netplay_IsActive()) {
        GameUI_SetWaitingForOpponent(false);
        g_restartWaitStartTick = 0;
        g_restartWaitPopupBarrier = 0;
    }
    if (g_opponentDisconnected)
        GameUI_TryShowOpponentDisconnected();

    if (isPaused)
    {
        if (advanceFrame)
        {
            advanceFrame = false;
            frameCounter++;
            if (Netplay_IsActive())
            {
                Controller_OnFrameStart();
                if (Controller_IsPredictionBudgetExhausted()) {
                    if (Controller_ShouldShowPredictionBudgetExhausted())
                        PresentFrozenFrame();
                    return;
                }
            }
            oMove(sMvc3Main);
            if (Netplay_IsActive())
            {
                Controller_OnFrameEnd();
            }
        }
        else
            PresentFrozenFrame();
        return;
    }

    // Restart immediately offline or at the agreed frame during netplay.
    // Perform it before the game tick, then let the intro run again.
    const bool restartNetplay = Netplay_IsActive();
    if (g_restartTargetFrame >= 0 &&
        (!restartNetplay || Controller_GetNetFrameCount() >= g_restartTargetFrame))
    {
        if (g_restartKind == RESTART_FULL_MATCH) {
            if (!ChrSelImGui_ApplyRestart(g_restartTargetFrame)) {
                HookLog("FrameStepper: character-select restart rejected at frame %d\n",
                        g_restartTargetFrame);
                g_restartTargetFrame = -1;
                g_restartKind = RESTART_FULL_MATCH;
                g_restartButtonMode = 0;
                return;
            }
            // Spectators follow with the roster the restart was given.
            if (restartNetplay && !Spectate_IsViewing())
                Spectate_RecRestart(g_restartRoundSeed);
        } else if (g_restartKind == RESTART_CHARSEL) {
            // The select screen's area is asked for in place of the battle's
            // reload; the battle is booted from there once both players are
            // through it (LobbyFlow, TrainingBoot_FinishSelectRestart).
            if (!restartNetplay || !LobbyFlow_BeginMatchCharSelect()) {
                HookLog("FrameStepper: character select rejected at frame %d\n",
                        g_restartTargetFrame);
                g_restartTargetFrame = -1;
                g_restartKind = RESTART_FULL_MATCH;
                g_restartButtonMode = 0;
                return;
            }
        }
        HookLogFlush();
        const bool selectTransition = g_restartKind == RESTART_CHARSEL;
        const bool fullRosterTransition =
            ChrSelImGui_TakeFullTransitionRequested() || selectTransition;
        static constexpr uintptr_t MVC3_MANAGER_PTR = 0x140D510A0;
        static constexpr uintptr_t SMVC3MGR_ACTION_OFFSET = 0x48;
        static constexpr uintptr_t SREPLAY_PTR = 0x140D4D9D8;
        uint64_t sMvc3Manager = *(uint64_t*)_addr(MVC3_MANAGER_PTR);
        uint64_t sAction = sMvc3Manager
            ? *(uint64_t*)(sMvc3Manager + SMVC3MGR_ACTION_OFFSET) : 0;
        uint64_t sReplay = *(uint64_t*)_addr(SREPLAY_PTR);

        Controller_ClearDesyncDetection();

        if (restartNetplay && g_restartKind == RESTART_TRAINING) {
            g_restartWaitStartTick = 0;
            g_restartWaitPopupBarrier = 0;
            Rollback_ClearPendingReSimulation();
            Netplay_ClearInputQueues();
            Controller_ResetBuffers();
            Rollback_ResetNetplayOutputDirectory();
            if (Profile_Enabled()) {
                char outputDirectory[MAX_PATH] = {};
                Rollback_GetNetplayOutputDirectory(outputDirectory,
                                                   sizeof(outputDirectory));
            }
            if (sAction) {
                using SetRestartModeFn = void(__fastcall*)(uint64_t, int32_t);
                ((SetRestartModeFn)_addr(0x14000AF90))(sAction, 3);
                ((SetRestartModeFn)_addr(0x140207530))(sAction,
                                                       g_restartButtonMode);
                Controller_ResetFightTimer(sAction);
            }
            Rollback_FreeSnapshots();
            g_battleSynchronized = false;
            g_localReady = false;
            g_remoteReady = false;
            g_localRelease = false;
            g_remoteRelease = false;
            g_roundSeed = g_restartRoundSeed;
            g_roundSeedReady = true;
            g_trainingRestartBarrier = true;
            g_trainingRestartLeftFighting = false;
            g_localFighting = false;
            g_remoteFighting = false;
            g_desyncCheckReady = false;
            ++g_battleGeneration;
            if (g_battleGeneration == 0)
                g_battleGeneration = 1;
            ResetOpeningMemberHandshake();
            g_advertisedBattleFlags = 0;
            g_battleAdvertiseTick = 0;
            HookLog("FrameStepper: requested synchronized training restart buttonMode=%d frame=%d generation=%u seed=0x%08X\n",
                    g_restartButtonMode, Controller_GetNetFrameCount(),
                    g_battleGeneration, g_restartRoundSeed);
            g_restartTargetFrame = -1;
            g_restartKind = RESTART_FULL_MATCH;
            g_restartButtonMode = 0;
        } else {

        if (restartNetplay)
            Rollback_ApplyNetplayDeterminism();
        if (sReplay) {
            *(uint32_t*)(sReplay + 0x23424) = g_restartRoundSeed;
            *(uint32_t*)(sReplay + 0x58) = g_restartRoundSeed;
        }
        if (sAction && !fullRosterTransition) {
            // Follow the native rematch path. Phase 12 retires the previous
            // camera, stage, shot, effect, and sUnit entries before returning
            // to phase 2; jumping straight to phase 2 leaves stale unit nodes.
            using SetRestartModeFn = void(__fastcall*)(uint64_t, int32_t);
            using SetNextStepFn = void(__fastcall*)(uint64_t, int32_t);
            ((SetRestartModeFn)_addr(0x14000AF90))(sAction, 1);
            ((SetNextStepFn)_addr(0x14000AE00))(sAction, 12);
            g_nativeRestartTransitionPending = restartNetplay;
        }
        else if (fullRosterTransition) {
            g_nativeRestartTransitionPending = restartNetplay;
        }

        Rollback_FreeSnapshots();
        if (restartNetplay) {
            g_restartWaitStartTick = 0;
            g_restartWaitPopupBarrier = 0;
            Netplay_ClearInputQueues();
            Controller_ResetBuffers();
            Controller_ResetFrameEpoch();
            Rollback_ResetNetplayOutputDirectory();
            if (Profile_Enabled()) {
                char outputDirectory[MAX_PATH] = {};
                Rollback_GetNetplayOutputDirectory(outputDirectory,
                                                   sizeof(outputDirectory));
            }

            g_battleSynchronized = false;
            g_localReady = false;
            g_remoteReady = false;
            g_localRelease = false;
            g_remoteRelease = false;
            g_roundSeedReady = false;
            g_roundSeed = 0;
            g_localFighting = false;
            g_remoteFighting = false;
            g_desyncCheckReady = false;
            ++g_battleGeneration;
            if (g_battleGeneration == 0)
                g_battleGeneration = 1;
            ResetOpeningMemberHandshake();
            g_advertisedBattleFlags = 0;
            g_battleAdvertiseTick = 0;
        }
        g_restartTargetFrame = -1;
        g_restartKind = RESTART_FULL_MATCH;

        HookLog("FrameStepper: queued %s (%s, generation=%u seed=0x%08X)\n",
                  selectTransition ? "character select"
                  : fullRosterTransition ? "full roster transition" : "match restart",
                  restartNetplay ? "netplay" : "offline",
                  g_battleGeneration, g_restartRoundSeed);
        }
    }

    if (Netplay_IsActive())
    {
        // Inbound control packets. The other player's input delay is theirs
        // alone and changes nothing here; the rollback window is shared.
        int32_t remoteDelay = -1;
        int32_t remoteDelayFrame = -1;
        while (Netplay_GetInboundDelay(remoteDelay, remoteDelayFrame)) {}
        int32_t remoteRollback = -1;
        int32_t remoteRollbackFrame = -1;
        while (Netplay_GetInboundRollback(remoteRollback, remoteRollbackFrame))
        {
            // The rollback window is fixed; a peer cannot change it.
        }

        uint32_t remoteGeneration = 0;
        uint32_t remoteFlags = 0;
        uint32_t remoteRoundSeed = 0;
        uint32_t remoteOpeningMember = 0;
        while (Netplay_GetInboundBattleReady(remoteGeneration, remoteFlags,
                                              remoteRoundSeed,
                                              remoteOpeningMember))
        {
            if (remoteGeneration == g_battleGeneration)
            {
                g_remoteReady |= (remoteFlags & BATTLE_SYNC_READY) != 0;
                g_remoteRelease |= (remoteFlags & BATTLE_SYNC_RELEASE) != 0;
                g_remoteFighting |= (remoteFlags & BATTLE_SYNC_FIGHTING) != 0;
                if ((remoteFlags & BATTLE_SYNC_OPENING_READY) != 0 &&
                    remoteOpeningMember <= 2) {
                    g_remoteOpeningMember = remoteOpeningMember;
                    g_remoteOpeningReady = true;
                }
                g_remoteOpeningRelease |=
                    (remoteFlags & BATTLE_SYNC_OPENING_RELEASE) != 0;
                if (!Netplay_IsHost() && (remoteFlags & BATTLE_SYNC_SEED) != 0) {
                    g_roundSeed = remoteRoundSeed;
                    g_roundSeedReady = true;
                }
            }
        }

        // A spectator's opponent is the log of the match being watched: it
        // is "ready" as soon as the feed has delivered the game's seed and
        // opening characters, and it never needs anything from us.
        const bool viewing = Spectate_IsViewing();
        // Loaded for a game the players then never began: back to the room.
        if (viewing && !g_battleSynchronized && g_restartTargetFrame < 0 &&
            Spectate_GameAbandoned())
            LobbyFlow_RequestReturnToLobby("");
        uint32_t watchedSeed = 0;
        uint32_t watchedOpening[2] = {0, 0};
        const bool watchedStartKnown = viewing && !g_battleSynchronized &&
            g_restartTargetFrame < 0 &&
            Spectate_GetGameStart(&watchedSeed, &watchedOpening[0], &watchedOpening[1]);
        if (watchedStartKnown) {
            g_remoteReady = true;
            g_remoteRelease = true;
            g_roundSeed = watchedSeed;
            g_roundSeedReady = true;
            g_remoteOpeningMember = watchedOpening[0];
            g_remoteOpeningReady = true;
            g_remoteOpeningRelease = true;
        }
        if (viewing)
            g_remoteFighting = true;

        typedef uint64_t(__fastcall* GetAction_t)();
        static GetAction_t getAction = (GetAction_t)_addr(0x140001A90);
        uint64_t action = getAction();
        int32_t step = action ? *(int32_t*)(action + 0xD8) : 0;
        int32_t pendingStep = action ? *(int32_t*)(action + 0xDC) : -1;
        const bool enteringIntro = action && pendingStep == 2 && step != 2 &&
                                   !g_trainingRestartBarrier;

        if (!g_battleSynchronized && enteringIntro) {
            if (!g_localOpeningReady && viewing) {
                // Player 2's pick, from the log (a spectator stands in the
                // client's place; nothing of its own is ever captured).
                if (watchedStartKnown) {
                    g_localOpeningMember = watchedOpening[1];
                    g_localOpeningReady = true;
                }
            } else if (!g_localOpeningReady) {
                g_localOpeningMember = Controller_CaptureOpeningMember();
                g_localOpeningReady = true;
                HookLog("Netplay: opening member selected team=%u member=%u "
                        "generation=%u\n",
                        Netplay_IsHost() ? 0u : 1u, g_localOpeningMember,
                        g_battleGeneration);
            }
            if (g_remoteOpeningReady)
                g_localOpeningRelease = true;
        }

        if (g_nativeRestartTransitionPending && action &&
            !TrainingBoot_IsRestartPending())
        {
            if (step == 2)
            {
                g_nativeRestartTransitionPending = false;
                HookLog("FrameStepper: native match restart reached intro (generation=%u)\n",
                        g_battleGeneration);
            }
            else if (step >= 8 && step <= 11 && pendingStep < 0)
            {
                using SetNextStepFn = void(__fastcall*)(uint64_t, int32_t);
                ((SetNextStepFn)_addr(0x14000AE00))(action, 12);
                pendingStep = 12;
                HookLog("FrameStepper: requeued dropped phase-12 restart from step=%d "
                        "(generation=%u)\n", step, g_battleGeneration);
            }
        }

        if (!g_battleSynchronized)
        {
            int32_t introSubstate = action ? *(int32_t*)(action + 0xE0) : 0;
            MaybeLogHandshakeStall(action, step, pendingStep, introSubstate);

            if (g_trainingRestartBarrier) {
                if (step != 5)
                    g_trainingRestartLeftFighting = true;
                if (!g_localReady && g_trainingRestartLeftFighting && step == 5) {
                    g_localReady = true;
                    HookLog("AutoTestNet: local training restart ready (generation=%u)\n",
                            g_battleGeneration);
                }
            } else if (!g_localReady && !TrainingBoot_IsRestartPending() &&
                       step == 2 && pendingStep < 0)
            {
                g_localReady = true;
                // Phase 2 setup is completed by sAction__executeMatchPhase
                // before the first intro tick. mSubStep may still be zero if
                // that tick was gated by a native pause on this frame.
                HookLog("Netplay: Local intro ready (generation=%u, substate=%d)\n",
                         g_battleGeneration, introSubstate);
            }

            // Do not permanently strand the host if sReplay is published one
            // tick after phase 2 becomes visible on this machine.
            if (g_localReady)
                TryCaptureHostRoundSeed();

            // RELEASE acknowledges that this peer observed the remote READY.
            // A one-way READY is insufficient: its sender may otherwise stay
            // frozen while the receiver starts and predicts frames without it.
            if (g_localReady && g_remoteReady && g_roundSeedReady && !g_localRelease) {
                g_localRelease = true;
                LARGE_INTEGER releasedAt;
                QueryPerformanceCounter(&releasedAt);
                g_localReleaseQpc = releasedAt.QuadPart;
            }
        }

        uint32_t localFlags = (g_localReady ? BATTLE_SYNC_READY : 0) |
                              (g_localRelease ? BATTLE_SYNC_RELEASE : 0) |
                              (g_localFighting ? BATTLE_SYNC_FIGHTING : 0) |
                              (Netplay_IsHost() && g_roundSeedReady ? BATTLE_SYNC_SEED : 0) |
                              (g_localOpeningReady ? BATTLE_SYNC_OPENING_READY : 0) |
                              (g_localOpeningRelease ? BATTLE_SYNC_OPENING_RELEASE : 0);
        g_battleAdvertiseTick++;
        if (localFlags != 0 &&
            (localFlags != g_advertisedBattleFlags || g_battleAdvertiseTick >= 30))
        {
            Netplay_SendBattleReady(g_battleGeneration, localFlags, g_roundSeed,
                                    g_localOpeningMember);
            g_advertisedBattleFlags = localFlags;
            g_battleAdvertiseTick = 0;
        }

        if (!g_battleSynchronized && enteringIntro) {
            if (!g_localOpeningRelease || !g_remoteOpeningRelease) {
                // The native network-wait pause blocks sAction from consuming
                // pendingStep while leaving the popup's UI move line active.
                // Keep ticking the pre-match scene so the modal can animate.
                if (ShouldTickPreMatchWaitPopup(PreMatchWaitBarrier::Opening)) {
                    GameUI_SetWaitingForOpponent(true);
                    oMove(sMvc3Main);
                }
                return;
            }

            GameUI_SetWaitingForOpponent(false);

            if (!g_openingMembersApplied) {
                uint32_t team0Member = Netplay_IsHost()
                    ? g_localOpeningMember : g_remoteOpeningMember;
                uint32_t team1Member = Netplay_IsHost()
                    ? g_remoteOpeningMember : g_localOpeningMember;
                Controller_SetOpeningMembers(team0Member, team1Member);
                g_openingMembersApplied = true;
                HookLog("Netplay: opening members synchronized p1=%u p2=%u "
                        "generation=%u\n", team0Member, team1Member,
                        g_battleGeneration);
            }
        }

        if (!g_battleSynchronized && g_localRelease && g_remoteRelease &&
            (viewing || StartMomentReached()))
        {
            if (!SynchronizeRoundRng(g_roundSeed)) {
                HookLog("Netplay: cannot synchronize round RNG; sReplay unavailable\n");
                return;
            }
            AutoTest_ApplyMatchStartPositions();

            Netplay_ClearInputQueues();
            Controller_ResetBuffers();
            Controller_ResetFrameEpoch();
            // Establish the fight-clock epoch at the same mutual-release
            // boundary on both peers. Otherwise the first stepFighting hook
            // can capture a local pre-release frame and shift the round clock.
            uint64_t releasedManager = *(uint64_t*)_addr(0x140D510A0);
            uint64_t releasedAction = releasedManager
                ? *(uint64_t*)(releasedManager + 0x48) : 0;
            Controller_ResetFightTimer(releasedAction);
            Rollback_FreeSnapshots();
            g_battleSynchronized = true;
            g_restartWaitStartTick = 0;
            g_restartWaitPopupBarrier = 0;
            if (g_trainingRestartBarrier) {
                g_trainingRestartBarrier = false;
                g_trainingRestartLeftFighting = false;
                AutoTest_OnTrainingRestartExecuted();
            }
            Netplay_SetTimeout(AutoTest_IsActive() ? 2000 : 4000);
            HookLog("Netplay: Intro barrier released after RNG sync (generation=%u seed=0x%08X)\n",
                     g_battleGeneration, g_roundSeed);
            // Frame 0 of a game spectators can follow.
            if (!viewing)
                Spectate_RecGameStart(
                    g_battleGeneration, g_roundSeed,
                    Netplay_IsHost() ? g_localOpeningMember : g_remoteOpeningMember,
                    Netplay_IsHost() ? g_remoteOpeningMember : g_localOpeningMember);
        }

        if (g_battleSynchronized && !g_desyncCheckReady &&
            g_localFighting && g_remoteFighting)
        {
            Controller_ClearDesyncDetection();
            g_desyncCheckReady = true;
            HookLog("Netplay: desync checks enabled in fighting state (generation=%u frame=%d)\n",
                    g_battleGeneration, Controller_GetNetFrameCount());
        }

        // Keep loading normally until this machine reaches the barrier. Once
        // ready, freeze it until the mutual acknowledgement is complete.
        if (g_localReady && !g_battleSynchronized) {
            // Both released and only the start moment to come (a fraction of
            // a second, StartMomentReached): no paced tick, which would put
            // the start off to the end of its frame.
            if (g_localRelease && g_remoteRelease)
                return;
            if (ShouldTickPreMatchWaitPopup(PreMatchWaitBarrier::Intro)) {
                GameUI_SetWaitingForOpponent(true);
                oMove(sMvc3Main);
            }
            return;
        }

        if (g_battleSynchronized && viewing)
        {
            if (!SpectatorFrameStart(sMvc3Main)) {
                if (g_replayStandsStill) {
                    GameUI_SetWaitingForOpponent(false);
                    GameUI_SetBattlePaused(true);
                    oMove(sMvc3Main);
                    return;
                }
                // Not standing still: on its way into a restart, or out.
                GameUI_SetBattlePaused(false);
                // The waiting notice pauses the battle natively, so the game
                // can keep drawing (and the pause menu stays reachable).
                GameUI_SetWaitingForOpponent(g_spectatorShowWait);
                if (g_spectatorShowWait)
                    oMove(sMvc3Main);
                return;
            }
            GameUI_SetWaitingForOpponent(false);
            GameUI_SetBattlePaused(false);
        }
        else if (g_battleSynchronized)
        {
            // The opponent's input is taken as late as the frame allows.
            FrameSchedule_WaitForDecision();
            Controller_OnFrameStart();
            if (Controller_IsPredictionBudgetExhausted()) {
                const bool showWait =
                    Controller_ShouldShowPredictionBudgetExhausted();
                GameUI_SetWaitingForOpponent(showWait);
                if (showWait)
                    oMove(sMvc3Main);
                return;
            }
            GameUI_SetWaitingForOpponent(false);
        }
    }

    oMove(sMvc3Main);

    SlowSection slowTail("the frame hook's tail (frame end, input capture, logging)");
    LagDiagnosticScope tailDiagnostic(LagMetric::FrameTail);
    if (Netplay_IsActive() && g_battleSynchronized && Spectate_IsViewing())
    {
        if (g_spectatorFrame >= 0) {
            Controller_SpectatorFrameEnd(g_spectatorFrame, 0);
            Replay_TraceFrame(g_spectatorFrame, false);
        }
        g_spectatorFrame = -1;
    }
    else if (Netplay_IsActive() && g_battleSynchronized)
    {
        Controller_OnFrameEnd();
    }

    CaptureNetInput();

    // ===== Netplay: logging only =====
    if (Netplay_IsActive())
    {
        // Check the sAction step to know if gameplay has started.
        typedef uint64_t(__fastcall* GetAction_t)();
        GetAction_t getAction = (GetAction_t)_addr(0x140001A90);
        uint64_t action = getAction();
        int step = action ? *(int*)(action + 0xD8) : 0;

        static bool s_inputStarted = false;
        if (step >= 0 && !s_inputStarted) {
            s_inputStarted = true;
            HookLog("Netplay: First frame input ready (step=%d, sAction=0x%llX) — blasting packets\n",
                    step, action);
        }

        if (step >= 0)
        {
            auto sPadGetInstance = (sPad__getInstance_t)_addr(SPAD_GET_INSTANCE_ADDR);
            uint64_t pad = sPadGetInstance();
            if (pad) {
                static uint32_t s_netplayFrameCounter = 0;
                s_netplayFrameCounter++;
                if (s_netplayFrameCounter % 300 == 0) {
                    char link[160];
                    Netplay_FormatLinkLog(link, sizeof(link));
                    HookLog("[Netplay] Frame %u | RTT: %u ms | %s\n",
                            s_netplayFrameCounter, Netplay_GetRTT(), link);
                }
            }
        }
    }

}

// ---------------------------------------------------------------------------
// Capture the data that would be sent/received over network — called after oMove
// ---------------------------------------------------------------------------
static void CaptureNetInput()
{
    auto sPadGetInstance = (sPad__getInstance_t)_addr(SPAD_GET_INSTANCE_ADDR);
    auto getInput = (GetsCurrentInput_withSOCD_t)_addr(GET_CURRENT_INPUT_ADDR);
    uint64_t pad = sPadGetInstance();
    if (pad) {
        g_netP1Input = (uint32_t)getInput(pad, 0);
        g_netP2Read  = (uint32_t)getInput(pad, 1);
        g_padP2Input = *(uint32_t*)(pad + PAD_SLOT_STRIDE * 1 + PAD_SLOT_INPUT);
    } else {
        g_netP1Input = 0;
        g_netP2Read  = 0;
        g_padP2Input = 0;
    }
    g_bsP2Input = 0;
    g_netDataValid = true;
}

// ---------------------------------------------------------------------------
// Runtime check: is the game currently in a training-mode match?
// ---------------------------------------------------------------------------
static bool IsTrainingMode()
{
    uint64_t sMvc3Manager = *(uint64_t*)_addr(MVC3_MANAGER_PTR);
    if (!sMvc3Manager) return false;

    uint64_t sBattleSetting = *(uint64_t*)(sMvc3Manager + BattleSetting_offset);
    if (!sBattleSetting) return false;

    int GameMode = *(int*)(sBattleSetting + GameMode_offset);
    //if (GameMode != 5) return false; // 5 = training (see GameMode_offset comment for full enum)

    uint64_t sCharacter = *(uint64_t*)_addr(CHARACTER_PTR);
    if (!sCharacter) return false;

    uint64_t P1ChrNode = *(uint64_t*)(sCharacter + P1ChrNode_offset);
    return P1ChrNode != 0;
}

// ---------------------------------------------------------------------------
// Load keybind config from Timestone.ini  [FrameStepper] section
// ---------------------------------------------------------------------------
static void GetConfigPath(char* path, size_t pathSize)
{
    DWORD length = GetModuleFileNameA(nullptr, path, (DWORD)pathSize);
    if (length == 0 || length >= pathSize) {
        path[0] = '\0';
        return;
    }

    char* slash = strrchr(path, '\\');
    char* forwardSlash = strrchr(path, '/');
    if (!slash || (forwardSlash && forwardSlash > slash))
        slash = forwardSlash;
    char* filename = slash ? slash + 1 : path;
    snprintf(filename, pathSize - (filename - path), "Timestone.ini");
}

static void LoadConfig()
{
    char iniPath[MAX_PATH];
    GetConfigPath(iniPath, sizeof(iniPath));

    KEY_PAUSE   = GetPrivateProfileIntA("FrameStepper", "PauseKey",   VK_F2, iniPath);
    KEY_ADVANCE = GetPrivateProfileIntA("FrameStepper", "AdvanceKey", VK_F3, iniPath);
    g_statusHudMode = GetPrivateProfileIntA(
        "FrameStepper", "StatusHudMode", 1, iniPath);
    if (g_statusHudMode < 0 || g_statusHudMode > 2)
        g_statusHudMode = 1;
}

static bool SaveStatusHudMode()
{
    char iniPath[MAX_PATH];
    GetConfigPath(iniPath, sizeof(iniPath));
    if (!iniPath[0])
        return false;

    char value[2] = { (char)('0' + g_statusHudMode), '\0' };
    if (!IniSafe_WriteString(
            "FrameStepper", "StatusHudMode", value, iniPath)) {
        HookLog("FrameStepper: failed to save HUD mode to %s\n", iniPath);
        return false;
    }
    return true;
}

int FrameStepper_GetStatusHudMode() { return g_statusHudMode; }

bool FrameStepper_SetStatusHudMode(int mode)
{
    if (mode < 0 || mode > 2)
        return false;
    g_statusHudMode = mode;
    return SaveStatusHudMode();
}

// ---------------------------------------------------------------------------
// Hooked SetText — show "PAUSED" instead of "NOW LOADING" when stepper is on
// ---------------------------------------------------------------------------
static int64_t __fastcall HookedSetText(uint64_t fontWidget, int32_t msgID)
{
    if (msgID == MSG_NOW_LOADING && isPaused)
        msgID = MSG_PAUSED;

    typedef int64_t(__fastcall* SetText_t)(uint64_t, int32_t);
    return ((SetText_t)_addr(SET_TEXT_FUNC))(fontWidget, msgID);
}

// ---------------------------------------------------------------------------
// Show the loading/pause popup
// ---------------------------------------------------------------------------
static void ShowPopup()
{
    uint64_t sGameConfig = *(uint64_t*)_addr(GAME_CONFIG_PTR);
    if (!sGameConfig) return;

    typedef void(__fastcall* ShowLoading_t)(uint64_t);
    ((ShowLoading_t)_addr(SHOW_LOADING_ADDR))(sGameConfig);
}

// ---------------------------------------------------------------------------
// Store the D3D9 device so we can force a Present when entering pause
// ---------------------------------------------------------------------------
void FrameStepper_SetDevice(LPDIRECT3DDEVICE9 device)
{
    g_pDevice = device;
    D3DDEVICE_CREATION_PARAMETERS cp;
    if (device && SUCCEEDED(device->GetCreationParameters(&cp)))
        g_hWnd = cp.hFocusWindow;
}

void FrameStepper_InvalidateDeviceObjects()
{
    if (g_pPauseTexture) {
        g_pPauseTexture->Release();
        g_pPauseTexture = nullptr;
    }
}

// ---------------------------------------------------------------------------
// Capture the current back buffer into a GPU texture so it can be drawn as a
// static background during pause (avoids flicker from D3D9 buffer swaps).
// ---------------------------------------------------------------------------
static void CaptureBackBuffer(LPDIRECT3DDEVICE9 pDevice)
{
    if (!pDevice) return;

    IDirect3DSurface9* pBackBuffer = nullptr;
    if (FAILED(pDevice->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &pBackBuffer)))
        return;

    D3DSURFACE_DESC desc;
    pBackBuffer->GetDesc(&desc);

    // Free old texture
    if (g_pPauseTexture) {
        g_pPauseTexture->Release();
        g_pPauseTexture = nullptr;
    }

    // Create a render-target texture matching the back buffer
    if (SUCCEEDED(pDevice->CreateTexture(desc.Width, desc.Height, 1,
        D3DUSAGE_RENDERTARGET, desc.Format, D3DPOOL_DEFAULT, &g_pPauseTexture, nullptr)))
    {
        IDirect3DSurface9* pTexSurface = nullptr;
        if (SUCCEEDED(g_pPauseTexture->GetSurfaceLevel(0, &pTexSurface))) {
            pDevice->StretchRect(pBackBuffer, nullptr, pTexSurface, nullptr, D3DTEXF_NONE);
            pTexSurface->Release();
        }
    }
    pBackBuffer->Release();
}

// ---------------------------------------------------------------------------
// Called from hkEndScene after the game has finished rendering the current
// frame — resolves any pending capture requests.
// ---------------------------------------------------------------------------
void FrameStepper_Capture(LPDIRECT3DDEVICE9 pDevice)
{
    if (g_captureRequested) {
        CaptureBackBuffer(pDevice);
        g_captureRequested = false;
    }
}

// Input buffer hook — hooks cChrInput__getInputBuffer (0x1401cc5d0)
// Returns the input buffer pointer from *(qword*)(RCX + 0x2030)
// ---------------------------------------------------------------------------
typedef uint64_t(__fastcall* GetInputBuf_t)(uint64_t obj);
static GetInputBuf_t oGetInputBuf = nullptr;

static uint64_t __fastcall HookedGetInputBuf(uint64_t obj)
{
    uint64_t bufPtr = oGetInputBuf(obj);

    if (!g_inputBufValid) {
        g_inputBufBase = obj;
        g_inputBufPtr  = bufPtr;
        if (bufPtr) {
            for (int i = 0; i < 10; i++)
                g_inputBuf[i] = *(uint32_t*)(bufPtr + i * 4);
            g_inputBufFrames = 10;
        }
        g_inputBufValid = true;
    }

    return bufPtr;
}

// ---------------------------------------------------------------------------
// Public: initialise hooks — call once from OnInitializeHook
// ---------------------------------------------------------------------------
void FrameStepper_InitNetplay()
{
    static bool configLoaded = false;
    if (!configLoaded) {
        LoadConfig();
        configLoaded = true;
    }
    g_opponentDisconnected = false;
    GameUI_ResetOpponentDisconnectedPopup();
    const LaunchDialogConfig& cfg = GetLaunchDialogConfig();
    HookLog("FrameStepper: launch netplay config hostEnabled=%d host=%p peer=%p\n",
            cfg.hostEnabled ? 1 : 0, (void*)cfg.enetHost, (void*)cfg.enetPeer);
    if (cfg.hostEnabled && cfg.enetHost && cfg.enetPeer && !Netplay_IsActive()) {
        // A new session is a new connection, possibly to a different player.
        // Both sides must count its battles from the same number: a room
        // player who has already played others would otherwise sit at a
        // higher generation than a newcomer, each would discard the other's
        // BattleReady, and the match would hang at the start-up barrier.
        g_battleGeneration = 1;
        Netplay_Init(cfg.enetHost, cfg.enetPeer);
    }
    if (Netplay_IsActive()) {
        TrainingBoot_NotifyNetworkConnected();
        HookLog("FrameStepper: Netplay initialized from launch config (role=%s)\n",
                Netplay_IsHost() ? "host" : "client");
        g_autoTestLaunchPending = IsAutoTestLaunchEnabled() && Netplay_IsHost();
        // A match started outside a room is logged too: nobody watches it,
        // but its games are saved as replays from that log.
        if (!Netplay_IsSpectator() && !Spectate_IsRecording()) {
            Replay_SetMatchInfo("", "", 1, 0, 0);
            Spectate_RecBegin();
        }
        Rollback_PatchNativeNetplayDeterminism();
        if (Profile_Enabled()) {
            char outputDirectory[MAX_PATH] = {};
            Rollback_GetNetplayOutputDirectory(outputDirectory,
                                               sizeof(outputDirectory));
        }
    }
}

void FrameStepper_ShowOpponentDisconnected()
{
    if (LobbyFlow_InRoomMatch()) {
        // A room match ends by returning to the room, not by ending the session.
        LobbyFlow_RequestReturnToLobby(Netplay_PeerLeftByChoice()
            ? "Your opponent left the match." : "Connection to opponent has been lost.");
        return;
    }
    Spectate_RecNoResult(Netplay_PeerLeftByChoice() ? "the opponent left the match"
                                                    : "the connection to the opponent was lost");
    g_opponentDisconnected = true;
}

void FrameStepper_EndNetplaySession()
{
    // The log spectators follow ends here (no-op for a spectator's own session).
    Spectate_RecEnd();
    // Same per-match state a full synchronized restart clears, followed by the
    // transport shutdown. The battle generation moves on so packets from the
    // finished match can never be mistaken for the next one.
    Controller_ClearDesyncDetection();
    Rollback_ClearPendingReSimulation();
    Rollback_FreeSnapshots();
    if (Netplay_IsActive())
        Netplay_ClearInputQueues();
    Controller_ResetBuffers();
    Controller_ResetFrameEpoch();
    Rollback_ResetNetplayOutputDirectory();
    GameUI_SetWaitingForOpponent(false);
    GameUI_ResetOpponentDisconnectedPopup();

    g_restartTargetFrame = -1;
    g_restartKind = RESTART_FULL_MATCH;
    g_restartButtonMode = 0;
    g_nativeRestartTransitionPending = false;
    g_trainingRestartBarrier = false;
    g_trainingRestartLeftFighting = false;
    g_restartWaitStartTick = 0;
    g_restartWaitPopupBarrier = 0;
    g_battleSynchronized = false;
    g_localReady = false;
    g_remoteReady = false;
    g_localRelease = false;
    g_remoteRelease = false;
    g_roundSeedReady = false;
    g_roundSeed = 0;
    g_localFighting = false;
    g_remoteFighting = false;
    g_desyncCheckReady = false;
    ++g_battleGeneration;
    if (g_battleGeneration == 0)
        g_battleGeneration = 1;
    ResetOpeningMemberHandshake();
    g_advertisedBattleFlags = 0;
    g_battleAdvertiseTick = 0;
    g_opponentDisconnected = false;
    isPaused = false;

    Netplay_Shutdown();
    HookLog("FrameStepper: netplay session ended (generation=%u)\n", g_battleGeneration);
}

void FrameStepper_Init()
{
    // Hook sMvc3Main::move via vtable patch
    oMove = (Move_t)(*(uintptr_t*)_addr(MOVE_VTABLE_ENTRY));
    GameplayHooks_RecordPatch((void*)_addr(MOVE_VTABLE_ENTRY), sizeof(uintptr_t));
    Patch((void*)_addr(MOVE_VTABLE_ENTRY), (uintptr_t)&HookedMove);

    // Hook SetText call site (CALL instruction override)
    Trampoline* tramp = Trampoline::MakeTrampoline(GetModuleHandleW(nullptr));
    GameplayHooks_RecordPatch((void*)_addr(HOOK_CALL_SITE), 5);
    InjectHook(_addr(HOOK_CALL_SITE), tramp->Jump(&HookedSetText), PATCH_CALL);

    // Hook cChrInput__getInputBuffer (0x1401cc5d0) to capture the input buffer pointer
    static bool inputBufHooked = false;
    if (!inputBufHooked) {
        GameplayHooks_Create((LPVOID)_addr(0x1401cc5d0), (LPVOID)&HookedGetInputBuf, (LPVOID*)&oGetInputBuf);
        GameplayHooks_QueueEnable((LPVOID)_addr(0x1401cc5d0));
        inputBufHooked = true;
    }

    // Network handles belong to the launcher until the launch selection is final.

    // Initialize rollback snapshot engine (hooks sMvc3Main__move)
    Rollback_InitHooks();
}

// All overlay consumers use one keyboard snapshot per render frame.
static BYTE g_processKeyboardState[256] = {};
static bool g_processKeyboardPressed[256] = {};
static bool g_processKeyboardStateValid = false;

void UpdateKeyboardState()
{
    g_processKeyboardStateValid = KeyboardInput_Read(g_processKeyboardState, g_processKeyboardPressed,
                                                    isPaused);
}

bool CopyKeyboardSnapshot(uint8_t (&state)[256], bool (&pressed)[256])
{
    memcpy(state, g_processKeyboardState, sizeof(state));
    memcpy(pressed, g_processKeyboardPressed, sizeof(pressed));
    return g_processKeyboardStateValid;
}

bool KeyDown(int vk)
{
    return g_processKeyboardStateValid && vk >= 0 && vk < 256 &&
        (g_processKeyboardState[vk] & 0x80) != 0;
}

static bool DebugControlsDisabledForNetplay()
{
    // A lobby test build plays both sides on one machine: its matches keep
    // the debug keys, as dual training does.
    if (LocalLobby_Enabled()) return false;
    return Netplay_IsActive() && GetLaunchOption() != LAUNCH_DUAL_TRAINING;
}

bool KeyPressed(int vk)
{
    if (!g_processKeyboardStateValid || vk < 0 || vk >= 256 ||
        !g_processKeyboardPressed[vk])
        return false;

    g_processKeyboardPressed[vk] = false;

    const bool debugKey = vk == VK_F1 || vk == VK_F5 || vk == VK_F6 ||
                          vk == VK_F7 || vk == VK_F10;
    if (debugKey && DebugControlsDisabledForNetplay())
        return false;

    return true;
}

static void UnpauseFrameStepper()
{
    isPaused = false;
    advanceFrame = false;
    if (g_pPauseTexture) {
        g_pPauseTexture->Release();
        g_pPauseTexture = nullptr;
    }
}

static void ToggleFrameStepperPause()
{
    if (isPaused)
    {
        UnpauseFrameStepper();
    }
    else if (!DebugControlsDisabledForNetplay())
    {
        isPaused = true;
        frameCounter = 0;
        ShowPopup();
        g_captureRequested = true;
    }
}

static void CloseGame()
{
    if (g_hWnd && PostMessageW(g_hWnd, WM_CLOSE, 0, 0))
        return;
    PrepareForGameExit();
    ExitProcess(0);
}

void FrameStepper_Process()
{
    if (!GameplayHooks_IsActive())
        return;
    AutoTest_Process();

    static ULONGLONG lagTestStarted = 0;
    if (lagTest && !g_isResimulating &&
        (lagTestStarted || (g_battleSynchronized && g_localFighting))) {
        if (!lagTestStarted) {
            lagTestStarted = GetTickCount64();
            HookLog("LagTest: starting automatic 15-second capture\n");
            if (!LagDiagnostics_StartCapture()) {
                HookLog("LagTest: capture could not start; closing\n");
                CloseGame();
                return;
            }
        }
        const auto status = LagDiagnostics_GetCaptureStatus();
        if (status == LagCaptureStatus::Complete || status == LagCaptureStatus::Failed ||
            status == LagCaptureStatus::OpenFailed || GetTickCount64() - lagTestStarted > 18000) {
            HookLog("LagTest: capture finished status=%u; closing\n", (unsigned)status);
            CloseGame();
            return;
        }
    }

    if (g_trainingFrameLimit > 0 && !g_trainingFrameLimitExitRequested &&
        !g_isResimulating)
    {
        typedef uint64_t(__fastcall* GetAction_t)();
        static GetAction_t getAction = (GetAction_t)_addr(0x140001A90);
        const uint64_t action = getAction();
        const bool isFighting = g_battleSynchronized && g_localFighting &&
            action && *(int32_t*)(action + 0xD8) == 5;
        const int32_t frame = Controller_GetNetFrameCount();
        if (isFighting && frame >= 0) {
            if (!g_trainingFrameCountingActive ||
                g_trainingLastGeneration != g_battleGeneration) {
                g_trainingFrameCountingActive = true;
                g_trainingLastGeneration = g_battleGeneration;
                g_trainingLastFrame = frame;
                ++g_trainingFramesElapsed;
            } else if (frame > g_trainingLastFrame) {
                g_trainingFramesElapsed += frame - g_trainingLastFrame;
                g_trainingLastFrame = frame;
            }

            if (g_trainingFramesElapsed >= g_trainingFrameLimit) {
                // End retention at the next main-tick fence, not inside rendering.
                if (!RollbackUnit_FinishCapture())
                    return;
                g_trainingFrameLimitExitRequested = true;
                HookLog("FrameStepper: training frame limit reached "
                        "(limit=%d elapsed=%d generation=%u frame=%d); closing\n",
                        g_trainingFrameLimit, g_trainingFramesElapsed,
                        g_battleGeneration, frame);
                CloseGame();
                return;
            }
        } else {
            g_trainingFrameCountingActive = false;
        }
    }

    if (AutoTest_IsActive() && Netplay_TakePeerDisconnected()) {
        HookLog("AutoTestSuite: remote peer disconnected; closing game\n");
        CloseGame();
        return;
    }

    if (Netplay_GetInboundAutoTestComplete()) {
        HookLog("AutoTestSuite: remote command-line suite complete; closing game\n");
        CloseGame();
        return;
    }

    if (g_autoTestExitTick && GetTickCount() - g_autoTestExitTick < 0x80000000u) {
        HookLog("AutoTestSuite: completion delivered; closing host game\n");
        g_autoTestExitTick = 0;
        CloseGame();
        return;
    }

    if (g_autoTestLaunchRunning && !AutoTest_GetSuiteStatus().active) {
        g_autoTestLaunchRunning = false;
        Netplay_SendAutoTestComplete();
        g_autoTestExitTick = GetTickCount() + 500;
        HookLog("AutoTestSuite: command-line suite complete; notifying client before exit\n");
    }

    if (g_autoTestLaunchPending && g_battleSynchronized &&
        Netplay_IsActive() && Netplay_IsHost()) {
        typedef uint64_t(__fastcall* GetAction_t)();
        static GetAction_t getAction = (GetAction_t)_addr(0x140001A90);
        uint64_t action = getAction();
        if (action && *(int32_t*)(action + 0xD8) == 5 &&
            AutoTest_StartSuite(0, false)) {
            g_autoTestLaunchPending = false;
            g_autoTestLaunchRunning = true;
            HookLog("AutoTestSuite: command-line suite started after synchronized training readiness\n");
        }
    }
    if (KeyPressed(VK_F10))
    {
        const int32_t frame = Controller_GetNetFrameCount();
#if ROLLBACK_SNAPDUMP_ENABLED
        SYSTEMTIME time = {};
        GetLocalTime(&time);
        char timestamp[16] = {};
        snprintf(timestamp, sizeof(timestamp), "%04u%02u%02u_%02u%02u%02u",
                 time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute,
                 time.wSecond);
        if (SnapDump_WritesEnabled()) {
            const bool wroteSnapDump = SnapDump_WriteManualHistory(frame, timestamp);
            if (Netplay_IsActive())
                Netplay_SendSnapDump(frame, timestamp);
            if (wroteSnapDump) {
                HookLog("FrameStepper: F10 wrote snapdump through frame %d%s\n",
                        frame, Netplay_IsActive() ? " on both peers" : "");
            }
        } else {
            HookLog("FrameStepper: F10 snapdump skipped; enable it in Timestone.ini\n");
        }
#endif
    }

    int32_t remoteDumpFrame = -1;
    char remoteDumpTimestamp[16] = {};
    while (Netplay_GetInboundSnapDump(remoteDumpFrame, remoteDumpTimestamp,
                                      sizeof(remoteDumpTimestamp)))
    {
#if ROLLBACK_SNAPDUMP_ENABLED
        if (SnapDump_WritesEnabled() && SnapDump_WriteManualHistory(
                remoteDumpFrame, remoteDumpTimestamp)) {
            HookLog("FrameStepper: remote F10 wrote snapdump through frame %d\n",
                    remoteDumpFrame);
        }
#endif
    }

    if (IsPastIntroStep() && Hotkey_Pressed(Hotkey::RestartMatch)) {
        // The desync screen's restart stays: it is the way out of a desync.
        const bool desyncWait = isPaused && g_desyncDetected;
        if ((desyncWait || FrameStepper_MidMatchChangesAllowed()) &&
            RequestMatchRestart() && desyncWait) {
            g_desyncDetected = false;
            g_desyncSeen = true;
            UnpauseFrameStepper();
            HookLog("FrameStepper: the restart key applied immediate restart from desync wait screen\n");
        }
    }

    int32_t remoteRestartFrame = -1;
    uint32_t remoteRestartSeed = 0;
    uint32_t remoteRestartKind = RESTART_FULL_MATCH;
    int32_t remoteRestartButton = 0;
    if (IsPastIntroStep()) {
        while (Netplay_GetInboundRestartMatch(remoteRestartFrame, remoteRestartSeed,
                                               remoteRestartKind, remoteRestartButton)) {
            if (!RemoteRestartAllowed(remoteRestartKind)) {
                HookLog("FrameStepper: ignored the other player's restart kind=%u target=%d; "
                        "the match does not allow it now\n",
                        remoteRestartKind, remoteRestartFrame);
                continue;
            }
            AutoTest_PrepareForRestart();
            // Keep a delayed desync snapdump alive until the synchronized restart
            // actually executes. Clearing here cancels the client's capture as
            // soon as it receives the host's restart packet; execution clears the
            // same state at the target frame below.
            Rollback_ClearPendingReSimulation();
            g_restartTargetFrame = remoteRestartFrame;
            g_restartRoundSeed = remoteRestartSeed;
            g_restartKind = remoteRestartKind;
            g_restartButtonMode = remoteRestartButton;
            if (g_desyncDetected || g_desyncSeen)
            {
                g_desyncDetected = false;
                g_desyncSeen = true;
                UnpauseFrameStepper();
            }
            HookLog("FrameStepper: received restart kind=%u target=%d seed=0x%08X\n",
                    remoteRestartKind, remoteRestartFrame, remoteRestartSeed);
        }
    }
    // Netplay settings hotkeys. These work regardless of training mode so both
    // sides can adjust them mid-match. A spectator has no settings to adjust.
    if (Spectate_IsViewing())
    {
        // The stats key is the HUD's for players; watching, it steps the overlay down.
        if (Hotkey_Pressed(Hotkey::NetStats))
            LobbyFlow_CycleSpectatorOverlay();
    }
    if (Netplay_IsActive() && !Spectate_IsViewing())
    {
        // Shows or hides the set score of a room match.
        if (Hotkey_Pressed(Hotkey::ScoreDisplay) && LobbyFlow_InRoomMatch())
            LobbyFlow_SetScoreDisplay(!LobbyFlow_GetScoreDisplay());
        // (On the character select this is the pause menu's key.)
        if (Hotkey_Pressed(Hotkey::NetStats) && !LobbyFlow_PlayerInCharSelect())
        {
            g_statusHudMode = (g_statusHudMode + 2) % 3;
            SaveStatusHudMode();
        }
        const bool settingsHotkeysEnabled = g_hWnd &&
            GetForegroundWindow() == g_hWnd && !IsIconic(g_hWnd);
        if (Hotkey_Pressed(Hotkey::DelayDown) && settingsHotkeysEnabled)
        {
            AdjustNetplayDelay(-1);
        }
        if (Hotkey_Pressed(Hotkey::DelayUp) && settingsHotkeysEnabled)
        {
            AdjustNetplayDelay(1);
        }
    }
    // Apply remote desync-screen actions on the game thread. These actions do
    // not send a response, preventing trigger/unpause packets from bouncing.
    DesyncPacket desyncPacket;
    while (Netplay_GetInboundDesync(desyncPacket))
    {
        // Discard stale alerts from the previous generation while the restart
        // barrier is rebuilding the shared frame and RNG epochs.
        // Autotest queues that restart immediately after a mismatch; keep the
        // trigger so the client can write its snapdump before the reset.
        const bool autoTestTrigger = desyncPacket.action == DESYNC_TRIGGER &&
                                     AutoTest_IsActive();
        if (Netplay_IsActive() &&
            (!FrameStepper_IsBattleSynchronized() ||
             (FrameStepper_IsMatchRestartPending() && !autoTestTrigger) ||
             desyncPacket.battle_generation != g_battleGeneration))
            continue;

        if (desyncPacket.action == DESYNC_TRIGGER)
        {
            g_desyncDetected = true;
            g_desyncSeen = false;
            g_desyncFrame = desyncPacket.frame;
            g_desyncLocalCS = desyncPacket.remoteChecksum;
            g_desyncRemoteCS = desyncPacket.localChecksum;
            Rollback_NotifyDesyncTriggered(desyncPacket.frame);
        }
        else if (desyncPacket.action == DESYNC_UNPAUSE)
        {
            g_desyncDetected = false;
            g_desyncSeen = true;
            UnpauseFrameStepper();
        }
    }

    const int32_t desyncProcessFrame = Controller_GetNetFrameCount();
    if (lagTest && g_desyncDetected) {
        HookLog("LagTest: desync at frame %d; skipping dump/pause for performance capture only\n",
                g_desyncFrame);
        Rollback_ClearPendingDesyncCapture();
        g_desyncDetected = false;
        g_desyncSeen = true;
    }
    // A synchronized autotest restart clears the UI desync flag when its
    // packet arrives, but the delayed capture must continue through trigger+15.
    const bool desyncCapturePending =
        Rollback_ProcessDesyncDelay(desyncProcessFrame);

    // --- Desync auto-pause (works in any mode). ---
    // The unpause key always performs the complete frame-stepper unpause action. If a desync
    // alert exists, it also dismisses and synchronizes that alert.
    bool desyncActive = g_desyncDetected || g_desyncSeen;
    const bool pPressed = Hotkey_Pressed(Hotkey::Unpause);
    if (pPressed)
    {
        UnpauseFrameStepper();
        if (desyncActive)
        {
            g_desyncDetected = false;
            g_desyncSeen = true;
            if (Netplay_IsActive())
                Netplay_SendDesyncUnpause();
        }
    }
    if (desyncActive)
    {
        if (!pPressed && g_desyncDetected && !desyncCapturePending &&
            !AutoTest_IsActive() && !g_disableDesyncPause)
        {
            isPaused = true;
        }
    }
    // A lobby test build's room match has them whatever mode it runs in.
    if (!IsTrainingMode() && !(LocalLobby_Enabled() && LobbyFlow_InRoomMatch()))
    {
        // The character graph can disappear briefly while the native pause
        // popup initializes. Do not interpret that transient as an unpause;
        // P remains available globally to leave a paused state.
        return;
    }
    // Toggle pause
    if (KeyPressed(KEY_PAUSE))
        ToggleFrameStepperPause();

    // Advance one frame while paused
    if (isPaused && KeyPressed(KEY_ADVANCE))
    {
        advanceFrame = true;
        g_captureRequested = true; // snapshot the advanced frame
    }

    // --- Rollback save/restore test keys (F5 / F6 / F7) ---
    {
        // Read the game's absolute frame counter from sReplay+0x54
        static int32_t lastSaveFrame = 0;
        auto sReplay = *(uint64_t*)_addr(0x140d4d9d8);
        int32_t curFrame = sReplay ? *(int32_t*)(sReplay + 0x54) : 0;

        if (KeyPressed(VK_F5)) {
            Rollback_SaveSnapshot(curFrame);
            lastSaveFrame = curFrame;
            HookLog("Rollback: saved snapshot at game frame %d\n", curFrame);
        }
        if (KeyPressed(VK_F6)) {
            g_restoreRequestedFrame = lastSaveFrame;
            HookLog("Rollback: requesting restore to frame %d (deferred to frame boundary)\n", lastSaveFrame);
        }
        if (KeyPressed(VK_F7)) {
            g_f7State = 1;
            g_f7StartFrame = curFrame;
            g_f7Remaining = 8;
            HookLog("F7: recording start at frame %d — save → 8 frames → restore+resim\n", curFrame);
        }
    }
}

// ---------------------------------------------------------------------------
// Public: draw pause indicator overlay — call from hkEndScene (after ImGui::NewFrame)
// ---------------------------------------------------------------------------
static bool IsReadableMemory(uint64_t address, size_t size)
{
    MEMORY_BASIC_INFORMATION info = {};
    if (!address || !VirtualQuery((void*)address, &info, sizeof(info)) ||
        info.State != MEM_COMMIT || (info.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
        return false;
    }
    uint64_t regionEnd = (uint64_t)info.BaseAddress + info.RegionSize;
    return address <= regionEnd && size <= regionEnd - address;
}

static void DrawAllocatorMemory()
{
    static bool expanded = false;
    ImVec2 displaySize = ImGui::GetIO().DisplaySize;
    float height = displaySize.y - 24.0f;
    if (height > 460.0f) height = 460.0f;
    if (height < 220.0f) height = 220.0f;
    float windowHeight = expanded ? height : 135.0f;

    ImGui::SetNextWindowPos(ImVec2(displaySize.x - 12.0f, 12.0f),
                            ImGuiCond_Always, ImVec2(1.0f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(360.0f, windowHeight), ImGuiCond_Always);
    ImGui::PushStyleColor(ImGuiCol_WindowBg,
                          ImVec4(0.0f, 0.0f, 0.0f, 0.90f));
    ImGui::Begin("##FrameStepperAllocators", nullptr,
        ImGuiWindowFlags_NoTitleBar |
        ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoSavedSettings);

    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f),
                       "MT ALLOCATOR MEMORY");
    ImGui::SameLine();
    if (ImGui::SmallButton(expanded ? "Collapse" : "Expand"))
        expanded = !expanded;
    ImGui::Separator();

    uint64_t totalUsed = 0;
    uint64_t totalPeak = 0;
    uint64_t totalCapacity = 0;
    uint32_t activeCount = 0;
    bool unitMemoryFull = false;
    uint64_t* allocatorTable =
        (uint64_t*)_addr(MEMORY_ALLOCATOR_TABLE);

    if (ImGui::BeginTable("##AllocatorMemoryTable", 3,
            ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
            ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit,
            ImVec2(0.0f, expanded ? height - 92.0f : 58.0f))) {
        ImGui::TableSetupColumn("#");
        ImGui::TableSetupColumn("Name");
        ImGui::TableSetupColumn("Used / Peak / Capacity / Free (MB)");
        ImGui::TableHeadersRow();

        for (uint32_t slot = 0; slot < MEMORY_ALLOCATOR_COUNT; ++slot) {
            uint64_t allocator = allocatorTable[slot];
            if (!IsReadableMemory(allocator, 0x60)) continue;

            uint64_t used = *(uint64_t*)(allocator + 0x08);
            uint64_t peak = *(uint64_t*)(allocator + 0x10);
            uint64_t capacity = *(uint64_t*)(allocator + 0x18);
            uint64_t freeBytes = capacity > used ? capacity - used : 0;
            const char* name = (const char*)(allocator + 0x21);

            totalUsed += used;
            totalPeak += peak;
            totalCapacity += capacity;
            ++activeCount;
            if (slot == EFFECT_ALLOCATOR_SLOT)
                unitMemoryFull = capacity && freeBytes < 0x40000;
            if (!expanded && slot != EFFECT_ALLOCATOR_SLOT) continue;

            ImGui::TableNextRow();
            if (slot == EFFECT_ALLOCATOR_SLOT) {
                ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0,
                    IM_COL32(105, 45, 145, 210));
            }
            ImGui::TableSetColumnIndex(0);
            ImGui::Text("%u", slot);
            ImGui::TableSetColumnIndex(1);
            ImGui::Text("%.*s", 15, name);
            ImGui::TableSetColumnIndex(2);
            if (capacity && freeBytes < 0x40000) {
                ImGui::TextColored(ImVec4(1.0f, 0.25f, 0.2f, 1.0f),
                    "%.1f / %.1f / %.1f / %.1f",
                    (double)used / (1024.0 * 1024.0),
                    (double)peak / (1024.0 * 1024.0),
                    (double)capacity / (1024.0 * 1024.0),
                    (double)freeBytes / (1024.0 * 1024.0));
            } else {
                ImGui::Text("%.1f / %.1f / %.1f / %.1f",
                    (double)used / (1024.0 * 1024.0),
                    (double)peak / (1024.0 * 1024.0),
                    (double)capacity / (1024.0 * 1024.0),
                    (double)freeBytes / (1024.0 * 1024.0));
            }
        }
        ImGui::EndTable();
    }

    uint64_t totalFree = totalCapacity > totalUsed
        ? totalCapacity - totalUsed : 0;
    constexpr double MIB = 1024.0 * 1024.0;
    if (expanded) {
        ImGui::Text("Active: %u  Used %.2f MB  Peak %.2f MB",
            activeCount, (double)totalUsed / MIB, (double)totalPeak / MIB);
        ImGui::Text("Capacity %.2f MB  Free %.2f MB",
            (double)totalCapacity / MIB, (double)totalFree / MIB);
        //ImGui::TextDisabled(
            //"Free is aggregate; fragmentation can still fail allocations.");
    }
    if (unitMemoryFull) {
        ImGui::TextColored(ImVec4(1.0f, 0.2f, 0.2f, 1.0f),
                           "Unit memory is full!!");
    }

    ImGui::End();
    ImGui::PopStyleColor();
}

float FrameStepper_GetStatusHudBottom()
{
    return g_statusHudBottom;
}

void FrameStepper_Draw()
{
    g_statusHudBottom = 0.0f;
    if (!GameplayHooks_IsActive())
        return;
    const int statusHudMode = EscMenuImGui_IsOpen() ? 2 : g_statusHudMode;
    GameUI_DrawOpponentDisconnectedFallback(g_opponentDisconnected);

    if (!IsTrainingMode())
        return;

    // --- Render the captured static frame as background when paused ---
    // This eliminates the D3D9 double/triple-buffer flicker by ensuring
    // every Present shows the same frozen game image behind the overlays.
    if (isPaused && g_pPauseTexture)
    {
        ImDrawList* bgDrawList = ImGui::GetBackgroundDrawList();
        if (bgDrawList)
        {
            bgDrawList->AddImage(
                (ImTextureID)g_pPauseTexture,
                ImVec2(0.0f, 0.0f),
                ImGui::GetIO().DisplaySize
            );
        }
    }

    // --- Netplay status and optional P1/P2 input window (top-left) ---
    constexpr float lossWarningPercent = 2.5f;
    constexpr int32_t jitterWarningMs = 80;
    const ImVec4 warningColor(1.0f, 0.2f, 0.2f, 1.0f);
    const float lossPercent = Netplay_GetPacketLoss();
    const float remoteLossPercent = Netplay_GetRemotePacketLoss();
    const bool lossWarning = lossPercent >= lossWarningPercent ||
        remoteLossPercent >= lossWarningPercent;
    char localLoss[24], remoteLoss[24], lossText[56];
    if (lossPercent >= 0.0f)
        snprintf(localLoss, sizeof(localLoss), "%.1f%%", lossPercent);
    else
        snprintf(localLoss, sizeof(localLoss), "N/A");
    if (remoteLossPercent >= 0.0f)
        snprintf(remoteLoss, sizeof(remoteLoss), "%.1f%%", remoteLossPercent);
    else
        snprintf(remoteLoss, sizeof(remoteLoss), "N/A");
    snprintf(lossText, sizeof(lossText), "%s / %s", localLoss, remoteLoss);
    ImVec2 warningPos(12.0f, 12.0f);
    if (Netplay_IsActive() && Controller_GetNetFrameCount() >= 0 &&
        statusHudMode != 0 && !Spectate_IsViewing())
    {
        // sReplay advances during oMove, but processFrameInput records under the
        // frame value from the start of that tick. Display the input that made
        // the currently rendered frame, not the device state for the next tick.
        const int32_t currentFrame = Controller_GetNetFrameCount();
        int32_t frame = currentFrame - 1;
        uint32_t p1 = Controller_GetExpectedInput(0, frame);
        uint32_t p2 = Controller_GetExpectedInput(1, frame);

        char btns1[128], btns2[128];
        AppendButtons(btns1, sizeof(btns1), p1);
        AppendButtons(btns2, sizeof(btns2), p2);

        ImGui::SetNextWindowPos(ImVec2(12.0f, 12.0f), ImGuiCond_Always);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.55f));
        ImGui::Begin("##FrameStepperPad", nullptr,
            ImGuiWindowFlags_NoTitleBar |
            ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoScrollbar |
            ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_AlwaysAutoResize);

        // Netplay status (always visible when netplay is active, shown at the top)
        if (Netplay_IsActive()) {
            ImVec4 color = Netplay_IsHost()
                ? ImVec4(1.0f, 0.9f, 0.1f, 1.0f)   // yellow for host
                : ImVec4(0.3f, 0.7f, 1.0f, 1.0f);   // blue for client
            int32_t curDelay = Controller_GetDelayFrames();
            // Not the window (fixed): how deep the rollbacks of the last
            // second were on average.
            const float curRollback = Controller_GetAverageRollbackFrames();
            const int32_t jitterMs = Netplay_GetJitter();
            if (statusHudMode == 1) {
                ImGui::TextColored(color, "Ping %u", Netplay_GetAverageRTT());
                ImGui::TextColored(color, "FPS %.0f", GetGameUpdatesPerSecond(currentFrame));
                ImGui::TextColored(color, "%dD %.0fR", curDelay, curRollback);
                const ImVec2 pos = ImGui::GetWindowPos();
                warningPos = ImVec2(pos.x, pos.y + ImGui::GetWindowSize().y + 4.0f);
            } else {
                // How the match reaches the other player, which is what the
                // figures below depend on (Steam can change it mid-match).
                const char* role = SteamTransport_IsRelayed() ? "RELAY" : "DIRECT";
                char roleLabel[32];
                snprintf(roleLabel, sizeof(roleLabel), "--%s--", role);
                static float roleLabelCenterX = -1.0f;
                if (roleLabelCenterX < 0.0f)
                    roleLabelCenterX = ImGui::GetCursorPosX() + 75.f;
                ImGui::SetCursorPosX(roleLabelCenterX - ImGui::CalcTextSize(roleLabel).x * 0.5f);
                ImGui::TextColored(color, "%s", roleLabel);
                ImGui::TextColored(color, "Ping: %ums", Netplay_GetRTT());
                ImGui::TextColored(color, "FPS: %.1f",
                                   GetGameUpdatesPerSecond(currentFrame));
                ImGui::TextColored(lossWarning ? warningColor : color,
                                   "Loss: %s", lossText);
                if (jitterMs >= 0)
                    ImGui::TextColored(jitterMs > jitterWarningMs ? warningColor : color,
                                       "Jitter: %dms", jitterMs);
                else
                    ImGui::TextColored(color, "Jitter: N/A");
                if(GetLaunchOption() == LAUNCH_DUAL_TRAINING)
                    ImGui::TextColored(color, "Frame: %d", currentFrame);
                ImGui::TextColored(color, "Delay: %d  Rollback: %.0f", curDelay, curRollback);

                if (FrameStepper_MidMatchChangesAllowed()) {
                const ImGuiStyle& style = ImGui::GetStyle();
                const float controlsWidth = ImGui::CalcTextSize("D-").x +
                    ImGui::CalcTextSize("D+").x + style.FramePadding.x * 4.0f +
                    style.ItemSpacing.x;
                const float controlsOffset = (ImGui::GetContentRegionAvail().x - controlsWidth) * 0.5f;
                if (controlsOffset > 0.0f)
                    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + controlsOffset);
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0, 0, 0, 0));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0, 0, 0, 0));
                ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.26f, 0.59f, 0.98f, 1.0f));
                ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
                const bool delayPending = Controller_IsDelayChangePending();
                if (delayPending) ImGui::BeginDisabled();
                if (ImGui::SmallButton("D-"))
                {
                    AdjustNetplayDelay(-1);
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("D+"))
                {
                    AdjustNetplayDelay(1);
                }
                if (delayPending) ImGui::EndDisabled();

                ImGui::PopStyleVar();
                ImGui::PopStyleColor(4);
                }
            }
        }

        if (statusHudMode == 2 && GetLaunchOption() == LAUNCH_DUAL_TRAINING) {
            ImGui::TextColored(ImVec4(0.4f, 0.8f, 1.0f, 1.0f), "P1: [%s]  0x%08X", DecodeDirection(p1), p1);
            if (btns1[0])
                ImGui::SameLine(), ImGui::TextColored(ImVec4(0.7f, 0.9f, 1.0f, 1.0f), "%s", btns1);

            ImGui::TextColored(ImVec4(0.4f, 1.0f, 0.6f, 1.0f), "P2: [%s]  0x%08X", DecodeDirection(p2), p2);
            if (btns2[0])
                ImGui::SameLine(), ImGui::TextColored(ImVec4(0.7f, 1.0f, 0.8f, 1.0f), "%s", btns2);
        }

        // Auto-resize uses last frame's size; include this frame's expanded content too.
        g_statusHudBottom = std::max(ImGui::GetWindowPos().y + ImGui::GetWindowSize().y,
            ImGui::GetCursorScreenPos().y + ImGui::GetStyle().WindowPadding.y);
        ImGui::PopStyleColor();
        ImGui::End();
    }

    if (Netplay_IsActive() && Controller_GetNetFrameCount() >= 0 &&
        statusHudMode != 2 && !Spectate_IsViewing()) {
        const int32_t jitterMs = Netplay_GetJitter();
        if (lossWarning || jitterMs > jitterWarningMs) {
            char warning[96];
            if (lossWarning && jitterMs > jitterWarningMs)
                snprintf(warning, sizeof(warning), "%s in / %s out packet loss, %dms jitter",
                         localLoss, remoteLoss, jitterMs);
            else if (lossWarning)
                snprintf(warning, sizeof(warning), "%s in / %s out packet loss",
                         localLoss, remoteLoss);
            else
                snprintf(warning, sizeof(warning), "%dms jitter", jitterMs);
            ImGui::GetForegroundDrawList()->AddText(warningPos,
                ImGui::ColorConvertFloat4ToU32(warningColor), warning);
        }
    }

    // The two players' character files differ: said for the game's first seconds.
    CharData_Draw();

    // --- Desync detected overlay (visible in all modes) ---
    if (g_desyncDetected || g_desyncSeen)
    {
        ImGui::SetNextWindowPos(ImVec2(ImGui::GetIO().DisplaySize.x * 0.5f,
                                       ImGui::GetIO().DisplaySize.y * 0.18f),
                                ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.15f, 0.0f, 0.0f, 0.92f));
        ImGui::Begin("##DesyncOverlay", nullptr,
            ImGuiWindowFlags_NoTitleBar |
            ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoScrollbar |
            ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_AlwaysAutoResize |
            ImGuiWindowFlags_NoInputs);

        ImGui::PushStyleColor(ImGuiCol_Text,
            g_desyncDetected ? ImVec4(1.0f, 0.1f, 0.1f, 1.0f)
                             : ImVec4(0.8f, 0.5f, 0.1f, 1.0f));
        ImGui::SetWindowFontScale(2.5f);
        ImGui::Text("DESYNC DETECTED");
        ImGui::SetWindowFontScale(1.0f);
        ImGui::PopStyleColor();

        ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.6f, 1.0f),
            "Frame %d: local 0x%08X  remote 0x%08X",
            g_desyncFrame, g_desyncLocalCS, g_desyncRemoteCS);
        if (g_desyncDetected && AutoTest_IsActive()) {
            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.4f, 1.0f),
                "Autotest continuing without pause");
        } else if (g_desyncDetected) {
            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.4f, 1.0f),
                "Press %s to unpause or %s for match restart",
                Hotkey_Name(Hotkey::Unpause).text, Hotkey_Name(Hotkey::RestartMatch).text);
        } else {
            ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f),
                ":(");
        }

        ImGui::End();
        ImGui::PopStyleColor();
    }

    // --- Pause-only content: shown below the pad window when paused ---
    if (!isPaused)
        return;

    ImGui::SetNextWindowPos(ImVec2(12.0f, 80.0f), ImGuiCond_Always);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.85f));
    ImGui::Begin("##FrameStepperPause", nullptr,
        ImGuiWindowFlags_NoTitleBar |
        ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoInputs |
        ImGuiWindowFlags_AlwaysAutoResize);

    // Draw pause bars in the dummy space, then text after
    const float sz = ImGui::GetTextLineHeight();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    dl->AddRectFilled(ImVec2(pos.x + 2.0f, pos.y + 3.0f), ImVec2(pos.x + sz * 0.32f, pos.y + sz - 3.0f),
        IM_COL32(220, 50, 50, 220), 2.0f);
    dl->AddRectFilled(ImVec2(pos.x + sz * 0.38f + 2.0f, pos.y + 3.0f), ImVec2(pos.x + sz * 0.68f + 2.0f, pos.y + sz - 3.0f),
        IM_COL32(220, 50, 50, 220), 2.0f);

    ImGui::Dummy(ImVec2(sz + 6.0f, sz));
    ImGui::SameLine();
    ImGui::TextColored(ImVec4(1.0f, 0.3f, 0.3f, 1.0f), "PAUSED  %d", frameCounter);


    ImGui::PopStyleColor();
    ImGui::End();
    DrawAllocatorMemory();
}

void FrameStepper_DrawAutoTest()
{
    if (!GameplayHooks_IsActive()) {
        ImGui::TextUnformatted("Rollback tools are disabled for Normal Launch.");
        return;
    }
    static int scriptIndex = 0;
    static int playerIndex = 0;
    static bool facingLeft = false;

    const bool pauseDisabled = !isPaused && DebugControlsDisabledForNetplay();
    if (pauseDisabled) ImGui::BeginDisabled();
    if (ImGui::SmallButton(isPaused ? "Unpause (F2)" : "Pause (F2)"))
        ToggleFrameStepperPause();
    if (pauseDisabled) ImGui::EndDisabled();

    if (ImGui::BeginCombo("Move", AutoTest_GetScriptName(scriptIndex))) {
        for (int i = 0; i < AutoTest_GetScriptCount(); ++i) {
            bool selected = i == scriptIndex;
            if (ImGui::Selectable(AutoTest_GetScriptName(i), selected))
                scriptIndex = i;
            if (selected) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    ImGui::RadioButton("P1", &playerIndex, 0);
    ImGui::SameLine();
    ImGui::RadioButton("P2", &playerIndex, 1);
    ImGui::Checkbox("Facing left", &facingLeft);

    AutoTestStatus status = AutoTest_GetStatus();
    AutoTestSuiteStatus suite = AutoTest_GetSuiteStatus();
    if (!suite.active) {
        if (ImGui::SmallButton("Run all commands"))
            AutoTest_StartSuite(playerIndex, facingLeft);
        ImGui::SameLine();
        if (ImGui::SmallButton("Run all variants"))
            AutoTest_StartVariantSuite(playerIndex, facingLeft);
    } else {
        if (ImGui::SmallButton("Stop suite"))
            AutoTest_Stop();
        ImGui::Text("Suite: %d/%d  passed=%d failed=%d",
                    suite.currentCommand + 1, suite.commandCount,
                    suite.passedCount, suite.failedCount);
        ImGui::Text("Current: %s [M%d L%d]",
                    suite.currentName, suite.currentMatcher, suite.currentLine);
        ImGui::Text("Phase: %s",
                    suite.waitingForReset ? "resetting through sAction step 12" :
                    suite.waitingForCompletion ? "waiting for idle" : "running");
        if (suite.waitingForCompletion) {
            ImGui::Text("Quiet: %d/%d  point chars idle=%s (%08X/%08X) shots=%d cutin=%s damage=%s",
                        suite.quietFrames, suite.requiredQuietFrames,
                        suite.charactersStable ? "yes" : "no",
                        suite.attackerAction, suite.defenderAction,
                        suite.shotCount,
                        suite.cutinClear ? "clear" : "active",
                        suite.dealtDamage ? "yes" : "no");
        }
        if (suite.lastResult[0])
            ImGui::TextWrapped("Last: %s", suite.lastResult);
    }

    if (!status.active) {
        if (ImGui::SmallButton("Run move"))
            AutoTest_Start(scriptIndex, playerIndex, facingLeft);
    } else if (ImGui::SmallButton("Stop move")) {
        AutoTest_Stop();
    }

    status = AutoTest_GetStatus();
    ImGui::Text("Input playback: %s  frame: %d  input: %08X",
                status.active ? "running" : "idle",
                status.scriptFrame, status.currentInput);
    if (status.lastSuccessFrame >= 0) {
        ImGui::Text("Success: f%d cmd%d line%d", status.lastSuccessFrame,
                    status.lastSuccessMatcher, status.lastSuccessLine);
        ImGui::Text("list=%d anm=%d action=%08X",
                    status.lastSuccessListId,
                    status.lastSuccessAnimation,
                    status.lastAction);
    }

    if (!ImGui::TreeNode("Runtime commands"))
        return;

    static int commandPlayer = 0;
    static int commandMatcher = -1;
    static bool activeOnly = false;
    static AutoTestRuntimeCommand commands[AUTOTEST_MAX_RUNTIME_COMMANDS];

    int commandCount = AutoTest_GetRuntimeCommands(
        commands, AUTOTEST_MAX_RUNTIME_COMMANDS);

    ImGui::RadioButton("Commands P1", &commandPlayer, 0);
    ImGui::SameLine();
    ImGui::RadioButton("Commands P2", &commandPlayer, 1);
    ImGui::RadioButton("Both matchers", &commandMatcher, -1);
    ImGui::SameLine();
    ImGui::RadioButton("Matcher 0", &commandMatcher, 0);
    ImGui::SameLine();
    ImGui::RadioButton("Matcher 1", &commandMatcher, 1);
    ImGui::Checkbox("Active progress only", &activeOnly);

    const char* executionError = AutoTest_GetRuntimeExecutionError();
    if (executionError[0])
        ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f),
                           "%s", executionError);

    int visibleCount = 0;
    for (int i = 0; i < commandCount; ++i) {
        const AutoTestRuntimeCommand& command = commands[i];
        if (command.playerIndex != commandPlayer ||
            (commandMatcher >= 0 && command.matcherIndex != commandMatcher) ||
            (activeOnly && command.cmdStep == 0 && command.time == 0.0f &&
             command.chargeTime == 0.0f && command.padBuf == 0 &&
             command.failTime == 0.0f))
            continue;

        ++visibleCount;
        ImGui::PushID(i);
        if (status.active) ImGui::BeginDisabled();
        if (ImGui::SmallButton("Run"))
            AutoTest_StartRuntimeCommand(commandPlayer, command.matcherIndex,
                                          command.lineIndex, facingLeft,
                                          command.commandListVariantToken);
        if (status.active) ImGui::EndDisabled();
        ImGui::SameLine();
        bool open = ImGui::TreeNodeEx(
            "command", ImGuiTreeNodeFlags_SpanAvailWidth,
            "%s%s%s  [M%d L%d/%d]  step=%d/%d  time=%.3f  charge=%.3f  "
            "pad=%08X  fail=%.3f",
            command.commandListName[0] ? command.commandListName : command.name,
            command.commandListName[0] ? "  |  " : "",
            command.commandListName[0] ? command.name : "",
            command.matcherIndex, command.lineIndex,
            command.lineCount, command.cmdStep, command.commandStepCount,
            command.time, command.chargeTime, command.padBuf, command.failTime);
        if (open) {
            ImGui::Text("command-list name: %s",
                        command.commandListName[0]
                            ? command.commandListName : "<not resolved>");
            ImGui::Text("text resource: %s  records=%d",
                        command.commandListPath[0]
                            ? command.commandListPath : "<not requested>",
                        command.commandListTextCount);
            ImGui::Text("lineFlags=%08X commandState=%d commandFlags=%08X",
                        command.lineFlags, command.commandState,
                        command.commandFlags);
            ImGui::Text("character=%p matcher=%p resource=%p",
                        (void*)command.character, (void*)command.matcher,
                        (void*)command.resource);
            ImGui::Text("cached success: list=%d anm=%d throw=%d "
                        "tdown=%d delay=%.3f work=%d",
                        command.successListId, command.successAnimation,
                        command.successThrow, command.successTdown,
                        command.successDelay, command.successWork);
            ImGui::Separator();
            ImGui::Text("Matcher restrictions");
            ImGui::Text("life %.3f..%.3f  gauge %.3f..%.3f  height %.3f..%.3f",
                        command.lifeRateMin, command.lifeRateMax,
                        command.gaugeRateMin, command.gaugeRateMax,
                        command.heightMin, command.heightMax);
            ImGui::Text("status req=%d forbid=%d  ability req=%d forbid=%d",
                        command.statusRequired, command.statusForbidden,
                        command.abilityRequired, command.abilityForbidden);
            ImGui::Text("jump=%d airSpecial=%d limitFlags=%08X",
                        command.jumpCount, command.airSpecialCount,
                        command.limitFlags);
            ImGui::Text("chr req=%08X forbid=%08X  anm req=%08X forbid=%08X",
                        command.characterFlagsRequired,
                        command.characterFlagsForbidden,
                        command.animationFlagsRequired,
                        command.animationFlagsForbidden);
            ImGui::Text("prg req=%08X forbid=%08X",
                        command.programFlagsRequired,
                        command.programFlagsForbidden);
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    ImGui::TextDisabled("%d visible / %d captured", visibleCount, commandCount);
    if (commandCount == AUTOTEST_MAX_RUNTIME_COMMANDS)
        ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.2f, 1.0f),
                           "Command capture truncated");
    ImGui::TreePop();
}
