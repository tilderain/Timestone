#include "../pch.h"
#include "input_latch.h"
#include "launchmenu_utils.h"
#include "input_latch_logic.h"
#include "input_drop_check.h"
#include "input_drop_logic.h"
#include "input_suggest.h"
#include "controller.h"
#include "gameplay_hooks.h"
#include "lag_diagnostics.h"
#include "mk10utils.h"
#include <XInput.h>
#include <dinput.h>
#include <mmsystem.h>
#include <atomic>
#include <cstring>
#include <iterator>

extern void HookLog(const char* fmt, ...);

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

using namespace InputLatchLogic;

static bool SliceLateReads();
double InputLatch_StaleMs()
{
    return SliceLateReads() ? StaleWindowMs : LateReadMs;
}

double InputLatch_NowMs()
{
    static const double toMs = [] {
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        return 1000.0 / static_cast<double>(frequency.QuadPart);
    }();
    LARGE_INTEGER value;
    QueryPerformanceCounter(&value);
    return static_cast<double>(value.QuadPart) * toMs;
}

namespace {
// Native layout (Ghidra, umvc3.exe.unpacked.exe; see doc/pad.md).
constexpr uintptr_t CnvWinPadAddress = 0x1405108E0;        // sPad::cnvWinPad(sPad*, Pad*)
constexpr uintptr_t KeyboardUpdateStateAddress = 0x1406AA1B0; // sKeyboard::updateState(this, held)
constexpr uintptr_t SlotIndex = 0x0A, SlotDevice = 0x18, SlotTriggerThreshold = 0x1D;
constexpr uintptr_t SlotStickThreshold = 0x1E; // int16
constexpr uintptr_t SlotDiButtons = 0x1D0;   // DIJOYSTATE2::rgbButtons in the slot's state copy
constexpr uintptr_t PadDiDevices = 0xBF0;    // sPad: four IDirectInputDevice8 pointers
constexpr uintptr_t KeyboardVkTable = 0x38, KeyboardPrevious = 0x158, KeyboardDevice = 0xA40;
constexpr DWORD DiButtonOffset = 0x30;       // DIJOFS_BUTTON0 in c_dfDIJoystick2
constexpr unsigned DiButtons = 32;           // cnvWinPad reads buttons 0..30 as digital

// [Input] SliceLateReads=1 in Timestone.ini: a late read's window is shown a
// frame of it a read (input_latch_logic.h, "A late read"). Off unless asked
// for, until it has been played with: it shows input a few frames late. Off,
// a late read keeps nothing of its window (LateReadMs).
bool sliceLateReads = false;

// The poller stops reading a user the game has not read for this long: well
// past StaleWindowMs, so a window that continues was sampled throughout.
constexpr ULONGLONG IdleMs = 2000;
constexpr DWORD BufferEvents = 128;
constexpr uint16_t XINPUT_DPAD = 0x000F;

// ---------------------------------------------------------------------------
// XInput: no event queue, so a poller samples active users at 1 kHz.
// ---------------------------------------------------------------------------
using StateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
enum class Status { Starting, Ready, Failed, Stopped };
std::atomic<Status> status{Status::Starting};
HANDLE wakeEvent = nullptr;
std::atomic<uint64_t> windows[XUSER_MAX_COUNT];
std::atomic<ULONGLONG> lastUse[XUSER_MAX_COUNT];
std::atomic<uint32_t> recovered{0};
// The left stick's directions (pad mask bits) sampled since the game's last
// read, by the threshold that read gave (0: none yet).
std::atomic<int> stickThreshold[XUSER_MAX_COUNT];
std::atomic<uint32_t> stickAny[XUSER_MAX_COUNT];

// Each change of a pad's buttons and triggers with its time, for a late read
// (input_latch_logic.h, "A late read"): the window above says what happened
// between two reads, not when. One writer (the poller) and one reader (the
// game thread, at its read of that user).
struct XChange {
    double ms;
    uint16_t buttons;
    uint8_t left, right;
};
constexpr uint32_t XChangeRing = 64;
XChange xchanges[XUSER_MAX_COUNT][XChangeRing];
std::atomic<uint32_t> xchangesWritten[XUSER_MAX_COUNT];
uint32_t xchangesRead[XUSER_MAX_COUNT]; // game thread

// Buttons and triggers as one mask: the triggers at bits 16 and 17.
constexpr uint32_t XLeft = 1u << 16, XRight = 1u << 17;
uint32_t XMask(uint16_t buttons, uint8_t left, uint8_t right, uint8_t threshold)
{
    return buttons | (left > threshold ? XLeft : 0) | (right > threshold ? XRight : 0);
}
// A trigger's value for a piece that has it down or up, from what it reads now.
uint8_t XTrigger(bool down, uint8_t now, uint8_t threshold)
{
    if (down) return now > threshold ? now : 255;
    return now > threshold ? 0 : now;
}

uint32_t StickDirections(int x, int y, int threshold)
{
    return (y > threshold ? 0x10000u : 0) | (x > threshold ? 0x20000u : 0) |
           (y < -threshold ? 0x40000u : 0) | (x < -threshold ? 0x80000u : 0);
}

// Driver calls, window merges and the input suggestion built from them
// (input_suggest.cpp, which keeps to its own state, the netplay mailbox and
// DirectInput devices it holds a reference to): never game memory or hook
// trampolines, so it can outlive a Normal Launch disable or process detach
// safely.
DWORD WINAPI Poller(void*)
{
    HMODULE xinput = LoadLibraryW(L"XINPUT1_3.dll");
    auto getState = xinput ? reinterpret_cast<StateFn>(GetProcAddress(xinput, "XInputGetState")) : nullptr;
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_ALL_ACCESS);
    const bool highResolution = timer != nullptr;
    bool period = false;
    if (!timer) {
        timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        period = timeBeginPeriod(1) == TIMERR_NOERROR;
    }
    Status expected = Status::Starting;
    status.compare_exchange_strong(expected, getState ? Status::Ready : Status::Failed);
    if (!getState) {
        HookLog("Input latch: XInput unavailable; XInput pads are read once per frame\n");
    } else {
        HookLog("Input latch: XInput poller at 1 ms (%s timer)\n",
                highResolution ? "high-resolution" : period ? "1 ms period" : "default");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    }
    while (status.load(std::memory_order_relaxed) == Status::Ready) {
        const ULONGLONG now = GetTickCount64();
        bool active = false;
        // What this pass saw, for the input suggestion.
        const uint32_t suggestEpoch = InputSuggest_Epoch();
        InputSuggestLogic::Pad sampledPads[XUSER_MAX_COUNT] = {};
        bool sampled[XUSER_MAX_COUNT] = {};
        uint64_t sampledWindows[XUSER_MAX_COUNT] = {};
        for (DWORD user = 0; user < XUSER_MAX_COUNT; ++user) {
            if (now - lastUse[user].load(std::memory_order_relaxed) >= IdleMs)
                continue;
            active = true;
            XINPUT_STATE state;
            if (getState(user, &state) != ERROR_SUCCESS)
                continue;
            const auto& pad = state.Gamepad;
            InputDropCheck_Raw(user, pad.wButtons, pad.bLeftTrigger, pad.bRightTrigger);
            {
                static uint32_t last[XUSER_MAX_COUNT] = {~0u, ~0u, ~0u, ~0u};
                const uint32_t packed = pad.wButtons | static_cast<uint32_t>(pad.bLeftTrigger) << 16 |
                                        static_cast<uint32_t>(pad.bRightTrigger) << 24;
                if (packed != last[user]) {
                    last[user] = packed;
                    const uint32_t written = xchangesWritten[user].load(std::memory_order_relaxed);
                    xchanges[user][written % XChangeRing] = {InputLatch_NowMs(), pad.wButtons,
                                                             pad.bLeftTrigger, pad.bRightTrigger};
                    xchangesWritten[user].store(written + 1, std::memory_order_release);
                }
            }
            uint64_t window = windows[user].load(std::memory_order_relaxed);
            uint64_t merged;
            do {
                merged = Merge(window, pad.wButtons, pad.bLeftTrigger, pad.bRightTrigger);
            } while (!windows[user].compare_exchange_weak(window, merged,
                                                          std::memory_order_relaxed));
            if (const int threshold = stickThreshold[user].load(std::memory_order_relaxed);
                threshold > 0)
                if (const uint32_t stick = StickDirections(pad.sThumbLX, pad.sThumbLY, threshold))
                    stickAny[user].fetch_or(stick, std::memory_order_relaxed);
            sampledPads[user] = {pad.wButtons, pad.bLeftTrigger, pad.bRightTrigger,
                                 pad.sThumbLX, pad.sThumbLY, pad.sThumbRX, pad.sThumbRY};
            sampled[user] = true;
            sampledWindows[user] = merged;
        }
        // DirectInput pads and the keyboard are looked at by the suggestion
        // itself; they keep the poller going with no XInput pad in use.
        if (InputSuggest_WantsPoller())
            active = true;
        if (active)
            InputSuggest_Poll(suggestEpoch, sampledPads, sampled, sampledWindows);
        if (!active) {
            // Woken by the game thread when it reads a pad again.
            WaitForSingleObject(wakeEvent, INFINITE);
        } else if (timer) {
            LARGE_INTEGER due;
            due.QuadPart = -10000; // 1 ms, relative
            if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
                WaitForSingleObject(timer, 5);
            else
                Sleep(1);
        } else {
            Sleep(1);
        }
    }
    if (period)
        timeEndPeriod(1);
    return 0;
}

