#include "../pch.h"
#include "xinput_discovery.h"
#include "gameplay_hooks.h"
#include "lag_diagnostics.h"
#include "mk10utils.h"
#include <XInput.h>
#include <atomic>
#include <cstdio>
#include <iterator>

extern void HookLog(const char* fmt, ...);

namespace {
using StateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
using CapsFn = DWORD(WINAPI*)(DWORD, DWORD, XINPUT_CAPABILITIES*);
using DetectFn = uint8_t(__fastcall*)(uintptr_t, uint32_t, uint32_t);
StateFn originalState = nullptr;
CapsFn originalCaps = nullptr;
DetectFn originalDetect = nullptr;

enum class WorkerStatus { Starting, Ready, Failed, Stopped };
std::atomic<WorkerStatus> workerStatus{WorkerStatus::Starting};
HANDLE wakeEvent = nullptr;
SRWLOCK cacheLock = SRWLOCK_INIT;
constexpr ULONGLONG CacheLifetimeMs = 1000;
struct Sample {
    XINPUT_STATE state{};
    XINPUT_CAPABILITIES caps{};
    DWORD stateResult = ERROR_DEVICE_NOT_CONNECTED;
    DWORD capsResult = ERROR_DEVICE_NOT_CONNECTED;
    ULONGLONG completed = 0;
    bool valid = false;
    uint32_t generation = 0;
};
struct Entry {
    Sample sample;
    bool pending = false;
};
Entry cache[XUSER_MAX_COUNT];
std::atomic<uint32_t> generations[XUSER_MAX_COUNT]{};
thread_local Sample discovery[XUSER_MAX_COUNT];
thread_local bool inDiscovery = false;

// A PlayStation pad without Steam Input is a DirectInput device, and the game
// stops looking for those the first time it finds none. sPad::redetectSlot
// clears the DirectInput bit (0x10) of the flags it was given when
// sPad::initJoyPad finds nothing (0x140514AC8) and stores them back in the
// slot (slot+0x10, sPad+0x68+index*0x2E0, at 0x140514AD5); readPad passes
// the stored flags to the next attempt. The constructor starts every slot
// with 0x18, so the empty slots drop the bit at startup, and the slot of a pad
// that is pulled drops it on its first search after: from then on only XInput
// is looked for, and a DirectInput pad comes back only with a restart.
// initJoyPad enumerates attached devices afresh each time and the close
// releases the old device, so all that is missing is the attempt.
//
// The attempt is dear (two EnumDevices passes on the game thread, each with a
// WMI query per controller it lists), so it is given back only when a joystick
// or gamepad XInput does not serve was plugged in, and only to the slot that
// searches:
// readPad (0x140514B90) redetects an empty slot only when every slot below it
// has a device, so the lowest empty slot is the one that calls. The device
// list is read on the worker, because under Wine reading it reopens every
// mouse, keyboard and HID device (win32u rawinput_update_device_list).
//
// An XInput pad must not cost a search. In a 0.6.107 log of 2026-12-21 every
// pull of one froze the game twice for 0.3 s, one second apart: once for the
// bit its slot still had (a search that ends with an XInput pad leaves the bit
// set, and it is spent when the pad goes), once for the change in the list.
constexpr uint32_t SlotFlagsOffset = 0x68;
constexpr uint32_t SearchDirectInput = 0x10;
constexpr uint8_t DirectInputKind = 2;
constexpr uint8_t FirstXInputKind = 4;
constexpr ULONGLONG PadListIntervalMs = 1000;
std::atomic<bool> padListRequested{false}; // game thread asks, worker lists
std::atomic<bool> padsChanged{false};      // worker found a new pad, game thread takes it
std::atomic<bool> rescanRequested{false};  // the lobby asks for a search whatever the list says
ULONGLONG lastPadListRequest = 0;          // game thread only
bool newPadUnsearched = false;             // game thread only: padsChanged taken, not yet looked for

// Worker only. XInput pads have "IG_" in their device path. The game's own
// DirectInput search leaves those out (0x140510220 looks for the same mark).
// A path that cannot be read counts as a pad DirectInput may have.
bool IsXInputDevice(HANDLE device)
{
    wchar_t path[512] = {};
    UINT size = static_cast<UINT>(std::size(path)); // characters for this query
    const UINT got = GetRawInputDeviceInfoW(device, RIDI_DEVICENAME, path, &size);
    if (got == 0 || got == static_cast<UINT>(-1)) return false;
    path[std::size(path) - 1] = 0;
    for (const wchar_t* at = path; *at; ++at)
        if ((at[0] == L'I' || at[0] == L'i') && (at[1] == L'G' || at[1] == L'g') && at[2] == L'_')
            return true;
    return false;
}

// Worker only. True when there is a joystick or gamepad for DirectInput that
// was not there last time; the first listing only records them. A pad that
// went away is no reason to search.
bool NewDirectInputPad()
{
    static bool known = false;
    static RAWINPUTDEVICELIST devices[128];
    static HANDLE pads[std::size(devices)];
    static HANDLE lastPads[std::size(devices)];
    static UINT lastPadCount = 0;
    static UINT lastOverflow = 0;
    UINT count = static_cast<UINT>(std::size(devices));
    const UINT listed = GetRawInputDeviceList(devices, &count, sizeof(RAWINPUTDEVICELIST));
    bool found = false;
    if (listed == static_cast<UINT>(-1)) {
        // More than fit: count now holds how many there are, of any kind.
        found = count != lastOverflow;
        lastOverflow = count;
    } else {
        lastOverflow = 0;
        UINT padCount = 0;
        for (UINT i = 0; i < listed; ++i) {
            if (devices[i].dwType != RIM_TYPEHID) continue;
            RID_DEVICE_INFO info{};
            info.cbSize = sizeof(info);
            UINT size = sizeof(info);
            const UINT got = GetRawInputDeviceInfoW(devices[i].hDevice, RIDI_DEVICEINFO, &info, &size);
            if (got == 0 || got == static_cast<UINT>(-1)) continue;
            // Generic desktop joystick (4) or gamepad (5): a headset or a
            // mouse receiver is not something DirectInput would hand the game.
            if (info.hid.usUsagePage != 1 || (info.hid.usUsage != 4 && info.hid.usUsage != 5))
                continue;
            // Handles are not reused at once, so a pad pulled and put back
            // is a new one even when the count is the same.
            const HANDLE pad = devices[i].hDevice;
            bool seen = false;
            for (UINT last = 0; last < lastPadCount && !seen; ++last)
                seen = lastPads[last] == pad;
            if (!seen && !IsXInputDevice(pad))
                found = true;
            pads[padCount++] = pad;
        }
        for (UINT i = 0; i < padCount; ++i)
            lastPads[i] = pads[i];
        lastPadCount = padCount;
    }
    const bool first = !known;
    known = true;
    return found && !first;
}

// No lock is held across a driver call. Only this worker performs discovery I/O.
DWORD WINAPI Worker(void*)
{
    HMODULE xinput = LoadLibraryW(L"XINPUT1_3.dll");
    auto getState = xinput ? reinterpret_cast<StateFn>(GetProcAddress(xinput, "XInputGetState")) : nullptr;
    auto getCaps = xinput ? reinterpret_cast<CapsFn>(GetProcAddress(xinput, "XInputGetCapabilities")) : nullptr;
    WorkerStatus expected = WorkerStatus::Starting;
    workerStatus.compare_exchange_strong(expected,
        getState && getCaps ? WorkerStatus::Ready : WorkerStatus::Failed);
    if (!getState || !getCaps)
        HookLog("XInput discovery: backend unavailable; using native discovery\n");
    while (workerStatus.load() == WorkerStatus::Ready) {
        if (WaitForSingleObject(wakeEvent, INFINITE) != WAIT_OBJECT_0)
            break;
        if (padListRequested.exchange(false) && NewDirectInputPad())
            padsChanged.store(true);
        for (DWORD user = 0; user < XUSER_MAX_COUNT; ++user) {
            if (workerStatus.load() != WorkerStatus::Ready)
                break;
            AcquireSRWLockExclusive(&cacheLock);
            const bool requested = cache[user].pending;
            ReleaseSRWLockExclusive(&cacheLock);
            if (!requested)
                continue;
            Sample result;
            result.generation = generations[user].load();
            {
                const uint64_t start = LAG_BACKEND_TIMING_ENABLED
                    ? LagDiagnostics_Begin(LagMetric::XInputDiscoveryState) : 0;
                result.stateResult = getState(user, &result.state);
                LagDiagnostics_End(LagMetric::XInputDiscoveryState, start);
            }
            if (result.stateResult == ERROR_SUCCESS && workerStatus.load() == WorkerStatus::Ready) {
                const uint64_t start = LAG_BACKEND_TIMING_ENABLED
                    ? LagDiagnostics_Begin(LagMetric::XInputDiscoveryCaps) : 0;
                result.capsResult = getCaps(user, XINPUT_FLAG_GAMEPAD, &result.caps);
                LagDiagnostics_End(LagMetric::XInputDiscoveryCaps, start);
            }
            result.completed = GetTickCount64();
            result.valid = true;
            AcquireSRWLockExclusive(&cacheLock);
            cache[user].sample = result;
            cache[user].pending = false;
            ReleaseSRWLockExclusive(&cacheLock);
        }
    }
    expected = WorkerStatus::Ready;
    workerStatus.compare_exchange_strong(expected, WorkerStatus::Failed);
    if (xinput)
        FreeLibrary(xinput);
    return 0;
}

bool PrepareSnapshot(uintptr_t pad)
{
    // Match redetectSlot's exclusion of XInput users owned by active native slots.
    bool assigned[XUSER_MAX_COUNT]{};
    for (unsigned slot = 0; slot < XUSER_MAX_COUNT; ++slot) {
        const auto* entry = reinterpret_cast<const uint8_t*>(pad + 0x58 + slot * 0x2E0);
        const uint32_t user = *reinterpret_cast<const uint32_t*>(entry + 0x18);
        if (entry[8] == 1 && entry[0xB] >= 4 && user < XUSER_MAX_COUNT)
            assigned[user] = true;
    }
    // A cache publication must never stall the frame either.
    if (!TryAcquireSRWLockExclusive(&cacheLock))
        return false;
    const ULONGLONG now = GetTickCount64();
    bool ready = true;
    bool wake = false;
    for (unsigned user = 0; user < XUSER_MAX_COUNT; ++user) {
        discovery[user] = {};
        if (assigned[user])
            continue;
        auto& entry = cache[user];
        if (entry.sample.valid && entry.sample.generation == generations[user].load() &&
            now - entry.sample.completed < CacheLifetimeMs) {
            discovery[user] = entry.sample;
        } else {
            ready = false;
            if (!entry.pending) {
                entry.pending = true;
                wake = true;
            }
        }
    }
    ReleaseSRWLockExclusive(&cacheLock);
    if (wake)
        SetEvent(wakeEvent);
    return ready;
}

// A pad slot asked for the state of XInput user 18 in the middle of a match,
// and the call ended in XINPUT1_3.dll copying a state to address 0x12: with
// Steam's overlay between the game and XInput, the number arrived as the
// output pointer (0.6.11 crash capture, 2026-11-29; XInput 9.18.944's
// XInputGetState was read to place the fault). XInput has four users. Any
// other number is answered here as "not connected", which is what the game
// closes the slot and looks for the controller again on. What put that
// number in the slot (sPad slot +0x18) is not known; the line says what the
// slot held.
bool ValidUser(DWORD user)
{
    if (user < XUSER_MAX_COUNT) return true;
    static std::atomic<int> reported{0};
    if (reported.fetch_add(1) < 8) {
        const uintptr_t pad = *reinterpret_cast<const uintptr_t*>(_addr(0x140E174B8));
        char slots[160] = {};
        size_t used = 0;
        for (unsigned slot = 0; pad && slot < XUSER_MAX_COUNT && used < sizeof(slots); ++slot) {
            const auto* entry = reinterpret_cast<const uint8_t*>(pad + 0x58 + slot * 0x2E0);
            const int wrote = snprintf(slots + used, sizeof(slots) - used,
                " | slot %u active=%u kind=%u index=%u", slot, entry[8], entry[0xB],
                *reinterpret_cast<const uint32_t*>(entry + 0x18));
            if (wrote > 0) used += static_cast<size_t>(wrote);
        }
        HookLog("Input: a pad slot asked for XInput user %lu, which does not exist; answered "
                "\"not connected\"%s\n", static_cast<unsigned long>(user), slots);
    }
    return false;
}

DWORD WINAPI ReadState(DWORD user, XINPUT_STATE* state)
{
    if (!ValidUser(user)) return ERROR_DEVICE_NOT_CONNECTED;
    if (inDiscovery) {
        if (user >= XUSER_MAX_COUNT)
            return ERROR_DEVICE_NOT_CONNECTED;
        const auto& sample = discovery[user];
        if (sample.stateResult == ERROR_SUCCESS)
            *state = sample.state;
        return sample.stateResult;
    }
    DWORD result;
    if constexpr (LAG_BACKEND_TIMING_ENABLED) {
        LagDiagnosticScope timing(LagMetric::XInputState);
        result = originalState(user, state);
    } else {
        result = originalState(user, state);
    }
    if (result != ERROR_SUCCESS && user < XUSER_MAX_COUNT)
        ++generations[user];
    return result;
}

DWORD WINAPI ReadCaps(DWORD user, DWORD flags, XINPUT_CAPABILITIES* caps)
{
    if (inDiscovery && flags == XINPUT_FLAG_GAMEPAD) {
        if (user >= XUSER_MAX_COUNT)
            return ERROR_DEVICE_NOT_CONNECTED;
        const auto& sample = discovery[user];
        if (sample.capsResult == ERROR_SUCCESS)
            *caps = sample.caps;
        return sample.capsResult;
    }
    return originalCaps(user, flags, caps);
}

uint8_t SlotKind(uintptr_t pad, uint32_t slot)
{
    return *reinterpret_cast<const uint8_t*>(pad + 0x63 + slot * 0x2E0);
}

// Game thread, for the empty slot that is asking (the lowest empty one).
void SearchDirectInputAgain(uintptr_t pad, uint32_t slot, uint32_t& flags)
{
    const ULONGLONG now = GetTickCount64();
    if (now - lastPadListRequest >= PadListIntervalMs) {
        lastPadListRequest = now;
        padListRequested.store(true);
        if (wakeEvent)
            SetEvent(wakeEvent);
    }
    const bool newPad = padsChanged.exchange(false);
    const bool rescan = rescanRequested.exchange(false);
    if (!newPad && !rescan)
        return;
    if (newPad)
        newPadUnsearched = true;
    // Stored as well as passed: this call can be inside the game's one second
    // between attempts, or waiting for the XInput snapshot.
    *reinterpret_cast<uint32_t*>(pad + SlotFlagsOffset + slot * 0x2E0) |= SearchDirectInput;
    flags |= SearchDirectInput;
    static int logged = 0;
    if (logged < 16) {
        ++logged;
        HookLog("Input: controller rescan; pad slot %u looks for "
                "DirectInput pads again\n", slot);
    }
}

// A slot an XInput pad holds owes no search. The game leaves the bit set there
// (from the start of the game, or from a search XInput answered) and would
// spend it in the frame the pad is pulled. Slots 0..3 are looked at whenever an
// empty one asks, which with fewer than four pads is every frame.
void DropSearchesOfXInputSlots(uintptr_t pad)
{
    for (uint32_t slot = 0; slot < XUSER_MAX_COUNT; ++slot)
        if (SlotKind(pad, slot) >= FirstXInputKind)
            *reinterpret_cast<uint32_t*>(pad + SlotFlagsOffset + slot * 0x2E0) &= ~SearchDirectInput;
}

// A search that found a DirectInput pad says nothing about a second one that
// was plugged with it (a hub): the slot that is now the lowest empty one gets
// one search too, which ends the chain when it finds nothing. The same goes
// for a new DirectInput pad when XInput filled the slot that was to find it.
void SearchNextSlot(uintptr_t pad, uint32_t slot, uint32_t flags)
{
    if (!(flags & SearchDirectInput))
        return;
    const uint8_t kind = SlotKind(pad, slot);
    const bool filledByXInput = kind >= FirstXInputKind;
    const bool next = kind == DirectInputKind || (filledByXInput && newPadUnsearched);
    if (!filledByXInput)
        newPadUnsearched = false;
    if (!next)
        return;
    for (uint32_t other = 0; other < XUSER_MAX_COUNT; ++other) {
        if (SlotKind(pad, other) != 0)
            continue;
        *reinterpret_cast<uint32_t*>(pad + SlotFlagsOffset + other * 0x2E0) |= SearchDirectInput;
        return;
    }
}

uint8_t __fastcall Redetect(uintptr_t pad, uint32_t slot, uint32_t flags)
{
    if (!GameplayHooks_IsActive() || slot >= XUSER_MAX_COUNT || SlotKind(pad, slot) != 0)
        return originalDetect(pad, slot, flags);
    DropSearchesOfXInputSlots(pad);
    SearchDirectInputAgain(pad, slot, flags);
    const auto status = workerStatus.load();
    uint8_t found;
    if (status == WorkerStatus::Starting || status == WorkerStatus::Ready) {
        if (status == WorkerStatus::Starting || !PrepareSnapshot(pad))
            return 0;
        // Keep native slot assignment, subtype mapping and DirectInput fallback.
        // The snapshot stays coherent for both API calls throughout this dispatch.
        struct Scope {
            bool previous = inDiscovery;
            Scope() { inDiscovery = true; }
            ~Scope() { inDiscovery = previous; }
        } scope;
        if constexpr (LAG_BACKEND_TIMING_ENABLED) {
            LagDiagnosticScope timing(LagMetric::PadDetect);
            found = originalDetect(pad, slot, flags);
        } else {
            found = originalDetect(pad, slot, flags);
        }
    } else {
        found = originalDetect(pad, slot, flags);
    }
    SearchNextSlot(pad, slot, flags);
    return found;
}
}

