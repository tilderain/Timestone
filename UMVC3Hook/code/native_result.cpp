// The game's result screen menu for a room match: see native_result.h and the
// result screen sections of doc/native_character_select.md.
#include "../pch.h"
#include "native_result.h"

#include "mk10utils.h"
#include "../kiero/minhook/include/MinHook.h"

#include <Windows.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>

extern void HookLog(const char* fmt, ...);
// The intro / outro skip's press, from confirmed frames of the input timeline
// (controller.cpp): the same on both players' machines and a spectator's.
extern "C" bool Controller_TimelineSkipPressed();
extern "C" void Controller_CaptureSkipInput();
extern "C" bool Pad_SlotIsXInputTwin(uint64_t pad, uint32_t slot);

namespace resultmenu {
namespace {

// ---------------------------------------------------------------------------
// Native addresses
// ---------------------------------------------------------------------------
// uBtResult: the result screen. A phase machine; each way out of the screen
// is a small function of its own that ends by killing the unit.
constexpr uintptr_t RESULT_MOVE = 0x1402FC790;          // (this, ...)
constexpr uintptr_t RESULT_PHASE_REMATCH = 0x1402FAA20; // phase 8
constexpr uintptr_t RESULT_PHASE_TITLE_9 = 0x1402FAD00; // phase 9, title with boot state 1
constexpr uintptr_t RESULT_PHASE_CHARSEL = 0x1402FA9D0; // phase 10
constexpr uintptr_t RESULT_PHASE_TITLE_D = 0x1402FB070; // phase 0xD, versus "main menu"
constexpr uintptr_t RESULT_PHASE_TITLE_10 = 0x1402FAC30; // phase 0x10, title with boot state 2

// uBtResultScoreVersus: the score board and the menu under it.
constexpr uintptr_t SCORE_TICK = 0x14030A770; // vtable slot 29: the running state's update
constexpr size_t SCORE_SCHEDULER = 0x58;      // uMenuSubBase::mpUiScheduler
constexpr size_t SCORE_POPUP_OWNER = 0x0A;    // mRno[2]: player + 1 while "really leave?" is up
constexpr size_t SCORE_CHOICE = 0x940;        // int32_t[2]: 0, or 1 / 2 / 4
constexpr size_t SCORE_SELECT_POS = 0x948;    // int32_t[2]: 0..2
// The "return to the main menu?" pop-up the board opens for MAIN MENU: a
// uUiChoiceWindow, which reads the pad of the player index it was opened for.
constexpr uintptr_t CHOICE_WINDOW_INPUT = 0x140322630; // uUiChoiceWindow__processChoiceInput
constexpr size_t CHOICE_WINDOW_PAD_NO = 0x11C;
// The menu takes input once the board's scheduler has passed this frame.
constexpr uint32_t kMenuInputFrame = 0x78;
constexpr uintptr_t SCHEDULER_GET_FRAME = 0x1401F8A70; // (scheduler) -> frame

// The three reads the result screen makes of a player's pad. Each looks the
// pad up from the player index (sMvc3Manager's table).
constexpr uintptr_t RESULT_PAD_RAW = 0x1402FE180;    // (this, player): decide / skip
constexpr uintptr_t RESULT_PAD_ANALOG = 0x1402FE130; // (this, player): up / down
constexpr uintptr_t RESULT_PAD_INPUT = 0x1402FE0E0;  // (this, player): repeat

constexpr uintptr_t SPAD_GET_INSTANCE = 0x140001B00;
constexpr uintptr_t SPAD_GET_DECIDE_MASK = 0x140001A70; // (sPad) -> mask
constexpr uintptr_t SMVC3MANAGER_INSTANCE_PTR = 0x140D510A0;
constexpr size_t MANAGER_PAD_ASSIGN = 0x140; // int32_t[4], pad slot per player index
constexpr int kPadSlots = 4;
// sPad (doc/pad.md). The getters above answer with the keyboard, not the
// hardware, for the slot player 1 is mapped to while the source byte is 0;
// only a press on that one slot sets the byte.
constexpr uintptr_t SPAD_INSTANCE_PTR = 0x140E174B8;
constexpr size_t SPAD_SLOT_BASE = 0x58;
constexpr size_t SPAD_SLOT_STRIDE = 0x2E0;
constexpr size_t SPAD_SLOT_ACTIVE = 0x08;
constexpr size_t SPAD_SLOT_KIND = 0x0B;     // 0 none, 2 DirectInput, others XInput
constexpr size_t SPAD_SLOT_BUTTONS = 0x164; // held
constexpr size_t SPAD_INPUT_SOURCE = 0xC30; // 0 player 1 from the keyboard, 1 from the pad

// The menu's two cues, the same for either player: uMenuSubBase__playCursorSe
// (0x1403F7920) and uMenuSubBase__playDecideSe (0x14032A7F0), bank 1.
constexpr uintptr_t GSOUND_GET_INSTANCE = 0x140003AA0;
constexpr uintptr_t GSOUND_RESOLVE_REF = 0x1402AA2B0;         // (this, cRef* out, bank)
// The last argument is the owning unit, a pointer: a 32-bit 0 leaves the upper
// half of its stack slot as it was, and the voice keeps that as its owner.
constexpr uintptr_t GSOUND_PLAY_ORDINARY_VOICE = 0x1402AAC40; // (this, cRef* out, ref, id, team, 1.0f, owner unit)
constexpr uint32_t kCueCursor = 8;
constexpr uint32_t kCueDecide = 9;

constexpr size_t CUNIT_FLAGS = 0x10;
constexpr size_t CUNIT_VT_KILL = 0x78;

// The countdown the game's own online result board has
// (uBtResultScoreFree, mpTimeSdl +0x948, driven by 0x140308820): a layout of
// its own in the battle's UI archive, "TIME" over two digit sprites. Frames
// 0..12 fade it in, 90..99 fade it out. The digits are cells of one strip.
constexpr char kTimeLayout[] = "ui\\res\\res_sprite\\res_time_a";
constexpr char kTimeOnes[] = "time_num00";
constexpr char kTimeTens[] = "time_num01";
constexpr float kTimeDigitCell = 0.078125f;
constexpr float kTimeShowFrames[2] = {0.0f, 12.0f};
constexpr float kTimeHideFrames[2] = {90.0f, 99.0f};
constexpr uintptr_t UI_LOAD_SCHEDULER = 0x1403E9550;         // (-, path, uUiScheduler** out, move line)
constexpr size_t SCHEDULER_ENABLED = 0x51;                   // cleared by the board on every layout it loads
constexpr uintptr_t MENU_PLAY_FRAME_RANGE = 0x1403F6DA0;     // (-, scheduler, float[2]): runs it to the end and holds
constexpr uintptr_t USCHEDULER_GET_UNIT_INDEX = 0x14050EE60; // (this, MtDTI*, name) -> index, below 0 for none
constexpr uintptr_t USCHEDULER_GET_UNIT = 0x14050EE40;       // (this, index)
constexpr uintptr_t UUIANMSPRITE_DTI = 0x140D53CF8;
constexpr uintptr_t SPRITE_SET_UV_RECT = 0x140215B80;        // (sprite, float[4]: u0 v0 u1 v1)

constexpr ULONGLONG kRepeatMs = 250;

template <typename T> T& Field(void* object, size_t offset)
{
    return *reinterpret_cast<T*>(static_cast<uint8_t*>(object) + offset);
}

template <typename Fn> Fn Native(uintptr_t address)
{
    return reinterpret_cast<Fn>(_addr(address));
}

bool UnitAlive(void* unit)
{
    if (!unit) return false;
    const uint32_t state = Field<uint32_t>(unit, CUNIT_FLAGS) & 7u;
    return state == 1 || state == 2;
}

void KillUnit(void* unit)
{
    using Kill = void(__fastcall*)(void*);
    (*reinterpret_cast<Kill*>(*reinterpret_cast<uint8_t**>(unit) + CUNIT_VT_KILL))(unit);
}

void PlayMenuCue(uint32_t id)
{
    using GetInstance = void*(__fastcall*)();
    void* sound = Native<GetInstance>(GSOUND_GET_INSTANCE)();
    if (!sound) return;
    using ResolveRef = void*(__fastcall*)(void*, void*, uint32_t);
    using Play = void*(__fastcall*)(void*, void*, void*, uint32_t, uint64_t, float, void*);
    alignas(16) uint8_t ref[32] = {};
    alignas(16) uint8_t handle[32] = {};
    void* bank = Native<ResolveRef>(GSOUND_RESOLVE_REF)(sound, ref, 1);
    Native<Play>(GSOUND_PLAY_ORDINARY_VOICE)(sound, handle, bank, id, 0, 1.0f, nullptr);
}

bool IsChoice(uint8_t value)
{
    return value == kRematch || value == kCharSelect || value == kMainMenu;
}

// ---------------------------------------------------------------------------
// Session
// ---------------------------------------------------------------------------
struct Session {
    bool active = false;
    bool watching = false;
    int localTeam = 0;
    uint32_t generation = 0;
    uint32_t frame = 0;