void NoteRecovered(const char* device, uint32_t shown, uint32_t current)
{
    const uint32_t count = recovered.fetch_add(1, std::memory_order_relaxed) + 1;
    if (count <= 8 || (count & 255) == 0)
        HookLog("Input latch: %s change inside one frame kept (shown 0x%X, read 0x%X; %u so far)\n",
                device, shown, current, count);
}

struct XSlot {
    bool valid;
    uint32_t user;
    uint16_t buttons;
    uint8_t left, right;
    double readMs;
    uint32_t stick, stickBefore; // the left stick as shown at the last read and the one before
    // What the read before the last showed (nothing, where the last began a window).
    uint16_t buttonsBefore;
    uint8_t leftBefore, rightBefore;
};
XSlot xslots[4];
// Beside each slot: the pad as it read at the last read, and a late read's
// pieces still to be shown.
uint32_t xslotRead[4];
SliceQueue<uint32_t> xslotSlices[4];

// ---------------------------------------------------------------------------
// DirectInput: the device keeps every transition in its own buffer once
// DIPROP_BUFFERSIZE is set. No thread; drained on the game thread at its read.
// ---------------------------------------------------------------------------
void EnableBuffer(IDirectInputDevice8A* device, IDirectInputDevice8A*& refused, const char* name)
{
    if (device == refused)
        return;
    DIPROPDWORD property{};
    property.diph.dwSize = sizeof(property);
    property.diph.dwHeaderSize = sizeof(property.diph);
    property.diph.dwHow = DIPH_DEVICE;
    property.dwData = BufferEvents;
    // The buffer size can only be set unacquired. The game reacquires on its
    // next Poll failure if this Acquire does not succeed.
    device->Unacquire();
    const HRESULT result = device->SetProperty(DIPROP_BUFFERSIZE, &property.diph);
    device->Acquire();
    if (FAILED(result)) {
        refused = device;
        HookLog("Input latch: %s refused an input buffer (0x%08lX); read once per frame\n",
                name, static_cast<unsigned long>(result));
    } else {
        HookLog("Input latch: %s input buffer on\n", name);
    }
}

