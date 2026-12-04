#include "../pch.h"
#include "input_latch.h"
#include "input_latch_logic.h"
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

namespace {
// Native layout (Ghidra, umvc3.exe.unpacked.exe; see doc/pad.md).
constexpr uintptr_t CnvWinPadAddress = 0x1405108E0;        // sPad::cnvWinPad(sPad*, Pad*)
constexpr uintptr_t KeyboardUpdateStateAddress = 0x1406AA1B0; // sKeyboard::updateState(this, held)
constexpr uintptr_t SlotIndex = 0x0A, SlotDevice = 0x18, SlotTriggerThreshold = 0x1D;
constexpr uintptr_t SlotDiButtons = 0x1D0;   // DIJOYSTATE2::rgbButtons in the slot's state copy
constexpr uintptr_t PadDiDevices = 0xBF0;    // sPad: four IDirectInputDevice8 pointers
constexpr uintptr_t KeyboardVkTable = 0x38, KeyboardPrevious = 0x158, KeyboardDevice = 0xA40;
constexpr DWORD DiButtonOffset = 0x30;       // DIJOFS_BUTTON0 in c_dfDIJoystick2
constexpr unsigned DiButtons = 32;           // cnvWinPad reads buttons 0..30 as digital

// A read more than this after the previous one starts a new window: what
// happened while nothing was reading (loading, unfocused) is not replayed.
constexpr ULONGLONG StaleMs = 200;
// The poller stops reading a user the game has not read for this long.
constexpr ULONGLONG IdleMs = 1000;
constexpr DWORD BufferEvents = 128;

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

// Driver calls and window merges only: never game memory or hook trampolines,
// so it can outlive a Normal Launch disable or process detach safely.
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
        for (DWORD user = 0; user < XUSER_MAX_COUNT; ++user) {
            if (now - lastUse[user].load(std::memory_order_relaxed) >= IdleMs)
                continue;
            active = true;
            XINPUT_STATE state;
            if (getState(user, &state) != ERROR_SUCCESS)
                continue;
            const auto& pad = state.Gamepad;
            uint64_t window = windows[user].load(std::memory_order_relaxed);
            while (!windows[user].compare_exchange_weak(window,
                       Merge(window, pad.wButtons, pad.bLeftTrigger, pad.bRightTrigger),
                       std::memory_order_relaxed)) {
            }
        }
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
    ULONGLONG tick;
};
XSlot xslots[4];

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

// Calls onEvent(offset, down) for each buffered transition, oldest first.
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
            onEvent(events[i].dwOfs, (events[i].dwData & 0x80) != 0);
        if (count < std::size(events))
            return complete;
    }
    return false; // Still more: something is flooding the buffer.
}

struct DSlot {
    IDirectInputDevice8A* device;
    IDirectInputDevice8A* refused;
    bool valid;
    uint32_t shown, end;
    ULONGLONG tick;
};
DSlot dslots[4];

using CnvWinPadFn = void(__fastcall*)(uintptr_t, uintptr_t);
CnvWinPadFn originalCnvWinPad = nullptr;

void __fastcall CnvWinPad(uintptr_t pad, uintptr_t slot)
{
    const uint8_t index = *reinterpret_cast<const uint8_t*>(slot + SlotIndex);
    const uint32_t deviceIndex = *reinterpret_cast<const uint32_t*>(slot + SlotDevice);
    auto* device = deviceIndex < 4
        ? *reinterpret_cast<IDirectInputDevice8A**>(pad + PadDiDevices + deviceIndex * 8) : nullptr;
    if (index < 4 && device) {
        auto* buttons = reinterpret_cast<uint8_t*>(slot + SlotDiButtons);
        uint32_t current = 0;
        for (unsigned i = 0; i < DiButtons; ++i)
            if (buttons[i] > 0x20) current |= 1u << i;
        const ULONGLONG now = GetTickCount64();
        DSlot& state = dslots[index];
        const bool continuing = state.valid && state.device == device && now - state.tick < StaleMs;
        EventWindow<uint32_t> window;
        window.Begin(continuing ? state.end : current);
        const bool complete = Drain(device, state.refused, "DirectInput pad",
            [&](DWORD offset, bool down) {
                if (offset - DiButtonOffset < DiButtons)
                    window.Event(1u << (offset - DiButtonOffset), down);
            });
        uint32_t end = window.Finish(current);
        uint32_t shown = current;
        if (continuing && complete)
            shown = Report(state.shown, window.anyDown, window.allDown);
        else
            end = current;
        if (shown != current) {
            for (unsigned i = 0; i < DiButtons; ++i)
                if ((shown ^ current) >> i & 1)
                    buttons[i] = (shown >> i & 1) ? 0x80 : 0;
            NoteRecovered("DirectInput", shown, current);
        }
        state.device = device;
        state.valid = true;
        state.shown = shown;
        state.end = end;
        state.tick = now;
    }
    originalCnvWinPad(pad, slot);
}

struct KState {
    IDirectInputDevice8A* device;
    IDirectInputDevice8A* refused;
    bool valid;
    Keys end;
    ULONGLONG tick;
};
KState keyboard{};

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
    const ULONGLONG now = GetTickCount64();
    const bool continuing = keyboard.valid && keyboard.device == device && now - keyboard.tick < StaleMs;
    EventWindow<Keys> window;
    window.Begin(continuing ? keyboard.end : current);
    const bool complete = Drain(device, keyboard.refused, "keyboard",
        [&](DWORD offset, bool down) {
            const uint8_t vk = offset < 256 ? vkTable[offset] : 0;
            if (vk)
                window.Event(Keys::Bit(vk), down);
        });
    Keys end = window.Finish(current);
    if (continuing && complete) {
        const Keys shown = Report(previous, window.anyDown, window.allDown);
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
    keyboard.device = device;
    keyboard.valid = true;
    keyboard.end = end;
    keyboard.tick = now;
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
    // This read starts the next window; everything sampled since the last one closes this.
    const uint64_t sampled = windows[user].exchange(
        Sample(state->wButtons, state->bLeftTrigger, state->bRightTrigger), std::memory_order_relaxed);
    XSlot& slot = xslots[index];
    if (slot.valid && slot.user == user && now - slot.tick < StaleMs) {
        const XWindow window = Unpack(Merge(sampled, state->wButtons, state->bLeftTrigger,
                                            state->bRightTrigger));
        const uint8_t threshold = *reinterpret_cast<const uint8_t*>(slotBase + SlotTriggerThreshold);
        const uint16_t buttons = Report<uint16_t>(slot.buttons, window.anyDown, window.allDown);
        const uint8_t left = ReportTrigger(slot.left, state->bLeftTrigger, window.maxLeft,
                                           window.minLeft, threshold);
        const uint8_t right = ReportTrigger(slot.right, state->bRightTrigger, window.maxRight,
                                            window.minRight, threshold);
        if (buttons != state->wButtons || left != state->bLeftTrigger || right != state->bRightTrigger) {
            NoteRecovered("XInput", buttons | left << 16 | right << 24,
                          state->wButtons | state->bLeftTrigger << 16 | state->bRightTrigger << 24);
            state->wButtons = buttons;
            state->bLeftTrigger = left;
            state->bRightTrigger = right;
        }
    }
    slot = {true, user, state->wButtons, state->bLeftTrigger, state->bRightTrigger, now};
}

void InputLatch_Init()
{
    for (auto& window : windows)
        window.store(EmptyWindow, std::memory_order_relaxed);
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

void InputLatch_Stop()
{
    status.store(Status::Stopped);
    if (wakeEvent)
        SetEvent(wakeEvent);
}