    void* result = nullptr; // the uBtResult that is the screen
    uint32_t resultFrame = 0;
    bool duplicateLogged = false;
    void* score = nullptr;  // its board, while that takes input
    uint32_t scoreFrame = 0;
    bool menuSeen = false;
    bool inScoreTick = false;
    bool menuOpen = false;  // the board has reached its menu: input is the players' own

    uint8_t localCursor = 0;
    uint8_t localChoice = kNone;
    // Confirm pressed again with REMATCH already chosen: a sound for both
    // players and nothing else, to hurry the other one along.
    bool decideHeld = false;
    uint8_t localPresses = 0;
    uint8_t remotePresses = 0;

    uint8_t remoteCursor = 0;
    uint8_t remoteChoice = kNone;
    uint32_t remoteCueFrame = 0; // tick the other player's side last made a sound on
    bool badPacketLogged = false;

    ResultMenuPacket lastSent = {};
    ULONGLONG lastSentTick = 0;

    // The time to choose in. Each player's own machine counts it for them.
    uint32_t limitSeconds = 0;  // 0: none
    ULONGLONG menuOpenTick = 0; // when the menu first took input
    void* timeLayout = nullptr; // the countdown's scheduler
    uint32_t timeFrame = 0;     // tick it was last seen alive on
    bool timeLayoutFailed = false;
};

Session g;
bool g_installed = false;

using PadRead = uint64_t(__fastcall*)(void*, uint32_t);
using ScoreTick = void(__fastcall*)(void*, uint64_t, uint64_t, uint64_t);
using ResultMove = void(__fastcall*)(void*, uint64_t, uint64_t, uint64_t);
using ResultPhase = void(__fastcall*)(void*);

PadRead g_originalRaw = nullptr, g_originalAnalog = nullptr, g_originalInput = nullptr;
ScoreTick g_originalScoreTick = nullptr;
ResultMove g_originalResultMove = nullptr;
ResultPhase g_originalRematch = nullptr, g_originalTitle9 = nullptr, g_originalCharSel = nullptr,
            g_originalTitleD = nullptr, g_originalTitle10 = nullptr;

uint32_t DecideMask()
{
    using GetInstance = void*(__fastcall*)();
    using GetMask = uint32_t(__fastcall*)(void*);
    void* pad = Native<GetInstance>(SPAD_GET_INSTANCE)();
    return pad ? Native<GetMask>(SPAD_GET_DECIDE_MASK)(pad) : 0;
}

// A slot with a controller on it that is read: not the DirectInput side of
// one XInput has too, which is the same pad with another button layout
// (controller.cpp).
const uint8_t* ReadableSlot(uint64_t pad, int slot)
{
    const uint8_t* slotObject =
        reinterpret_cast<const uint8_t*>(pad + SPAD_SLOT_BASE + slot * SPAD_SLOT_STRIDE);
    if (!slotObject[SPAD_SLOT_ACTIVE] || !slotObject[SPAD_SLOT_KIND] ||
        Pad_SlotIsXInputTwin(pad, static_cast<uint32_t>(slot)))
        return nullptr;
    return slotObject;
}

// A read of the local player's input, whichever player index they are: every
// controller, and the keyboard. In a match the pad table maps each index to
// one hardware slot; as in the battle itself, the local player is whoever is
// at this machine, on any slot. The source byte is held on "pad" for the
// controllers: left alone, player 1's slot answered with the keyboard on
// every pass, and a pad anywhere but the slot the byte follows did nothing
// (reported 2026-12-13: only the keyboard could choose REMATCH).
uint64_t LocalRead(PadRead original, void* self, uint32_t player)
{
    const uint64_t manager = *reinterpret_cast<uint64_t*>(_addr(SMVC3MANAGER_INSTANCE_PTR));
    const uint64_t pad = *reinterpret_cast<uint64_t*>(_addr(SPAD_INSTANCE_PTR));
    if (!manager || !pad || player >= kPadSlots) return original(self, player);
    int32_t* pads = reinterpret_cast<int32_t*>(manager + MANAGER_PAD_ASSIGN);
    uint8_t& source = *reinterpret_cast<uint8_t*>(pad + SPAD_INPUT_SOURCE);
    const int32_t saved = pads[player], savedFirst = pads[0];
    const uint8_t savedSource = source;
    uint64_t value = 0;
    source = 1;
    for (int slot = 0; slot < kPadSlots; ++slot) {
        if (!ReadableSlot(pad, slot)) continue;
        pads[player] = slot;
        value |= original(self, player);
    }
    // The keyboard: player 1's slot with the source on "keyboard".
    source = 0;
    pads[0] = 0;
    pads[player] = 0;
    value |= original(self, player);
    source = savedSource;
    pads[player] = saved;
    pads[0] = savedFirst;
    return value;
}

uint64_t ReadFor(PadRead original, void* self, uint32_t player, bool decide)
{
    if (!g.active) return original(self, player);
    // Everything before the menu (the winner's quote, the score board's
    // count-up) is skipped by a confirm from either player. Those skips come
    // from the input timeline, so both screens take them on the same frame;
    // the menu itself is each player's own, with no delay.
    if (!g.menuOpen) {
        if (!decide || player != 0) return 0;
        return Controller_TimelineSkipPressed() ? DecideMask() : 0;
    }
    if (g.watching || static_cast<int>(player) != g.localTeam) return 0;
    uint64_t value = LocalRead(original, self, player);
    return value;
}

uint64_t __fastcall Hook_PadRaw(void* self, uint32_t player)
{
    return ReadFor(g_originalRaw, self, player, true);
}

uint64_t __fastcall Hook_PadAnalog(void* self, uint32_t player)
{
    return ReadFor(g_originalAnalog, self, player, false);
}

uint64_t __fastcall Hook_PadInput(void* self, uint32_t player)
{
    return ReadFor(g_originalInput, self, player, false);
}

bool MenuTakesInput(void* score)
{
    void* scheduler = Field<void*>(score, SCORE_SCHEDULER);
    if (!scheduler) return false;
    using GetFrame = uint32_t(__fastcall*)(void*);
    return Native<GetFrame>(SCHEDULER_GET_FRAME)(scheduler) > kMenuInputFrame;
}

void BeforeScoreTick(void* score)
{
    const int local = g.localTeam, remote = 1 - local;
    // The other player's side, as they last described it.
    Field<int32_t>(score, SCORE_SELECT_POS + 4 * remote) = g.remoteCursor;
    Field<int32_t>(score, SCORE_CHOICE + 4 * remote) = g.remoteChoice;
    // A choice made stays made.
    if (g.localChoice) Field<int32_t>(score, SCORE_CHOICE + 4 * local) = g.localChoice;

}

void AfterScoreTick(void* score)
{
    const int local = g.localTeam;
    g.localCursor = static_cast<uint8_t>(
        std::clamp(Field<int32_t>(score, SCORE_SELECT_POS + 4 * local), 0, 2));
    const int32_t choice = Field<int32_t>(score, SCORE_CHOICE + 4 * local);
    if (!g.localChoice && choice > 0 && choice <= 0xFF && IsChoice(static_cast<uint8_t>(choice))) {
        g.localChoice = static_cast<uint8_t>(choice);
        HookLog("NativeResult: local choice %d (game %u)\n", choice, g.generation);
    }
}

// What is left of the time to choose, in milliseconds; 0 once it is over.
ULONGLONG TimeLeftMs()
{
    const ULONGLONG limit = static_cast<ULONGLONG>(g.limitSeconds) * 1000;
    const ULONGLONG spent = GetTickCount64() - g.menuOpenTick;
    return spent < limit ? limit - spent : 0;
}

void RetireTimeLayout()
{
    // Not one last seen longer ago: it went with the screen.
    if (g.timeLayout && g.frame - g.timeFrame <= 2 && UnitAlive(g.timeLayout))
        KillUnit(g.timeLayout);
    g.timeLayout = nullptr;
}

void SetTimeDigit(const char* name, int digit)
{
    using GetUnitIndex = int32_t(__fastcall*)(void*, void*, const char*);
    using GetUnit = void*(__fastcall*)(void*, int32_t);
    using SetUvRect = void(__fastcall*)(void*, const float*);
    const int32_t index = Native<GetUnitIndex>(USCHEDULER_GET_UNIT_INDEX)(
        g.timeLayout, reinterpret_cast<void*>(_addr(UUIANMSPRITE_DTI)), name);
    if (index < 0) return; // the layout has not made its units yet
    void* sprite = Native<GetUnit>(USCHEDULER_GET_UNIT)(g.timeLayout, index);
    if (!sprite) return;
    const float rect[4] = {digit * kTimeDigitCell, 0.0f, (digit + 1) * kTimeDigitCell, 1.0f};
    Native<SetUvRect>(SPRITE_SET_UV_RECT)(sprite, rect);
}

// The countdown, shown the way the game's online board shows its own: up
// while there is time and somebody has yet to choose, faded out after.
void UpdateTimeLayout(void* score)
{
    if (!g.limitSeconds || !g.menuOpenTick) return;
    if (g.timeLayout && !UnitAlive(g.timeLayout)) g.timeLayout = nullptr;
    const ULONGLONG left = TimeLeftMs();
    const bool waiting = !g.localChoice || !g.remoteChoice;
    if (!g.timeLayout) {
        if (g.timeLayoutFailed || !left || !waiting) return;
        using LoadScheduler = bool(__fastcall*)(void*, const char*, void**, uint32_t);
        void* layout = nullptr;
        if (!Native<LoadScheduler>(UI_LOAD_SCHEDULER)(score, kTimeLayout, &layout, 0) || !layout) {
            g.timeLayoutFailed = true;
            HookLog("NativeResult: the countdown's layout (%s) could not be loaded; the time "
                    "to choose runs without being shown\n", kTimeLayout);
            return;
        }
        Field<uint8_t>(layout, SCHEDULER_ENABLED) = 0;
        g.timeLayout = layout;
    }
    g.timeFrame = g.frame;
    using PlayRange = bool(__fastcall*)(void*, void*, const float*);
    Native<PlayRange>(MENU_PLAY_FRAME_RANGE)(score, g.timeLayout,
                                             left && waiting ? kTimeShowFrames : kTimeHideFrames);
    // A second that has begun is shown whole: 10 at the start, 0 at the end.
    const int seconds = std::min(static_cast<int>((left + 999) / 1000), 99);
    SetTimeDigit(kTimeOnes, seconds % 10);
    SetTimeDigit(kTimeTens, seconds / 10);
}

void __fastcall Hook_ScoreTick(void* score, uint64_t a, uint64_t b, uint64_t c)
{
    if (!g.active) {
        g_originalScoreTick(score, a, b, c);
        return;
    }
    g.score = score;
    g.scoreFrame = g.frame;
    g.menuOpen = MenuTakesInput(score);
    if (!g.menuSeen) {
        g.menuSeen = true;
        HookLog("NativeResult: result menu up (game %u, local team %d%s)\n", g.generation,
                g.localTeam, g.watching ? ", watching" : "");
    }
    if (g.watching) {
        g_originalScoreTick(score, a, b, c);
        return;
    }
    const bool rematchChosen = g.localChoice == kRematch;
    BeforeScoreTick(score);
    g.inScoreTick = true;
    g_originalScoreTick(score, a, b, c);
    g.inScoreTick = false;
    AfterScoreTick(score);
    // The press that makes the choice is the game's own, with its own sound;
    // each one after it is counted here.
    const bool decide = g.menuOpen &&
        (LocalRead(g_originalRaw, score, static_cast<uint32_t>(g.localTeam)) & DecideMask()) != 0;
    if (decide && !g.decideHeld && rematchChosen) {
        ++g.localPresses;
        PlayMenuCue(kCueDecide);
    }
    g.decideHeld = decide;
    if (g.menuOpen && !g.menuOpenTick) g.menuOpenTick = GetTickCount64();
    UpdateTimeLayout(score);
}

// MAIN MENU's "really?" pop-up. It looks its pad up from the player index it
// was opened for, which in a match is the second hardware slot for player 2:
// on a netplay client nothing is there. While the local player's pop-up reads
// its input, that index is pointed at the slot the local player is using.
using ChoiceInput = void(__fastcall*)(void*);
ChoiceInput g_originalChoiceInput = nullptr;

void __fastcall Hook_ChoiceInput(void* window)
{
    const uint64_t manager = *reinterpret_cast<uint64_t*>(_addr(SMVC3MANAGER_INSTANCE_PTR));
    const uint64_t pad = *reinterpret_cast<uint64_t*>(_addr(SPAD_INSTANCE_PTR));
    const uint32_t player = Field<uint32_t>(window, CHOICE_WINDOW_PAD_NO);
    if (!g.active || g.watching || !manager || !pad || !MenuUp() || player >= kPadSlots ||
        static_cast<int>(player) != g.localTeam) {
        g_originalChoiceInput(window);
        return;
    }
    int32_t* pads = reinterpret_cast<int32_t*>(manager + MANAGER_PAD_ASSIGN);
    uint8_t& source = *reinterpret_cast<uint8_t*>(pad + SPAD_INPUT_SOURCE);
    const int32_t saved = pads[player];
    const uint8_t savedSource = source;
    // The controller with something held on it, read as a pad whatever the
    // source byte says. With all of them idle, player 1's slot: the keyboard's.
    int32_t slot = pads[0] >= 0 && pads[0] < kPadSlots ? pads[0] : 0;
    for (int candidate = 0; candidate < kPadSlots; ++candidate) {
        const uint8_t* slotObject = ReadableSlot(pad, candidate);
        if (!slotObject || !*reinterpret_cast<const uint32_t*>(slotObject + SPAD_SLOT_BUTTONS))
            continue;
        slot = candidate;
        source = 1;
        break;
    }
    pads[player] = slot;
    g_originalChoiceInput(window);
    pads[player] = saved;
    source = savedSource;
}

// A rollback that reaches back over the frame the result screen is created on
// creates it again when that frame is replayed. The screen is not part of the
// rolled-back state, so the first one is still there: a second is retired
// before it does anything.
void __fastcall Hook_ResultMove(void* result, uint64_t a, uint64_t b, uint64_t c)
{
    if (g.active) {
        if (g.result && g.result != result && g.frame - g.resultFrame <= 2 &&
            UnitAlive(g.result)) {
            if (!g.duplicateLogged) {
                g.duplicateLogged = true;
                HookLog("NativeResult: a second result screen was created (a replayed "
                        "frame); retired\n");
            }
            KillUnit(result);
            return;
        }
        g.result = result;
        g.resultFrame = g.frame;
        // A press on the result screen reaches the timeline from here: the
        // characters no longer read their pads.
        if (!g.watching) Controller_CaptureSkipInput();
    }
    g_originalResultMove(result, a, b, c);
}

// The ways out of the screen. In a session none of them is taken: the caller
// reads the two choices and does what the room match calls for.
void Outcome(ResultPhase original, void* result)
{
    if (!g.active) original(result);
}

void __fastcall Hook_Rematch(void* result) { Outcome(g_originalRematch, result); }
void __fastcall Hook_Title9(void* result) { Outcome(g_originalTitle9, result); }
void __fastcall Hook_CharSel(void* result) { Outcome(g_originalCharSel, result); }
void __fastcall Hook_TitleD(void* result) { Outcome(g_originalTitleD, result); }
void __fastcall Hook_Title10(void* result) { Outcome(g_originalTitle10, result); }

template <typename Fn> bool Hook(uintptr_t address, Fn detour, Fn* original, const char* name)
{
    void* target = reinterpret_cast<void*>(_addr(address));
    MH_STATUS status = MH_CreateHook(target, reinterpret_cast<void*>(detour),
                                     reinterpret_cast<void**>(original));
    if (status == MH_OK) status = MH_EnableHook(target);
    if (status == MH_OK) return true;
    HookLog("NativeResult: hook on %s failed (%d)\n", name, static_cast<int>(status));
    return false;
}

void Reset()
{
    RetireTimeLayout();
    const uint32_t frame = g.frame;
    g = Session{};
    g.frame = frame;
}

} // namespace

bool Install()
{
    if (g_installed) return true;
    const MH_STATUS init = MH_Initialize();
    if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) {
        HookLog("NativeResult: MinHook is not available (%d)\n", static_cast<int>(init));
        return false;
    }
    bool ok = true;
    ok &= Hook(SCORE_TICK, &Hook_ScoreTick, &g_originalScoreTick, "the result menu");
    ok &= Hook(RESULT_MOVE, &Hook_ResultMove, &g_originalResultMove, "the result screen");
    ok &= Hook(RESULT_PAD_RAW, &Hook_PadRaw, &g_originalRaw, "result pad (confirm)");
    ok &= Hook(RESULT_PAD_ANALOG, &Hook_PadAnalog, &g_originalAnalog, "result pad (directions)");
    ok &= Hook(RESULT_PAD_INPUT, &Hook_PadInput, &g_originalInput, "result pad (repeat)");
    ok &= Hook(RESULT_PHASE_REMATCH, &Hook_Rematch, &g_originalRematch, "result: rematch");
    ok &= Hook(RESULT_PHASE_TITLE_9, &Hook_Title9, &g_originalTitle9, "result: title");
    ok &= Hook(RESULT_PHASE_CHARSEL, &Hook_CharSel, &g_originalCharSel, "result: character select");
    ok &= Hook(RESULT_PHASE_TITLE_D, &Hook_TitleD, &g_originalTitleD, "result: main menu");
    ok &= Hook(RESULT_PHASE_TITLE_10, &Hook_Title10, &g_originalTitle10, "result: title (2)");
    ok &= Hook(CHOICE_WINDOW_INPUT, &Hook_ChoiceInput, &g_originalChoiceInput,
               "the leave pop-up's input");
    g_installed = ok;
    if (!ok) HookLog("NativeResult: hooks INCOMPLETE; the result menu is the game's own\n");
    return ok;
}