// Calls onEvent(offset, data, time) for each buffered change, oldest first
// (a button or key is down with data & 0x80; time is DirectInput's, in ms).
// False when the window is incomplete (not buffered yet, lost, overflowed).
template<typename OnEvent>
bool Drain(IDirectInputDevice8A* device, IDirectInputDevice8A*& refused, const char* name,
           OnEvent&& onEvent)
{
    DIDEVICEOBJECTDATA events[32];
    bool complete = true;
    for (int round = 0; round < 8; ++round) {
        DWORD count = static_cast<DWORD>(std::size(events));
        const HRESULT result = device->GetDeviceData(sizeof(DIDEVICEOBJECTDATA), events, &count, 0);
        if (result == static_cast<HRESULT>(DIERR_NOTBUFFERED)) {
            EnableBuffer(device, refused, name);
            return false;
        }
        if (FAILED(result))
            return false;
        if (result == DI_BUFFEROVERFLOW)
            complete = false;
        for (DWORD i = 0; i < count; ++i)
            onEvent(events[i].dwOfs, events[i].dwData, events[i].dwTimeStamp);
        if (count < std::size(events))
            return complete;
    }
    return false; // Still more: something is flooding the buffer.
}

// What decides how a slot's buttons and hat become its mask: the device type,
// the thresholds and the per-device map sPad::cnvWinPad reads (slot offsets).
constexpr uintptr_t SlotSetup = 0x14, SlotSetupSize = 0x10, SlotMap = 0x2B0, SlotMapSize = 0x30;
constexpr uintptr_t SlotSize = 0x2E0, SlotMask = 0x164, SlotDiHat = 0x1C0;
// What the decode leaves beside the mask: the mask before, what went down and
// up, what changed, and the repeat mask (every press is in it).
constexpr uintptr_t SlotPrevious = 0x168, SlotPressed = 0x16C, SlotReleased = 0x170,
                    SlotChanged = 0x174, SlotRepeat = 0x178;
// The slot's copy of DIJOYSTATE2 up to its buttons: axes, sliders, hats.
constexpr uintptr_t SlotDiState = 0x1A0, DiStateHead = 0x30;
// The pad mask's directions: the D-pad and the left stick.
constexpr uint32_t DirectionMask = 0xF00F0;
// Axis changes followed in one window (every hat change is): an analog stick
// in motion makes more, and what it did after these is not looked at.
constexpr unsigned DirectionDecodes = 16;

struct DSlot {
    IDirectInputDevice8A* device;
    IDirectInputDevice8A* refused;
    bool valid;
    uint32_t shown, end;
    uint32_t shownBefore; // by the read before the last (nothing, where the last began a window)
    double readMs;
    DWORD readTick;             // the same read by the clock DirectInput stamps its events with
    SliceQueue<uint32_t> slices; // a late read's buttons, shown a frame of them a read
    // For input suggestions: what each button and hat position gives alone.
    bool decodeValid;
    uint8_t decodeKey[SlotSetupSize + SlotMapSize];
    InputSuggestLogic::DiDecode decode;
    InputDropLogic::EventPresses<uint32_t> presses;
    // For the input check: each button's last press and release by the event
    // times.
    uint32_t pressAt[DiButtons], releaseAt[DiButtons], heldFor[DiButtons], sinceRelease[DiButtons];
    uint32_t everReleased;
    // The axes and hats as the last read had them.
    bool headValid;
    // The pad mask of the read before the last, for the stick count.
    uint32_t maskBefore;
    uint8_t head[DiStateHead];
};
DSlot dslots[4];

using CnvWinPadFn = void(__fastcall*)(uintptr_t, uintptr_t);
CnvWinPadFn originalCnvWinPad = nullptr;

// The mask the game's own decode gives a copy of `slot` holding only `button`
// (none if negative) and the hat at `hat`; the axes are the slot's.
uint32_t DecodeAlone(uintptr_t pad, uintptr_t slot, int button, uint32_t hat)
{
    alignas(16) uint8_t copy[SlotSize];
    std::memcpy(copy, reinterpret_cast<const void*>(slot), SlotSize);
    std::memset(copy + SlotDiButtons, 0, DiButtons);
    if (button >= 0) copy[SlotDiButtons + button] = 0x80;
    std::memcpy(copy + SlotDiHat, &hat, sizeof(hat));
    originalCnvWinPad(pad, reinterpret_cast<uintptr_t>(copy));
    uint32_t mask;
    std::memcpy(&mask, copy + SlotMask, sizeof(mask));
    return mask;
}

// The mask the game's decode gives the slot with exactly `down` held.
uint32_t DecodeButtons(uintptr_t pad, uintptr_t slot, uint32_t down)
{
    alignas(16) uint8_t copy[SlotSize];
    std::memcpy(copy, reinterpret_cast<const void*>(slot), SlotSize);
    for (unsigned i = 0; i < DiButtons; ++i)
        copy[SlotDiButtons + i] = (down >> i & 1) ? 0x80 : 0;
    originalCnvWinPad(pad, reinterpret_cast<uintptr_t>(copy));
    uint32_t mask;
    std::memcpy(&mask, copy + SlotMask, sizeof(mask));
    return mask;
}

// The directions the game's decode gives the slot with no button held and
// its axes, sliders and hats as in `head`.
uint32_t DecodeDirections(uintptr_t pad, uintptr_t slot, const uint8_t* head)
{
    alignas(16) uint8_t copy[SlotSize];
    std::memcpy(copy, reinterpret_cast<const void*>(slot), SlotSize);
    std::memcpy(copy + SlotDiState, head, DiStateHead);
    std::memset(copy + SlotDiButtons, 0, DiButtons);
    originalCnvWinPad(pad, reinterpret_cast<uintptr_t>(copy));
    uint32_t mask;
    std::memcpy(&mask, copy + SlotMask, sizeof(mask));
    return mask & DirectionMask;
}