void XInputDiscovery_RequestRescan()
{
    for (auto& generation : generations) ++generation;
    rescanRequested.store(true);
}

void XInputDiscovery_Init()
{
    // All three hooks are created before any are queued, so a create failure
    // cannot enable cached discovery without intercepting its API calls.
    const struct { uintptr_t address; void* hook; void** original; } hooks[] = {
        {0x140514950, (void*)&Redetect, (void**)&originalDetect},
        {0x1409981C1, (void*)&ReadState, (void**)&originalState},
        {0x1409981E5, (void*)&ReadCaps, (void**)&originalCaps},
    };
    for (const auto& hook : hooks) {
        if (GameplayHooks_Create((void*)_addr(hook.address), hook.hook, hook.original) != MH_OK) {
            workerStatus.store(WorkerStatus::Failed);
            HookLog("XInput discovery: could not create hook at 0x%llX\n",
                    (unsigned long long)hook.address);
            return;
        }
    }
    for (const auto& hook : hooks)
        if (GameplayHooks_QueueEnable((void*)_addr(hook.address)) != MH_OK) {
            workerStatus.store(WorkerStatus::Failed);
            return;
        }

    // Pin before starting: detach must not join a potentially blocked driver call
    // under the loader lock. The worker owns no game objects or hook trampolines.
    HMODULE self = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCSTR>(&XInputDiscovery_Init), &self) ||
        !(wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr))) {
        workerStatus.store(WorkerStatus::Failed);
        return;
    }
    HANDLE thread = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
    if (!thread) {
        workerStatus.store(WorkerStatus::Failed);
        CloseHandle(wakeEvent);
        wakeEvent = nullptr;
        return;
    }
    CloseHandle(thread);
    // Event storage is process-lifetime, including after a nonblocking Stop.
}

void XInputDiscovery_Stop()
{
    workerStatus.store(WorkerStatus::Stopped);
    if (wakeEvent)
        SetEvent(wakeEvent);
}