void Tick(bool active, int localTeam, bool watching, uint32_t generation, uint32_t limitSeconds)
{
    ++g.frame;
    if (!g_installed) return;
    if (!active) {
        if (g.active) Reset();
        return;
    }
    if (!g.active || g.generation != generation || g.localTeam != localTeam ||
        g.watching != watching) {
        Reset();
        g.active = true;
        g.localTeam = localTeam & 1;
        g.watching = watching;
        g.generation = generation;
    }
    g.limitSeconds = limitSeconds;
    // The board stopped running (the screen is on its way out): the countdown
    // goes with it.
    if (g.timeLayout && g.frame - g.timeFrame == 2) RetireTimeLayout();
}

bool MenuUp()
{
    return g.active && g.score && g.frame - g.scoreFrame <= 2;
}

bool TimedOut()
{
    return g.active && !g.watching && g.limitSeconds && g.menuOpenTick && !g.localChoice &&
           MenuUp() && !TimeLeftMs();
}

Choice LocalChoice() { return g.active ? static_cast<Choice>(g.localChoice) : kNone; }
Choice RemoteChoice() { return g.active ? static_cast<Choice>(g.remoteChoice) : kNone; }

bool TakeOutbound(ResultMenuPacket* packet)
{
    if (!g.active || g.watching || !g.menuSeen || !packet) return false;
    ResultMenuPacket current = {};
    current.type = PACKET_EXTENSION;
    current.magic = kResultMenuMagic;
    current.generation = g.generation;
    current.cursor = g.localCursor;
    current.choice = g.localChoice;
    current.presses = g.localPresses;
    const ULONGLONG now = GetTickCount64();
    const bool changed = memcmp(&current, &g.lastSent, sizeof(current)) != 0;
    if (!changed && g.lastSentTick && now - g.lastSentTick < kRepeatMs) return false;
    g.lastSent = current;
    g.lastSentTick = now;
    *packet = current;
    return true;
}