// For the input suggestion (input_suggest.h): this read, and how the poller
// can turn buttons and a hat position into the slot's mask without the game.
// The tables are collected again when the slot's setup changes, or when a
// prediction made with them did not match the game (the axes they were
// collected under are part of them).
void NoteDirectInputRead(uintptr_t pad, uintptr_t slot, DSlot& state, uint32_t keptDirections)
{
    using namespace InputSuggestLogic;
    // At most once a second: a device the tables cannot describe would
    // otherwise have them collected every frame.
    static bool missed = false;
    static ULONGLONG lastMissRebuild = 0;
    if (InputSuggest_TakeModelMiss() && GetTickCount64() - lastMissRebuild >= 1000) {
        missed = true;
        lastMissRebuild = GetTickCount64();
    }
    uint8_t key[sizeof(state.decodeKey)];
    std::memcpy(key, reinterpret_cast<const void*>(slot + SlotSetup), SlotSetupSize);
    std::memcpy(key + SlotSetupSize, reinterpret_cast<const void*>(slot + SlotMap), SlotMapSize);
    if (missed || !state.decodeValid || std::memcmp(key, state.decodeKey, sizeof(key))) {
        if (missed) {
            for (DSlot& other : dslots) other.decodeValid = false;
            missed = false;
        }
        for (int i = 0; i < DiButtonCount; ++i)
            state.decode.button[i] = DecodeAlone(pad, slot, i, HatValue(0));
        for (int i = 0; i < DiHatStates; ++i)
            state.decode.hat[i] = DecodeAlone(pad, slot, -1, HatValue(i));
        std::memcpy(state.decodeKey, key, sizeof(key));
        state.decodeValid = true;
    }
    state.decode.base = DecodeAlone(pad, slot, -1, HatValue(0));
    InputSuggestDiRead read{};
    read.slotBase = slot;
    read.device = state.device;
    read.shown = state.shown;
    read.end = state.end;
    std::memcpy(&read.hat, reinterpret_cast<const void*>(slot + SlotDiHat), sizeof(read.hat));
    read.decode = state.decode;
    read.keptDirections = keptDirections;
    InputSuggest_NoteDirectInputRead(read);
}

void __fastcall CnvWinPad(uintptr_t pad, uintptr_t slot)
{
    const uint8_t index = *reinterpret_cast<const uint8_t*>(slot + SlotIndex);
    const uint32_t deviceIndex = *reinterpret_cast<const uint32_t*>(slot + SlotDevice);
    auto* device = deviceIndex < 4
        ? *reinterpret_cast<IDirectInputDevice8A**>(pad + PadDiDevices + deviceIndex * 8) : nullptr;
    // The input check's view of this read (input_drop_check.h).
    InputDropDiRead check{};
    bool checked = false;
    uint32_t directionsPressed = 0;
    // Every direction the hat and the axes gave inside a whole window.
    uint32_t anyDirections = 0;
    bool latchDirections = false;
    if (index < 4 && device) {
        auto* buttons = reinterpret_cast<uint8_t*>(slot + SlotDiButtons);
        uint32_t current = 0;
        for (unsigned i = 0; i < DiButtons; ++i)
            if (buttons[i] > 0x20) current |= 1u << i;
        const double now = InputLatch_NowMs();
        DSlot& state = dslots[index];
        const bool continuing = state.valid && state.device == device && ContinueWindow(state.readMs, now, InputLatch_StaleMs());
        EventWindow<uint32_t> window;
        const uint32_t start = continuing ? state.end : current;
        window.Begin(start);
        state.presses.Begin();
        // Each change of the buttons with its time since the last read, for
        // a late read's cut. (The hat and the axes are not cut: a late read
        // shows their window whole, as before.)
        const DWORD tick = GetTickCount();
        Change<uint32_t> changes[BufferEvents];
        int changeCount = 0;
        // The hat and the axes have no button to set: their changes are
        // followed through the game's own decode, and a D-pad direction no
        // read would show is added to the mask after it.
        uint8_t head[DiStateHead];
        bool following = false;
        uint32_t directions = 0;
        unsigned decodes = 0;
        const bool complete = Drain(device, state.refused, "DirectInput pad",
            [&](DWORD offset, DWORD data, DWORD time) {
                if (offset - DiButtonOffset < DiButtons) {
                    const unsigned button = offset - DiButtonOffset;
                    const uint32_t bit = 1u << button;
                    const bool down = (data & 0x80) != 0;
                    if (kInputDropCheck && down && !(window.state & bit)) {
                        if (!(state.presses.once & bit)) InputDropCheck_DiPress(index, time, bit);
                        state.presses.Down(bit);
                        state.pressAt[button] = time;
                        state.sinceRelease[button] =
                            (state.everReleased & bit) ? time - state.releaseAt[button] : ~0u;
                    } else if (kInputDropCheck && !down && (window.state & bit)) {
                        state.releaseAt[button] = time;
                        state.heldFor[button] = time - state.pressAt[button];
                        state.everReleased |= bit;
                    }
                    window.Event(bit, down);
                    if (changeCount < static_cast<int>(BufferEvents))
                        changes[changeCount++] = {static_cast<double>(static_cast<int32_t>(time - state.readTick)),
                                                  window.state};
                } else if (continuing && state.headValid && offset < DiStateHead && !(offset & 3)) {
                    if (!following) {
                        following = true;
                        std::memcpy(head, state.head, DiStateHead);
                        directions = DecodeDirections(pad, slot, head);
                    }
                    std::memcpy(head + offset, &data, sizeof(data));
                    const bool hat = offset >= SlotDiHat - SlotDiState;
                    if (hat || decodes < DirectionDecodes) {
                        if (!hat) ++decodes;
                        const uint32_t next = DecodeDirections(pad, slot, head);
                        check.dirPresses += __builtin_popcount(next & ~directions);
                        directionsPressed |= next & ~directions;
                        anyDirections |= next;
                        directions = next;
                    } else {
                        check.dirUnchecked = true;
                    }
                }
            });
        uint32_t end = window.Finish(current);
        uint32_t shown = current, latched = current;
        latchDirections = continuing && complete;
        // What this read shows: its own window, or the oldest piece of a late one.
        Slice<uint32_t> take{window.anyDown, window.allDown, current};
        bool sliced = false;
        if (continuing && complete)
        {
            const double gap = now - state.readMs;
            Slice<uint32_t> pieces[kSlicesBuilt];
            int pieceCount = 1;
            pieces[0] = take;
            if (gap >= SliceGapMs && changeCount)
                pieceCount = BuildSlices(start, changes, changeCount, 0.0, gap, current, pieces);
            if (pieceCount > 1) InputDropCheck_Sliced(pieceCount);
            if (!sliceLateReads) { pieces[0] = take; pieceCount = 1; }
            sliced = pieceCount > 1 || !state.slices.Empty();
            take = state.slices.Take(pieces, pieceCount, gap < CatchUpGapMs);
            const uint32_t at = take.end; // the buttons as this read's piece left them
            latched = Report(state.shown, take.anyDown, at);
            // A kept tap against the opposite direction held now is dropped;
            // which buttons are directions is asked of the game's own decode.
            shown = DropOpposedTaps(latched, at, [&](uint32_t down) {
                return DecodeButtons(pad, slot, down);
            });
            if (shown != latched) InputDropCheck_Restored(InputDropDevice::DirectInput);
            // A button's bounce as it was let go is not a tap. Directions are
            // left out: the game's decode says which buttons those are.
            if (uint32_t blips = ReleaseBlips(state.shownBefore, state.shown, shown, at)) {
                const uint32_t held = DecodeButtons(pad, slot, at) & DirectionMask;
                for (uint32_t bits = blips; bits; bits &= bits - 1) {
                    const uint32_t bit = bits & (0u - bits);
                    if ((DecodeButtons(pad, slot, at | bit) & DirectionMask) != held) blips &= ~bit;
                }
                shown &= ~blips;
                if (blips) InputDropCheck_Blips(__builtin_popcount(blips));
            }
            if (const uint32_t merged = Merged(state.shown, take.allDown, at))
                InputDropCheck_Merged(__builtin_popcount(merged));
        }
        else {
            end = current;
            state.slices.Clear();
        }
        state.readTick = tick;
        if (shown != current) {
            for (unsigned i = 0; i < DiButtons; ++i)
                if ((shown ^ current) >> i & 1)
                    buttons[i] = (shown >> i & 1) ? 0x80 : 0;
            NoteRecovered("DirectInput", shown, current);
        }
        if (kInputDropCheck) {
            const uint32_t gap = state.valid ? static_cast<uint32_t>(now - state.readMs) : 0;
            checked = true;
            // A read that shows a late window's piece is not followed: what
            // it shows was pressed a read or more ago.
            check.latched = continuing && complete && !sliced;
            check.readGapMs = gap;
            if (check.latched) {
                check.edges = shown & ~state.shown;
                check.merged = Merged(state.shown, window.allDown, current);
                // Shown though up at the read: the taps only the latch shows.
                for (uint32_t kept = check.edges & ~current; kept; kept &= kept - 1) {
                    const unsigned button = __builtin_ctz(kept);
                    const uint32_t held = state.heldFor[button];
                    ++check.keptHold[held < 4 ? 0 : held < 8 ? 1 : 2];
                    if (state.sinceRelease[button] <= 30) ++check.keptAfterRelease;
                }
            }
            if (continuing && complete && sliced) {
                state.presses.Reset();
            } else if (continuing && complete) {
                // The dropped tap is said by the count above, not as a press lost.
                const auto result = state.presses.Finish(state.shown, latched, end);
                InputDropCheck_Events(InputDropDevice::DirectInput, InputDropWindow::Latched,
                                      result.presses, result.lost, result.firstLost, gap);
            } else {
                state.presses.Reset();
                InputDropCheck_Events(InputDropDevice::DirectInput,
                                      continuing ? InputDropWindow::Incomplete : InputDropWindow::AfterGap,
                                      0, 0, -1, gap);
            }
        }
        std::memcpy(state.head, reinterpret_cast<const void*>(slot + SlotDiState), DiStateHead);
        state.headValid = true;
        state.device = device;
        state.valid = true;
        state.shownBefore = continuing && complete ? state.shown : 0;
        state.shown = shown;
        state.end = end;
        state.readMs = now;
    }
    originalCnvWinPad(pad, slot);
    // A direction of the D-pad or the left stick that went down and up again
    // between two reads: the decode has just given the mask without it, so it
    // is put in as a press (input_latch_logic.h). It is let go by the next
    // decode, which finds it in the mask before.
    uint32_t keptDirections = 0;
    StickTaps stickTaps{};
    if (latchDirections && anyDirections) {
        auto field = [&](uintptr_t offset) { return reinterpret_cast<uint32_t*>(slot + offset); };
        const uint32_t previous = *field(SlotPrevious), current = *field(SlotMask);
        stickTaps = MissedStick(dslots[index].maskBefore, previous, anyDirections, current);
        keptDirections = KeepDirections(previous, anyDirections, current) |
                         (stickTaps.missed & ~stickTaps.afterOpposite);
        if (anyDirections & ~previous & ~current & 0xF0 & ~keptDirections)
            InputDropCheck_Restored(InputDropDevice::DirectInput);
        if (keptDirections) {
            const uint32_t mask = current | keptDirections, changed = mask ^ previous;
            *field(SlotMask) = mask;
            *field(SlotChanged) = changed;
            *field(SlotPressed) = changed & mask;
            *field(SlotReleased) = changed & ~mask;
            *field(SlotRepeat) |= keptDirections;
            NoteRecovered("DirectInput direction", mask, current);
        }
    }
    // The left stick's part of that, counted.
    if (index < 4 && device) {
        DSlot& state = dslots[index];
        const uint32_t previous = *reinterpret_cast<const uint32_t*>(slot + SlotPrevious);
        if (latchDirections) {
            const uint32_t current = *reinterpret_cast<const uint32_t*>(slot + SlotMask);
            InputDropCheck_Stick(true, current & ~previous & StickBits & ~keptDirections,
                                 stickTaps.missed, stickTaps.afterOpposite);
        }
        state.maskBefore = latchDirections ? previous : 0;
    }
    if (checked) {
        if (check.latched && !check.dirUnchecked) {
            const uint32_t shownDirections =
                *reinterpret_cast<const uint32_t*>(slot + SlotMask) & DirectionMask;
            check.dirMissed = directionsPressed & ~shownDirections;
            check.dirKept = keptDirections;
        } else {
            check.dirPresses = 0;
        }
        InputDropCheck_DiRead(index, check);
    }
    if (index < 4 && device && InputSuggest_Collecting())
        NoteDirectInputRead(pad, slot, dslots[index], keptDirections);
}