void OnPeerPacket(const ResultMenuPacket& packet)
{
    if (!g.active || g.watching) return;
    if (packet.type != PACKET_EXTENSION || packet.magic != kResultMenuMagic) return;
    // A packet of the game before (or after) this one is simply late.
    if (packet.generation != g.generation) return;
    if (packet.cursor > 2 || (packet.choice != kNone && !IsChoice(packet.choice))) {
        if (!g.badPacketLogged) {
            g.badPacketLogged = true;
            HookLog("NativeResult: dropped a result-menu packet that failed its checks "
                    "(cursor %u choice %u)\n", packet.cursor, packet.choice);
        }
        return;
    }
    // What the other player's step sounds like on their own screen, while
    // the menu is up here too; one cue a tick however fast packets come.
    const bool audible = MenuUp() && g.menuOpen && g.remoteCueFrame != g.frame;
    if (!g.remoteChoice && packet.choice) {
        if (audible) {
            g.remoteCueFrame = g.frame;
            PlayMenuCue(kCueDecide);
        }
    } else if (!g.remoteChoice && packet.cursor != g.remoteCursor && audible) {
        g.remoteCueFrame = g.frame;
        PlayMenuCue(kCueCursor);
    }
    // Confirm pressed again on a REMATCH already chosen.
    if (g.remoteChoice == kRematch && packet.presses != g.remotePresses && audible) {
        g.remoteCueFrame = g.frame;
        PlayMenuCue(kCueDecide);
    }
    g.remotePresses = packet.presses;
    g.remoteCursor = packet.cursor;
    if (!g.remoteChoice && packet.choice) {
        g.remoteChoice = packet.choice;
        HookLog("NativeResult: the other player chose %u (game %u)\n", packet.choice,
                g.generation);
    }
}

void KillScreen()
{
    if (!g.active || !g.result || g.frame - g.resultFrame > 2) return;
    RetireTimeLayout();
    if (UnitAlive(g.result)) KillUnit(g.result);
    g.result = nullptr;
    g.score = nullptr;
}

} // namespace resultmenu