struct KState {
    IDirectInputDevice8A* device;
    IDirectInputDevice8A* refused;
    bool valid;
    Keys end;
    Keys before; // shown by the read before the last (nothing, where the last began a window)
    double readMs;
    DWORD readTick; // the same read by the clock DirectInput stamps its events with
    SliceQueue<Keys> slices; // a late read's window, shown a frame of it a read
    InputDropLogic::EventPresses<Keys> presses;
};
KState keyboard{};
DirectionKeys directionKeys{};

using UpdateStateFn = void(__fastcall*)(uintptr_t, uint32_t*);
UpdateStateFn originalUpdateState = nullptr;

void LatchKeyboard(uintptr_t self, uint32_t* held)
{
    auto* device = *reinterpret_cast<IDirectInputDevice8A**>(self + KeyboardDevice);
    if (!device)
        return; // Native GetAsyncKeyState fallback: nothing buffered to read.
    const auto* vkTable = reinterpret_cast<const uint8_t*>(self + KeyboardVkTable);
    Keys current, previous;
    std::memcpy(current.w, held, sizeof(current.w));
    std::memcpy(previous.w, reinterpret_cast<const void*>(self + KeyboardPrevious), sizeof(previous.w));
    const double now = InputLatch_NowMs();
    const bool continuing = keyboard.valid && keyboard.device == device && ContinueWindow(keyboard.readMs, now, InputLatch_StaleMs());
    EventWindow<Keys> window;
    const Keys start = continuing ? keyboard.end : current;
    window.Begin(start);
    keyboard.presses.Begin();
    // Each change with its time since the last read, for a late read's cut.
    const DWORD tick = GetTickCount();
    static Change<Keys> changes[BufferEvents];
    int changeCount = 0;
    const bool complete = Drain(device, keyboard.refused, "keyboard",
        [&](DWORD offset, DWORD data, DWORD time) {
            const bool down = (data & 0x80) != 0;
            const uint8_t vk = offset < 256 ? vkTable[offset] : 0;
            if (vk) {
                if (kInputDropCheck && down && !(window.state.w[vk >> 5] >> (vk & 31) & 1))
                    keyboard.presses.Down(Keys::Bit(vk));
                window.Event(Keys::Bit(vk), down);
                if (changeCount < static_cast<int>(BufferEvents))
                    changes[changeCount++] = {static_cast<double>(static_cast<int32_t>(time - keyboard.readTick)),
                                              window.state};
            }
        });
    Keys end = window.Finish(current);
    // What this read shows: its own window, or the oldest piece of a late one.
    Slice<Keys> take{window.anyDown, window.allDown, current};
    bool sliced = false;
    if (continuing && complete) {
        const double gap = now - keyboard.readMs;
        Slice<Keys> pieces[kSlicesBuilt];
        int pieceCount = 1;
        pieces[0] = take;
        if (gap >= SliceGapMs && changeCount)
            pieceCount = BuildSlices(start, changes, changeCount, 0.0, gap, current, pieces);
        if (pieceCount > 1) InputDropCheck_Sliced(pieceCount);
        if (!sliceLateReads) { pieces[0] = take; pieceCount = 1; }
        sliced = pieceCount > 1 || !keyboard.slices.Empty();
        take = keyboard.slices.Take(pieces, pieceCount, gap < CatchUpGapMs);
    } else {
        keyboard.slices.Clear();
    }
    keyboard.readTick = tick;
    if (kInputDropCheck && !(continuing && complete)) {
        keyboard.presses.Reset();
        InputDropCheck_Events(InputDropDevice::Keyboard,
                              continuing ? InputDropWindow::Incomplete : InputDropWindow::AfterGap, 0, 0, -1,
                              keyboard.valid ? static_cast<uint32_t>(now - keyboard.readMs) : 0);
    }
    if (continuing && complete) {
        const Keys latched = Report(previous, take.anyDown, take.end);
        Keys shown = ResolveOpposites(latched, take.end, directionKeys);
        if (std::memcmp(shown.w, latched.w, sizeof(shown.w)))
            InputDropCheck_Restored(InputDropDevice::Keyboard);
        // A key's bounce as it was let go is not a tap (directions left out).
        // Only a read that kept a tap has one to look at: nearly none do.
        if (std::memcmp(shown.w, take.end.w, sizeof(shown.w))) {
            Keys blips = ReleaseBlips(keyboard.before, previous, shown, take.end);
            for (uint8_t key : directionKeys.key)
                if (key) blips.w[key >> 5] &= ~(1u << (key & 31));
            uint32_t blipCount = 0;
            for (uint32_t word : blips.w) blipCount += __builtin_popcount(word);
            if (blipCount) {
                shown &= ~blips;
                InputDropCheck_Blips(blipCount);
            }
        }
        const Keys merged = Merged(previous, take.allDown, take.end);
        uint32_t mergedCount = 0;
        for (uint32_t word : merged.w) mergedCount += __builtin_popcount(word);
        if (mergedCount) InputDropCheck_Merged(mergedCount);
        if (kInputDropCheck && sliced) {
            // Shown a read or more after it was pressed: not what the press
            // count follows.
            keyboard.presses.Reset();
        } else if (kInputDropCheck) {
            // The dropped tap is said by the count above, not as a press lost.
            const auto result = keyboard.presses.Finish(previous, latched, end);
            InputDropCheck_Events(InputDropDevice::Keyboard, InputDropWindow::Latched, result.presses,
                                  result.lost, result.firstLost, static_cast<uint32_t>(now - keyboard.readMs));
        }
        if (std::memcmp(shown.w, current.w, sizeof(shown.w))) {
            std::memcpy(held, shown.w, sizeof(shown.w));
            // Native tail: left/right Shift, Ctrl and Alt also set the generic key.
            const uint32_t sides = held[5] * 2 | held[5];
            held[0] |= (((sides & 2) * 2 | (sides & 8)) * 2 | (sides & 0x20)) << 13;
            for (unsigned i = 0; i < 8; ++i)
                if (shown.w[i] != current.w[i]) {
                    NoteRecovered("keyboard", shown.w[i], current.w[i]);
                    break;
                }
        }
    } else {
        end = current;
    }
    keyboard.before = continuing && complete ? previous : Keys{};
    keyboard.device = device;
    keyboard.valid = true;
    keyboard.end = end;
    keyboard.readMs = now;
    if (InputSuggest_Collecting()) {
        // For the input suggestion: the keys as the game is shown them.
        static InputSuggestKeyboardRead read;
        read.device = device;
        std::memcpy(read.shown.w, held, sizeof(read.shown.w));
        read.end = end;
        std::memcpy(read.keyOfOffset, vkTable, sizeof(read.keyOfOffset));
        InputSuggest_NoteKeyboardRead(read);
    }
}

void __fastcall KeyboardUpdateState(uintptr_t self, uint32_t* held)
{
    {
        LagDiagnosticScope diagnostic(LagMetric::KeyboardState);
        originalUpdateState(self, held);
    }
    LatchKeyboard(self, held);
}
} // namespace

void InputLatch_XInput(uint64_t slotBase, XInputState* state)
{
    if (status.load(std::memory_order_relaxed) != Status::Ready)
        return;
    const uint8_t index = *reinterpret_cast<const uint8_t*>(slotBase + SlotIndex);
    const uint32_t user = *reinterpret_cast<const uint32_t*>(slotBase + SlotDevice);
    if (index >= 4 || user >= XUSER_MAX_COUNT)
        return;
    const ULONGLONG now = GetTickCount64();
    if (now - lastUse[user].exchange(now, std::memory_order_relaxed) >= IdleMs)
        SetEvent(wakeEvent);
    const XInputState asRead = *state; // before anything the latch keeps is put in
    const double readMs = InputLatch_NowMs();
    // This read starts the next window; everything sampled since the last one closes this.
    const uint64_t sampled = windows[user].exchange(
        Sample(state->wButtons, state->bLeftTrigger, state->bRightTrigger), std::memory_order_relaxed);
    XSlot& slot = xslots[index];
    const bool continuing = slot.valid && slot.user == user && ContinueWindow(slot.readMs, readMs, InputLatch_StaleMs());
    const int threshold = *reinterpret_cast<const int16_t*>(slotBase + SlotStickThreshold);
    stickThreshold[user].store(threshold, std::memory_order_relaxed);
    const uint32_t stickSampled = stickAny[user].exchange(0, std::memory_order_relaxed);
    const uint32_t stick = threshold > 0 ? StickDirections(state->sThumbLX, state->sThumbLY, threshold) : 0;
    // A flick of the stick out and back since the last read is shown: the axis
    // is put past the threshold for this read.
    uint32_t stickKept = 0;
    if (continuing) {
        const StickTaps taps = MissedStick(slot.stickBefore, slot.stick, stickSampled, stick);
        stickKept = taps.missed & ~taps.afterOpposite;
        InputDropCheck_Stick(false, stick & ~slot.stick, taps.missed, taps.afterOpposite);
        if (stickKept & 0x10000) state->sThumbLY = 32767;
        if (stickKept & 0x40000) state->sThumbLY = -32767;
        if (stickKept & 0x20000) state->sThumbLX = 32767;
        if (stickKept & 0x80000) state->sThumbLX = -32767;
        if (stickKept) NoteRecovered("XInput left stick", stick | stickKept, stick);
    }
    const uint32_t stickBefore = continuing ? slot.stick : 0;
    uint16_t latched = state->wButtons;
    uint32_t blips = 0; // taps not kept: a button's bounce as it was let go
    const uint8_t triggerThreshold = *reinterpret_cast<const uint8_t*>(slotBase + SlotTriggerThreshold);
    // The changes the poller saw since the last read, with their times.
    Change<uint32_t> changes[XChangeRing];
    int changeCount = 0;
    {
        const uint32_t written = xchangesWritten[user].load(std::memory_order_acquire);
        uint32_t read = xchangesRead[user];
        if (written - read <= XChangeRing && continuing)
            for (; read != written; ++read) {
                const XChange& change = xchanges[user][read % XChangeRing];
                changes[changeCount++] = {change.ms - slot.readMs,
                                          XMask(change.buttons, change.left, change.right, triggerThreshold)};
            }
        xchangesRead[user] = written;
    }
    const uint32_t readMask = XMask(asRead.wButtons, asRead.bLeftTrigger, asRead.bRightTrigger,
                                    triggerThreshold);
    bool sliced = false;
    if (continuing) {
        XWindow window = Unpack(Merge(sampled, state->wButtons, state->bLeftTrigger,
                                      state->bRightTrigger));
        const uint8_t threshold = triggerThreshold;
        // The pad as this read shows it: as it is, or as the oldest piece of
        // a late read's window left it.
        uint16_t nowButtons = state->wButtons;
        uint8_t nowLeft = state->bLeftTrigger, nowRight = state->bRightTrigger;
        {
            const double gap = readMs - slot.readMs;
            Slice<uint32_t> pieces[kSlicesBuilt];
            int pieceCount = 1;
            pieces[0] = {window.anyDown | (window.maxLeft > threshold ? XLeft : 0u) |
                             (window.maxRight > threshold ? XRight : 0u),
                         window.allDown | (window.minLeft > threshold ? XLeft : 0u) |
                             (window.minRight > threshold ? XRight : 0u),
                         readMask};
            const Slice<uint32_t> whole = pieces[0];
            if (gap >= SliceGapMs && changeCount)
                pieceCount = BuildSlices(xslotRead[index], changes, changeCount, 0.0, gap, readMask, pieces);
            if (pieceCount > 1) InputDropCheck_Sliced(pieceCount);
            if (!sliceLateReads) { pieces[0] = whole; pieceCount = 1; }
            sliced = pieceCount > 1 || !xslotSlices[index].Empty();
            const Slice<uint32_t> take = xslotSlices[index].Take(pieces, pieceCount, gap < CatchUpGapMs);
            if (sliced) {
                nowButtons = static_cast<uint16_t>(take.end);
                nowLeft = XTrigger(take.end & XLeft, state->bLeftTrigger, threshold);
                nowRight = XTrigger(take.end & XRight, state->bRightTrigger, threshold);
                window.anyDown = static_cast<uint16_t>(take.anyDown);
                window.allDown = static_cast<uint16_t>(take.allDown);
                window.maxLeft = (take.anyDown & XLeft) ? XTrigger(true, nowLeft, threshold) : nowLeft;
                window.maxRight = (take.anyDown & XRight) ? XTrigger(true, nowRight, threshold) : nowRight;
                window.minLeft = (take.allDown & XLeft) ? nowLeft : XTrigger(false, nowLeft, threshold);
                window.minRight = (take.allDown & XRight) ? nowRight : XTrigger(false, nowRight, threshold);
            }
        }
        latched = Report<uint16_t>(slot.buttons, window.anyDown, nowButtons);
        const uint16_t bounced = ReleaseBlips<uint16_t>(slot.buttonsBefore, slot.buttons, latched,
                                                        nowButtons) & ~XINPUT_DPAD;
        const uint16_t buttons = ResolveOpposites(latched, nowButtons) & ~bounced;
        const bool leftBounced = TriggerReleaseBlip(slot.leftBefore, slot.left, nowLeft,
                                                    window.maxLeft, threshold);
        const bool rightBounced = TriggerReleaseBlip(slot.rightBefore, slot.right, nowRight,
                                                     window.maxRight, threshold);
        const uint8_t left = leftBounced ? nowLeft
            : ReportTrigger(slot.left, nowLeft, window.maxLeft, threshold);
        const uint8_t right = rightBounced ? nowRight
            : ReportTrigger(slot.right, nowRight, window.maxRight, threshold);
        blips = bounced | (leftBounced ? 1u << 16 : 0) | (rightBounced ? 1u << 17 : 0);
        if (blips) InputDropCheck_Blips(__builtin_popcount(blips));
        // Let go and pressed again since the last read: kept down, and counted.
        const uint32_t merged =
            __builtin_popcount(Merged<uint16_t>(slot.buttons, window.allDown, nowButtons)) +
            (slot.left > threshold && nowLeft > threshold && window.minLeft <= threshold) +
            (slot.right > threshold && nowRight > threshold && window.minRight <= threshold);
        if (merged) InputDropCheck_Merged(merged);
        if (buttons != state->wButtons || left != state->bLeftTrigger || right != state->bRightTrigger) {
            NoteRecovered("XInput", buttons | left << 16 | right << 24,
                          state->wButtons | state->bLeftTrigger << 16 | state->bRightTrigger << 24);
            state->wButtons = buttons;
            state->bLeftTrigger = left;
            state->bRightTrigger = right;
        }
    }
    const uint16_t buttonsBefore = continuing ? slot.buttons : 0;
    const uint8_t leftBefore = continuing ? slot.left : 0, rightBefore = continuing ? slot.right : 0;
    slot = {true, user, state->wButtons, state->bLeftTrigger, state->bRightTrigger, readMs,
            stick | stickKept, stickBefore, buttonsBefore, leftBefore, rightBefore};
    xslotRead[index] = readMask;
    if (!continuing) xslotSlices[index].Clear();
    // A read that shows a late window's piece is not followed by the check:
    // what it shows was pressed a read or more ago.
    InputDropCheck_Read(user, triggerThreshold,
                        asRead.wButtons, asRead.bLeftTrigger, asRead.bRightTrigger,
                        state->wButtons, state->bLeftTrigger, state->bRightTrigger,
                        readMs, continuing && !sliced, latched & ~state->wButtons & XINPUT_DPAD, blips);
}

static bool SliceLateReads() { return sliceLateReads; }

void InputLatch_SetDirectionKeys(const uint8_t keys[4])
{
    std::memcpy(directionKeys.key, keys, sizeof(directionKeys.key));
}

void InputLatch_Init()
{
    for (auto& window : windows)
        window.store(EmptyWindow, std::memory_order_relaxed);
    char settings[MAX_PATH] = {};
    LaunchMenuUtils::GetSettingsPath(settings, sizeof(settings));
    sliceLateReads = settings[0] && GetPrivateProfileIntA("Input", "SliceLateReads", 0, settings) != 0;
    if (sliceLateReads)
        HookLog("Input latch: late reads are shown a frame at a time ([Input] SliceLateReads=1)\n");
    const struct { uintptr_t address; void* hook; void** original; const char* name; } hooks[] = {
        {CnvWinPadAddress, (void*)&CnvWinPad, (void**)&originalCnvWinPad, "DirectInput pad"},
        {KeyboardUpdateStateAddress, (void*)&KeyboardUpdateState, (void**)&originalUpdateState, "keyboard"},
    };
    for (const auto& hook : hooks) {
        MH_STATUS result = GameplayHooks_Create((void*)_addr(hook.address), hook.hook, hook.original);
        if (result == MH_OK)
            result = GameplayHooks_QueueEnable((void*)_addr(hook.address));
        if (result != MH_OK)
            HookLog("Input latch: %s hook failed (%d)\n", hook.name, (int)result);
    }

    // Pinned like XInput discovery: detach never joins a thread that may be in a driver call.
    HMODULE self = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCSTR>(&InputLatch_Init), &self) ||
        !(wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr))) {
        status.store(Status::Failed);
        return;
    }
    HANDLE thread = CreateThread(nullptr, 0, Poller, nullptr, 0, nullptr);
    if (!thread) {
        status.store(Status::Failed);
        HookLog("Input latch: XInput poller thread failed; XInput pads are read once per frame\n");
        return;
    }
    CloseHandle(thread);
}

void InputLatch_WakePoller()
{
    if (wakeEvent)
        SetEvent(wakeEvent);
}

void InputLatch_Stop()
{
    status.store(Status::Stopped);
    if (wakeEvent)
        SetEvent(wakeEvent);
}
