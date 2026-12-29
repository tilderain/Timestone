"""Exercise production discovery/cache/worker code against deterministic Win32 mocks."""

from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

MOCKS = r'''
#include <atomic>
#include <cassert>
#include <cstdio>
#include <iterator>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <vector>
#define WINAPI
#define __fastcall
using DWORD = uint32_t;
using ULONGLONG = uint64_t;
using HANDLE = void*;
using HMODULE = void*;
using LPCSTR = const char*;
using SRWLOCK = bool;
#define SRWLOCK_INIT false
constexpr DWORD XUSER_MAX_COUNT = 4, XINPUT_FLAG_GAMEPAD = 1;
struct GUID { uint32_t Data1; uint16_t Data2, Data3; uint8_t Data4[8]; };
using std::memcmp;
struct LARGE_INTEGER { int64_t QuadPart; };
constexpr DWORD ERROR_SUCCESS = 0, ERROR_DEVICE_NOT_CONNECTED = 1167;
constexpr DWORD WAIT_OBJECT_0 = 0, INFINITE = 0xffffffff;
constexpr int COINIT_MULTITHREADED = 0;
long CoInitializeEx(void*, int) { return 0; }
constexpr int FALSE = 0, MH_OK = 0;
constexpr int GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS = 4, GET_MODULE_HANDLE_EX_FLAG_PIN = 1;
struct XINPUT_STATE { DWORD dwPacketNumber; uint8_t Gamepad[12]; };
struct XINPUT_CAPABILITIES { uint8_t Type, SubType; uint16_t Flags; uint8_t rest[16]; };
enum class LagMetric { InputWmi, XInputState, PadDetect, XInputDiscoveryState, XInputDiscoveryCaps };
constexpr bool LAG_BACKEND_TIMING_ENABLED = TIMING_VALUE;
struct LagDiagnosticScope { explicit LagDiagnosticScope(LagMetric) {} };
uint64_t LagDiagnostics_Begin(LagMetric) { return 1; }
void LagDiagnostics_End(LagMetric, uint64_t) {}
void QueryPerformanceFrequency(LARGE_INTEGER* value) { value->QuadPart = 1000; }
void QueryPerformanceCounter(LARGE_INTEGER* value) { value->QuadPart = 0; }
bool inMatch = false, viewing = false;
bool Netplay_IsActive() { return inMatch; }
bool Spectate_IsViewing() { return viewing; }
bool active = true, failLibrary = false;
uint64_t now = 100;
int wakes = 0, waits = 0, nativeReads = 0, nativeCaps = 0, nativeDetects = 0;
DWORD nativeResult = ERROR_SUCCESS;
std::vector<DWORD> probes, capsProbes;
void (*duringProbe)() = nullptr;
bool GameplayHooks_IsActive() { return active; }
void HookLog(const char*, ...) {}
void AcquireSRWLockExclusive(SRWLOCK* lock) { assert(!*lock); *lock = true; }
bool TryAcquireSRWLockExclusive(SRWLOCK* lock) {
    if (*lock) return false;
    *lock = true; return true;
}
void ReleaseSRWLockExclusive(SRWLOCK* lock) { assert(*lock); *lock = false; }
ULONGLONG GetTickCount64() { return now; }
bool SetEvent(HANDLE) { ++wakes; return true; }
DWORD WaitForSingleObject(HANDLE, DWORD) { return waits++ == 0 ? WAIT_OBJECT_0 : 0xffffffff; }
HMODULE LoadLibraryW(const wchar_t*) { return failLibrary ? nullptr : (void*)1; }
bool FreeLibrary(HMODULE) { return true; }
DWORD BackendState(DWORD user, XINPUT_STATE* state);
DWORD BackendCaps(DWORD user, DWORD flags, XINPUT_CAPABILITIES* caps);
void* GetProcAddress(HMODULE, const char* name) {
    return std::strcmp(name, "XInputGetState") == 0 ? (void*)&BackendState : (void*)&BackendCaps;
}
uintptr_t noPad = 0; // the sPad singleton pointer: no pad object in these tests
uintptr_t _addr(uintptr_t va) { return va == 0x140E174B8 ? (uintptr_t)&noPad : va; }
int GameplayHooks_Create(void*, void*, void**) { return MH_OK; }
int GameplayHooks_QueueEnable(void*) { return MH_OK; }
bool GetModuleHandleExA(int, LPCSTR, HMODULE*) { return true; }
HANDLE CreateEventW(void*, bool, bool, void*) { return (void*)1; }
HANDLE CreateThread(void*, size_t, DWORD(*)(void*), void*, DWORD, void*) { return nullptr; }
bool CloseHandle(HANDLE) { return true; }
using UINT = unsigned;
constexpr DWORD RIM_TYPEMOUSE = 0, RIM_TYPEHID = 2;
constexpr UINT RIDI_DEVICEINFO = 0x2000000b, RIDI_DEVICENAME = 0x20000007;
struct RAWINPUTDEVICELIST { HANDLE hDevice; DWORD dwType; };
struct RID_DEVICE_INFO {
    DWORD cbSize, dwType;
    struct { DWORD dwVendorId, dwProductId, dwVersionNumber; uint16_t usUsagePage, usUsage; } hid;
};
constexpr const wchar_t* PlainName = L"\\\\?\\HID#VID_054C&PID_09CC&MI_03#8&1&0&0000#{guid}";
constexpr const wchar_t* XInputName = L"\\\\?\\HID#VID_0C12&PID_08F1&IG_00#8&1&0&0000#{guid}";
struct RawDevice { HANDLE handle; DWORD type; uint16_t page, usage; const wchar_t* name = PlainName;
                   DWORD vendor = 0x054C, product = 0x09CC; };
constexpr uint16_t Desktop = 1, Joystick = 4, Gamepad = 5, Consumer = 12;
// A mouse and a headset's volume keys: neither is a pad.
std::vector<RawDevice> rawDevices{{(void*)0x10, RIM_TYPEMOUSE, Desktop, 2},
                                  {(void*)0x20, RIM_TYPEHID, Consumer, 1}};
int rawListCalls = 0;
bool listingOnWorker = false;
int hidSearches = 0; // DInputHidSearch objects alive
struct DInputHidSearch { DInputHidSearch() { ++hidSearches; } ~DInputHidSearch() { --hidSearches; } };
UINT GetRawInputDeviceList(RAWINPUTDEVICELIST* list, UINT* count, UINT) {
    assert(listingOnWorker); // Never on the game thread.
    ++rawListCalls;
    if (*count < rawDevices.size()) { *count = (UINT)rawDevices.size(); return (UINT)-1; }
    for (size_t i = 0; i < rawDevices.size(); ++i) list[i] = {rawDevices[i].handle, rawDevices[i].type};
    return (UINT)rawDevices.size();
}
UINT GetRawInputDeviceInfoW(HANDLE handle, UINT command, void* data, UINT* size) {
    assert(listingOnWorker);
    for (const auto& device : rawDevices) {
        if (device.handle != handle) continue;
        if (command == RIDI_DEVICENAME) { // Characters, not bytes.
            const UINT length = (UINT)std::wcslen(device.name) + 1;
            if (!device.name[0]) return (UINT)-1; // a path that cannot be read
            if (*size < length) { *size = length; return (UINT)-1; }
            std::wmemcpy(static_cast<wchar_t*>(data), device.name, length);
            return length;
        }
        assert(command == RIDI_DEVICEINFO && *size == sizeof(RID_DEVICE_INFO));
        auto& info = *static_cast<RID_DEVICE_INFO*>(data);
        info.dwType = device.type;
        info.hid.usUsagePage = device.page;
        info.hid.usUsage = device.usage;
        info.hid.dwVendorId = device.vendor;
        info.hid.dwProductId = device.product;
        return sizeof(RID_DEVICE_INFO);
    }
    return (UINT)-1;
}
'''

CHECKS = r'''
// The game's IDirectInput8: every raw device that is not hidden, in both passes
// only those with force feedback (none here) in the first.
struct FakeInstance { DWORD size; uint8_t instance[16]; GUID product; uint8_t rest[544]; };
int enumsOnWorker = 0, enumsOnGame = 0, references = 0, created = 0;
int failOpens = 0;
bool hideFromDirectInput = false, twoControllers = false;
long FakeEnum(void* self, DWORD type, EnumCallback callback, void* context, DWORD flags);
unsigned long FakeAddRef(void*) { return ++references; }
uintptr_t FakeCreate(void* self, uintptr_t a, uintptr_t b, uintptr_t c) {
    assert(self != &DirectInputProxy && a == 1 && b == 2 && c == 3);
    if (failOpens) { --failOpens; return 0x80040154; }
    ++created;
    return 0x55;
}
void* fakeMethods[11] = {nullptr, (void*)&FakeAddRef, nullptr, (void*)&FakeCreate, (void*)&FakeEnum};
struct { void** methods; } fakeDirectInput{fakeMethods};
long FakeEnum(void* self, DWORD type, EnumCallback callback, void* context, DWORD flags) {
    assert(self == &fakeDirectInput && type == 4 && (flags & 1) && !listLock);
    assert(!listingOnWorker || hidSearches == 1); // guarded against silent HID devices
    ++(listingOnWorker ? enumsOnWorker : enumsOnGame);
    if (flags & 0x100) return 0;
    for (const auto& device : rawDevices) {
        if (device.type != RIM_TYPEHID || device.page != Desktop || hideFromDirectInput) continue;
        FakeInstance instance{};
        instance.size = sizeof(instance);
        instance.product.Data1 = device.vendor | device.product << 16;
        if (!callback(&instance, context)) break;
        if (twoControllers && !callback(&instance, context)) break;
    }
    return 0;
}
uint32_t connectedUsers = 1; // XInput users the worker finds
DWORD BackendState(DWORD user, XINPUT_STATE* state) {
    assert(!cacheLock); // No driver calls under the publication lock.
    probes.push_back(user);
    if (duringProbe) duringProbe();
    state->dwPacketNumber = 123;
    return (connectedUsers >> user) & 1 ? ERROR_SUCCESS : ERROR_DEVICE_NOT_CONNECTED;
}
DWORD BackendCaps(DWORD user, DWORD flags, XINPUT_CAPABILITIES* caps) {
    assert(!cacheLock && flags == XINPUT_FLAG_GAMEPAD);
    capsProbes.push_back(user);
    caps->SubType = 1;
    return ERROR_SUCCESS;
}
DWORD NativeState(DWORD, XINPUT_STATE* state) {
    ++nativeReads;
    state->dwPacketNumber = 999;
    return nativeResult;
}
DWORD NativeCaps(DWORD, DWORD, XINPUT_CAPABILITIES*) { ++nativeCaps; return 17; }
uint32_t expectedFlags = 0x18;
bool findDirectInputPad = false;
uint8_t NativeDetect(uintptr_t pad, uint32_t slot, uint32_t flags) {
    assert(flags == expectedFlags);
    ++nativeDetects;
    if (findDirectInputPad) ((uint8_t*)pad)[0x63 + slot * 0x2E0] = 2;
    XINPUT_STATE state{};
    XINPUT_CAPABILITIES caps{};
    if (inDiscovery) {
        assert(ReadState(0, &state) == ERROR_SUCCESS && state.dwPacketNumber == 123);
        assert(ReadCaps(0, 1, &caps) == ERROR_SUCCESS && caps.SubType == 1);
        state.dwPacketNumber = 77;
        assert(ReadState(1, &state) == ERROR_DEVICE_NOT_CONNECTED && state.dwPacketNumber == 77);
        assert(ReadState(4, &state) == ERROR_DEVICE_NOT_CONNECTED);
        assert(ReadCaps(4, 1, &caps) == ERROR_DEVICE_NOT_CONNECTED);
    }
    return 42;
}
// The game's own search: an XInput user no slot holds fills the slot and leaves
// its flags alone, bit 0x10 included; without one a DirectInput search is made
// when the bit is set, and an empty one clears it.
int directInputSearches = 0;
bool directInputPadThere = false;
uint8_t GameDetect(uintptr_t object, uint32_t slot, uint32_t flags) {
    uint8_t* entry = (uint8_t*)object + 0x58 + slot * 0x2E0;
    XINPUT_STATE state{};
    for (DWORD user = 0; user < XUSER_MAX_COUNT; ++user) {
        if (ReadState(user, &state) != ERROR_SUCCESS) continue;
        entry[8] = 1; entry[0xB] = 4; entry[0x18] = (uint8_t)user;
        entry[0x10] = (uint8_t)flags;
        return 1;
    }
    if (flags & 0x10) {
        ++directInputSearches;
        if (directInputPadThere) { entry[8] = 1; entry[0xB] = 2; }
        else flags &= ~0x10u;
    }
    entry[0x10] = (uint8_t)flags;
    return entry[0xB] != 0;
}
void reset() {
    for (unsigned i = 0; i < 4; ++i) { cache[i] = {}; generations[i] = 0; }
    active = true; failLibrary = false; cacheLock = false; inDiscovery = false;
    now = 100; wakes = waits = nativeReads = nativeCaps = nativeDetects = 0;
    probes.clear(); capsProbes.clear(); duringProbe = nullptr;
    nativeResult = ERROR_SUCCESS;
    workerStatus = WorkerStatus::Ready;
    wakeEvent = (void*)1;
    padListRequested = false; padsChanged = false; lastPadListRequest = now;
    rescanRequested = false; newPadUnsearched = false; searchRetries = 0;
    directInputControllers = -1;
    ownPasses = lostPending = lostListing = lostInMatch = inMatch = viewing = false;
    std::memset(heldKind, 0, sizeof(heldKind));
    std::memset(lostKind, 0, sizeof(lostKind));
}
void runWorker() {
    workerStatus = WorkerStatus::Starting;
    waits = 0;
    listingOnWorker = true;
    Worker(nullptr);
    listingOnWorker = false;
    assert(workerStatus == WorkerStatus::Failed); // Mock's second wait terminates the loop.
    workerStatus = WorkerStatus::Ready;
}
int main() {
    alignas(8) uint8_t pad[0xC40]{};
    const uintptr_t object = (uintptr_t)pad;
    originalState = NativeState; originalCaps = NativeCaps; originalDetect = NativeDetect;
    reset();
    assert(Redetect(object, 0, 0x18) == 0);
    assert(nativeDetects == 0 && wakes == 1 && probes.empty());
    assert(Redetect(object, 0, 0x18) == 0 && wakes == 1); // Coalesce pending work.
    runWorker();
    assert((probes == std::vector<DWORD>{0, 1, 2, 3}));
    assert((capsProbes == std::vector<DWORD>{0}));
    assert(Redetect(object, 0, 0x18) == 42);
    assert(!inDiscovery && nativeReads == 0 && nativeCaps == 0);
    // Cached state is discovery-only. Every active read forwards the current sample.
    XINPUT_STATE state{};
    XINPUT_CAPABILITIES caps{};
    assert(ReadState(0, &state) == ERROR_SUCCESS && state.dwPacketNumber == 999);
    assert(ReadState(0, &state) == ERROR_SUCCESS && nativeReads == 2);
    assert(ReadCaps(0, 1, &caps) == 17 && nativeCaps == 1);
    // A disconnect invalidates even a still-fresh positive discovery result.
    nativeResult = ERROR_DEVICE_NOT_CONNECTED;
    ReadState(0, &state);
    assert(!PrepareSnapshot(object) && cache[0].pending);
    assert(!cache[1].pending);
    runWorker();
    assert(PrepareSnapshot(object));
    // Assigned user 0 is not probed when other users' entries expire.
    pad[0x60] = 1; pad[0x63] = 4;
    now += CacheLifetimeMs;
    assert(!PrepareSnapshot(object));
    assert(!cache[0].pending && cache[1].pending && cache[2].pending && cache[3].pending);
    probes.clear(); capsProbes.clear(); runWorker();
    assert((probes == std::vector<DWORD>{1, 2, 3}) && capsProbes.empty());
    // Forced detection of an occupied slot keeps the original close/reopen behavior.
    assert(Redetect(object, 0, 0x18) == 42 && !inDiscovery);
    pad[0x60] = pad[0x63] = 0;
    // Lock contention defers instead of waiting or falling through to DirectInput.
    cacheLock = true;
    const int before = nativeDetects;
    assert(Redetect(object, 0, 0x18) == 0 && nativeDetects == before);
    cacheLock = false;
    workerStatus = WorkerStatus::Starting;
    assert(Redetect(object, 0, 0x18) == 0);
    workerStatus = WorkerStatus::Failed;
    assert(Redetect(object, 0, 0x18) == 42); // Startup failure restores native behavior.
    active = false; workerStatus = WorkerStatus::Ready;
    assert(Redetect(object, 0, 0x18) == 42); // Normal Launch/native startup passthrough.
    active = true;
    XInputDiscovery_Stop();
    assert(workerStatus == WorkerStatus::Stopped);
    assert(Redetect(object, 0, 0x18) == 42);
    probes.clear(); Worker(nullptr); assert(probes.empty());
    // A generation change while a query runs cannot publish a usable stale sample.
    reset();
    assert(!PrepareSnapshot(object));
    duringProbe = [] { ++generations[0]; };
    runWorker();
    assert(!PrepareSnapshot(object) && cache[0].pending);
    // A DirectInput pad pulled and plugged in again: the game cleared the
    // DirectInput bit of every empty slot after its first empty search, and
    // a change in the joysticks and gamepads gives it back to the slot that
    // searches. Slot 0 is empty and so is the one readPad redetects.
    reset();
    std::memset(pad, 0, sizeof(pad));
    for (unsigned slot = 0; slot < 4; ++slot) pad[0x68 + slot * 0x2E0] = 0x08;
    pad[0x60 + 0x2E0] = 1; pad[0x63 + 0x2E0] = 4; pad[0x70 + 0x2E0] = 1; // slot 1: XInput user 1
    auto flagsOf = [&](unsigned slot) { return pad[0x68 + slot * 0x2E0]; };
    auto clearBits = [&] { for (unsigned slot = 0; slot < 4; ++slot) pad[0x68 + slot * 0x2E0] = 0x08; };
    // One second of the game: the hook asks the worker to list, the worker
    // lists, and the next call takes what it found.
    auto second = [&] {
        now += 1000;
        const int wakesBefore = wakes;
        Redetect(object, 0, 0x08);
        assert(padListRequested && wakes > wakesBefore);
        runWorker();
        assert(!padListRequested && PrepareSnapshot(object));
    };
    expectedFlags = 0x08;
    int listCalls = rawListCalls;
    second(); // The first listing only records what is there.
    assert(rawListCalls == listCalls + 1 && !padsChanged);
    assert(Redetect(object, 0, 0x08) == 42 && flagsOf(0) == 0x08);
    const int wakesNow = wakes;
    assert(Redetect(object, 0, 0x08) == 42 && wakes == wakesNow); // asks once a second
    // The lobby asks for an upper slot without a DirectInput search: the bit
    // every slot starts with does not bring it back.
    pad[0x68 + 2 * 0x2E0] = 0x18;
    assert(!newPadUnsearched && Redetect(object, 2, 0x08) == 42);
    clearBits();
    Redetect(object, 0, 0x08);
    runWorker();
    assert(rawListCalls == listCalls + 1); // and the worker lists only when asked
    // Steam has a pad but the lobby has none, without a HID list change.
    XInputDiscovery_RequestRescan();
    assert(Redetect(object, 0, 0x08) == 0 && !padsChanged && flagsOf(0) == 0x18);
    runWorker();
    expectedFlags = 0x18;
    assert(Redetect(object, 0, flagsOf(0)) == 42);
    clearBits();
    expectedFlags = 0x08;
    // A headset plugged in is not a pad: no search.
    rawDevices.push_back({(void*)0x28, RIM_TYPEHID, Consumer, 1});
    second();
    assert(!padsChanged && Redetect(object, 0, 0x08) == 42 && flagsOf(0) == 0x08);
    // A gamepad plugged in: the asking slot searches DirectInput, the others do not.
    rawDevices.push_back({(void*)0x30, RIM_TYPEHID, Desktop, Gamepad});
    second();
    assert(padsChanged);
    expectedFlags = 0x18;
    assert(Redetect(object, 0, 0x08) == 42 && !padsChanged);
    assert(flagsOf(0) == 0x18 && flagsOf(1) == 0x08 && flagsOf(2) == 0x08 && flagsOf(3) == 0x08);
    // Native clears it again after an empty search; pulled and plugged with
    // the same count of devices but a new handle, this time a joystick.
    clearBits();
    rawDevices.back() = {(void*)0x40, RIM_TYPEHID, Desktop, Joystick};
    expectedFlags = 0x08;
    second();
    expectedFlags = 0x18;
    assert(padsChanged && Redetect(object, 0, 0x08) == 42 && flagsOf(0) == 0x18);
    // While discovery waits for the worker the bit is stored for the next attempt.
    clearBits();
    rawDevices.push_back({(void*)0x48, RIM_TYPEHID, Desktop, Gamepad});
    expectedFlags = 0x08;
    second();
    assert(padsChanged);
    now += 1000; // the XInput snapshot has expired
    const int detectsBefore = nativeDetects;
    assert(Redetect(object, 0, 0x08) == 0 && nativeDetects == detectsBefore);
    assert(flagsOf(0) == 0x18 && !padsChanged);
    runWorker();
    // The search finds a DirectInput pad: the next empty slot gets one search
    // for a second pad plugged with it, and slots with a device are left alone.
    expectedFlags = 0x18;
    findDirectInputPad = true;
    assert(Redetect(object, 0, 0x18) == 42 && pad[0x63] == 2);
    findDirectInputPad = false;
    assert(flagsOf(1) == 0x08 && flagsOf(2) == 0x18 && flagsOf(3) == 0x08);
    // A search without the DirectInput bit hands nothing on.
    clearBits();
    pad[0x63] = 0;
    expectedFlags = 0x08;
    findDirectInputPad = true;
    assert(Redetect(object, 0, 0x08) == 42 && pad[0x63] == 2);
    findDirectInputPad = false;
    assert(flagsOf(2) == 0x08);
    pad[0x63] = 0;
    std::memset(heldKind, 0, sizeof(heldKind));
    // A pad pulled leaves nothing new to find.
    clearBits();
    rawDevices.pop_back();
    expectedFlags = 0x08;
    second();
    assert(!padsChanged && Redetect(object, 0, 0x08) == 42 && flagsOf(0) == 0x08);
    // More devices than the listing holds still counts as a change.
    rawDevices.assign(200, {(void*)0x50, RIM_TYPEHID, Consumer, 1});
    second();
    expectedFlags = 0x18;
    assert(padsChanged && Redetect(object, 0, 0x08) == 42 && flagsOf(0) == 0x18);
    // Without the worker nothing lists, and nothing is read on the game thread.
    clearBits();
    workerStatus = WorkerStatus::Failed;
    now += 1000;
    expectedFlags = 0x08;
    assert(Redetect(object, 0, 0x08) == 42 && flagsOf(0) == 0x08);
    // The game around it: slot 0 holds an XInput stick, still with the bit it was
    // started with, and a second XInput pad comes and goes (0.6.107 log of
    // 2026-12-21: two DirectInput searches of 0.3 s each time it was pulled).
    reset();
    originalDetect = GameDetect;
    std::memset(pad, 0, sizeof(pad));
    rawDevices = {{(void*)0x60, RIM_TYPEHID, Desktop, Gamepad, XInputName}};
    connectedUsers = 1;
    for (unsigned slot = 0; slot < 4; ++slot) pad[0x68 + slot * 0x2E0] = 0x08;
    pad[0x60] = 1; pad[0x63] = 4; pad[0x68] = 0x18;
    // Three seconds of readPad: the lowest empty slot redetects.
    auto play = [&] {
        for (int tick = 0; tick < 6; ++tick) {
            now += 500;
            for (unsigned slot = 0; slot < 4; ++slot) {
                if (pad[0x63 + slot * 0x2E0] != 0) continue;
                uint32_t flags;
                std::memcpy(&flags, pad + 0x68 + slot * 0x2E0, sizeof(flags));
                if (!Redetect(object, slot, flags)) { runWorker(); Redetect(object, slot,
                    pad[0x68 + slot * 0x2E0]); }
                break;
            }
        }
    };
    auto pull = [&](unsigned slot) {
        const unsigned user = pad[0x70 + slot * 0x2E0];
        connectedUsers &= ~(1u << user);
        ++generations[user]; // the failed live read
        pad[0x60 + slot * 0x2E0] = 1; pad[0x63 + slot * 0x2E0] = 0;
    };
    auto kindOf = [&](unsigned slot) { return pad[0x63 + slot * 0x2E0]; };
    play();
    directInputSearches = 0;
    for (int round = 0; round < 2; ++round) {
        rawDevices.push_back({(void*)(uintptr_t)(0x70 + round), RIM_TYPEHID, Desktop, Gamepad, XInputName});
        connectedUsers |= 2;
        // Found by a fresh XInput sample, or listed while the last one still says "none".
        if (round == 0) now += CacheLifetimeMs;
        play();
        assert(kindOf(1) == 4 && directInputSearches == 0);
        rawDevices.pop_back();
        pull(1);
        play();
        assert(kindOf(1) == 0 && directInputSearches == 0);
    }
    // The stick that was there from the start is pulled.
    rawDevices.clear();
    pull(0);
    play();
    assert(kindOf(0) == 0 && directInputSearches == 0);
    // The lobby's rescan leaves its bit on the slot when XInput answers it.
    XInputDiscovery_RequestRescan();
    connectedUsers = 1;
    play();
    assert(kindOf(0) == 4 && directInputSearches == 0);
    pull(0);
    play();
    assert(kindOf(0) == 0 && directInputSearches == 0);
    // An XInput pad and a DirectInput pad plugged together: both are found with
    // one search.
    connectedUsers = 1;
    directInputPadThere = true;
    rawDevices = {{(void*)0x80, RIM_TYPEHID, Desktop, Gamepad, XInputName},
                  {(void*)0x81, RIM_TYPEHID, Desktop, Gamepad}};
    for (int tick = 0; tick < 4 && kindOf(1) == 0; ++tick) {
        now += 1000;
        const unsigned slot = kindOf(0) ? 1 : 0;
        if (!Redetect(object, slot, pad[0x68 + slot * 0x2E0])) runWorker();
        Redetect(object, slot, pad[0x68 + slot * 0x2E0]);
    }
    directInputPadThere = false;
    assert(kindOf(0) == 4 && kindOf(1) == 2 && directInputSearches == 1);
    play();
    assert(kindOf(2) == 0 && directInputSearches == 1);
    // The DirectInput pad is pulled: nothing to search for. Plugged back in, in
    // an online match, it is found with one search although the XInput pad of
    // slot 0 has been played with: the player lost a pad.
    auto press = [&](unsigned slot, bool down) { pad[0x1BC + slot * 0x2E0] = down; };
    auto drop = [&](unsigned slot) { pad[0x63 + slot * 0x2E0] = 0; };
    directInputSearches = 0;
    inMatch = true;
    press(0, true); press(1, true); play(); press(0, false); press(1, false);
    rawDevices.pop_back(); drop(1);
    play();
    assert(kindOf(1) == 0 && directInputSearches == 0);
    rawDevices.push_back({(void*)0x82, RIM_TYPEHID, Desktop, Gamepad});
    directInputPadThere = true;
    play();
    assert(kindOf(1) == 2 && directInputSearches == 1);
    // It fails a read and stays plugged in: one search brings it back.
    drop(1);
    play();
    assert(kindOf(1) == 2 && directInputSearches == 2);
    // The other pad that was not played with since goes and comes back: with
    // one in use it is an extra, and waits.
    rawDevices.pop_back(); drop(1);
    play();
    rawDevices.push_back({(void*)0x87, RIM_TYPEHID, Desktop, Gamepad});
    play();
    assert(kindOf(1) == 0 && directInputSearches == 2 && padsChanged);
    inMatch = false; play(); inMatch = true;
    assert(kindOf(1) == 2 && !padsChanged);
    directInputSearches = 2;
    press(0, true); play(); press(0, false);
    // An extra pad in an online session waits until it is over. A pad that was never
    // played with (a virtual one) does not make the new one an extra.
    rawDevices.push_back({(void*)0x83, RIM_TYPEHID, Desktop, Gamepad});
    play();
    assert(kindOf(2) == 0 && directInputSearches == 2 && padsChanged);
    inMatch = false;
    play();
    assert(kindOf(2) == 2 && directInputSearches == 3 && !padsChanged);
    rawDevices.pop_back(); drop(2);
    play();
    inMatch = true;
    play();
    directInputSearches = 0;
    lostInMatch = false;
    rawDevices.push_back({(void*)0x84, RIM_TYPEHID, Desktop, Gamepad});
    play();
    assert(kindOf(2) == 2 && directInputSearches == 1);
    inMatch = false;
    // Two plugged at once: the search that finds the first asks for another.
    rawDevices = {{(void*)0x80, RIM_TYPEHID, Desktop, Gamepad, XInputName}};
    drop(1); drop(2);
    play();
    directInputSearches = 0;
    rawDevices.push_back({(void*)0x85, RIM_TYPEHID, Desktop, Gamepad});
    rawDevices.push_back({(void*)0x86, RIM_TYPEHID, Desktop, Gamepad});
    play();
    assert(kindOf(1) == 2 && kindOf(2) == 2 && kindOf(3) == 0 && directInputSearches == 2);
    directInputPadThere = false;
    // Which of them XInput has, from the list. The game's own check (WMI) is
    // asked only when the list cannot say.
    static int windowsChecks = 0;
    originalXInputCheck = [](const GUID*) { ++windowsChecks; return 7; };
    auto product = [](uint32_t vendor, uint32_t id) {
        return GUID{vendor | id << 16, 0, 0, {0, 0, 'P', 'I', 'D', 'V', 'I', 'D'}};
    };
    rawDevices = {{(void*)0x90, RIM_TYPEHID, Desktop, Gamepad, XInputName, 0x0C12, 0x08F1},
                  {(void*)0x91, RIM_TYPEHID, Desktop, Gamepad},
                  {(void*)0x92, RIM_TYPEHID, Desktop, Gamepad, L"", 0x1234, 0x5678}};
    padListRequested = true;
    runWorker();
    const GUID stick = product(0x0C12, 0x08F1), ps4 = product(0x054C, 0x09CC),
               unread = product(0x1234, 0x5678), absent = product(0x1111, 0x2222);
    GUID odd = ps4;
    odd.Data4[7] = 0;
    assert(XInputCheck(&stick) == 1 && XInputCheck(&ps4) == 0 && windowsChecks == 0);
    assert(XInputCheck(&unread) == 7 && XInputCheck(&absent) == 7 && XInputCheck(&odd) == 7);
    assert(windowsChecks == 3);
    active = false;
    assert(XInputCheck(&ps4) == 7 && windowsChecks == 4);
    originalDetect = NativeDetect;
    connectedUsers = 1;
    expectedFlags = 0x18;
    std::memset(pad, 0, sizeof(pad));
    // Controllers listed in the background: the search the game makes for a pad
    // put back goes through the worker's list and calls no EnumDevices itself.
    active = true;
    reset();
    originalDetect = [](uintptr_t object, uint32_t slot, uint32_t flags) -> uint8_t {
        uint8_t* entry = (uint8_t*)object + 0x58 + slot * 0x2E0;
        if (!(flags & 0x10)) return 0;
        void* const game = *(void**)(object + 0xBE8);
        static int offered;
        offered = 0;
        const EnumCallback callback = [](const void* instance, void* context) -> int {
            assert(((const FakeInstance*)instance)->product.Data1 == (0x054C | 0x09CC << 16));
            assert(context == (void*)7);
            ++offered;
            return 0;
        };
        const auto enumerate = (EnumDevicesFn)MethodsOf(game)[4];
        for (DWORD pass : {0x101, 1})
            if (!offered) assert(enumerate(game, 4, callback, (void*)7, pass) == 0);
        if (offered) {
            const auto opened = (uint32_t)((uintptr_t(*)(void*, uintptr_t, uintptr_t, uintptr_t))
                MethodsOf(game)[3])(game, 1, 2, 3);
            if (opened != 0x55) { entry[0x10] = (uint8_t)(flags & ~0x10u); return 0; }
            entry[8] = 1; entry[0xB] = 2;
        } else flags &= ~0x10u;
        entry[0x10] = (uint8_t)flags;
        return offered;
    };
    connectedUsers = 0;
    void*& gameObject = *(void**)(object + 0xBE8);
    gameObject = &fakeDirectInput;
    rawDevices.clear();
    play();
    assert(references == 1 && enumsOnWorker > 0 && enumsOnGame == 0);
    rawDevices.push_back({(void*)0xA0, RIM_TYPEHID, Desktop, Gamepad});
    play();
    assert(kindOf(0) == 2 && enumsOnGame == 0 && created == 1 && gameObject == &fakeDirectInput);
    const int listed = enumsOnWorker;
    play();
    assert(enumsOnWorker == listed); // nothing changed, nothing listed again
    // It fails a read: the same list serves.
    drop(0);
    play();
    assert(kindOf(0) == 2 && enumsOnGame == 0 && enumsOnWorker == listed && created == 2);
    // DirectInput does not have the new pad yet: the game's own passes.
    rawDevices.clear(); drop(0);
    play();
    hideFromDirectInput = true;
    rawDevices.push_back({(void*)0xA1, RIM_TYPEHID, Desktop, Gamepad});
    play();
    assert(kindOf(0) == 0 && enumsOnGame == 2 && gameObject == &fakeDirectInput);
    hideFromDirectInput = false;
    // A stick that is two controllers to DirectInput and one pad to raw input:
    // put back, it takes two slots again, as at startup, and comes back when
    // the slots fail a read.
    rawDevices.clear(); play();
    twoControllers = true;
    rawDevices.push_back({(void*)0xA2, RIM_TYPEHID, Desktop, Gamepad});
    play();
    assert(kindOf(0) == 2 && kindOf(1) == 2 && kindOf(2) == 0);
    drop(0);
    play();
    assert(kindOf(0) == 2 && kindOf(1) == 2);
    // Player 1 is on slot 1: an XInput pad had slot 0 when the stick was found,
    // and was pulled (Josh's log of 2026-12-21, 17:46). The stick put back has
    // to get its own slots, not the lowest empty one. Twice.
    const int stolen = enumsOnGame;
    drop(0); drop(1); rawDevices.clear(); play();
    std::memset(lostKind, 0, sizeof(lostKind));
    pad[0x60] = 1; pad[0x63] = 4; pad[0x70] = 0;
    rawDevices = {{(void*)0xB0, RIM_TYPEHID, Desktop, Gamepad}};
    play();
    assert(kindOf(0) == 4 && kindOf(1) == 2 && kindOf(2) == 2);
    drop(0); pad[0x60] = 1; play();
    assert(kindOf(0) == 0);
    for (int round = 0; round < 2; ++round) {
        drop(1); drop(2); rawDevices.clear(); play();
        rawDevices = {{(void*)(uintptr_t)(0xB1 + round), RIM_TYPEHID, Desktop, Gamepad}};
        play();
        assert(kindOf(0) == 0 && kindOf(1) == 2 && kindOf(2) == 2 && enumsOnGame == stolen);
    }
    drop(1); drop(2); rawDevices.clear(); play();
    std::memset(lostKind, 0, sizeof(lostKind));
    // A stick just put back cannot be opened yet: listed, but the search finds
    // none (Josh's log of 2026-12-21, 17:59, two of four times). Looked for
    // again without a new plug, and not for ever.
    const int ownBefore = enumsOnGame;
    failOpens = 2;
    rawDevices = {{(void*)0xB8, RIM_TYPEHID, Desktop, Gamepad}};
    play(); play();
    assert(failOpens == 0 && kindOf(0) == 2 && kindOf(1) == 2 && enumsOnGame == ownBefore);
    drop(0); drop(1); rawDevices.clear(); play();
    std::memset(lostKind, 0, sizeof(lostKind));
    failOpens = 100;
    rawDevices = {{(void*)0xB9, RIM_TYPEHID, Desktop, Gamepad}};
    for (int i = 0; i < 6; ++i) play();
    assert(failOpens == 100 - 1 - (int)MaxSearchRetries && kindOf(0) == 0 && enumsOnGame == ownBefore);
    failOpens = 0;
    twoControllers = false;
    rawDevices.clear(); drop(0); drop(1); play();
    rawDevices.push_back({(void*)0xA1, RIM_TYPEHID, Desktop, Gamepad});
    hideFromDirectInput = true; play(); hideFromDirectInput = false;
    enumsOnGame = 2;
    // The lobby's rescan does not trust the lists either.
    XInputDiscovery_RequestRescan();
    play();
    assert(kindOf(0) == 2 && enumsOnGame == 4);
    // Both kinds pulled: each comes back to the slot its kind had, whichever is
    // first, and the DirectInput search follows it.
    for (const bool xinputFirst : {true, false}) {
        reset();
        originalDetect = GameDetect;
        std::memset(pad, 0, sizeof(pad));
        for (unsigned slot = 0; slot < 4; ++slot) pad[0x68 + slot * 0x2E0] = 0x08;
        connectedUsers = 0; directInputPadThere = false; rawDevices.clear();
        play();
        pad[0x63] = 2; pad[0x60] = 1;
        pad[0x63 + 0x2E0] = 4; pad[0x60 + 0x2E0] = 1; pad[0x70 + 0x2E0] = 0;
        play();
        drop(0); drop(1); play();
        assert(kindOf(0) == 0 && kindOf(1) == 0);
        const auto plugXInput = [&] { connectedUsers = 1; now += CacheLifetimeMs; play(); };
        const auto plugStick = [&] {
            rawDevices.push_back({(void*)0xC0, RIM_TYPEHID, Desktop, Gamepad});
            directInputPadThere = true; play(); directInputPadThere = false;
        };
        if (xinputFirst) {
            plugXInput();
            assert(kindOf(0) == 0 && kindOf(1) == 4);
            plugStick();
        } else {
            plugStick();
            assert(kindOf(0) == 2 && kindOf(1) == 0);
            plugXInput();
        }
        assert(kindOf(0) == 2 && kindOf(1) == 4 && kindOf(2) == 0);
        // Another kind of pad takes the place of the one that was lost.
        drop(1); connectedUsers = 0; play();
        rawDevices.push_back({(void*)0xC1, RIM_TYPEHID, Desktop, Gamepad});
        directInputPadThere = true; play(); directInputPadThere = false;
        assert(kindOf(1) == 2 && kindOf(2) == 0);
    }
    std::memset(pad, 0, sizeof(pad));
    originalDetect = NativeDetect;
    connectedUsers = 1;
    reset(); failLibrary = true; workerStatus = WorkerStatus::Starting;
    Worker(nullptr); assert(workerStatus == WorkerStatus::Failed && probes.empty());
    reset();
    XInputDiscovery_Init(); // Mock CreateThread failure must not leave Starting forever.
    assert(workerStatus == WorkerStatus::Failed && !wakeEvent);
}
'''


class XInputDiscoveryTests(unittest.TestCase):
    def test_production_discovery(self):
        source = (ROOT / "UMVC3Hook/code/xinput_discovery.cpp").read_text()
        source = '\n'.join(line for line in source.splitlines() if not line.startswith('#include'))
        for timing in (False, True):
            with self.subTest(timing=timing), tempfile.TemporaryDirectory(dir="/tmp/opencode") as tmp:
                cpp = Path(tmp) / "test.cpp"
                exe = Path(tmp) / "test"
                cpp.write_text(MOCKS.replace("TIMING_VALUE", str(timing).lower()) + source + CHECKS)
                subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-DUMVC3HOOK_GIT_DIRTY=0",
                                '-DUMVC3HOOK_GIT_COMMIT="0000000000"', str(cpp), "-o", str(exe)], check=True)
                subprocess.run([str(exe)], check=True)

    def test_single_hook_owner(self):
        hooks = (ROOT / "UMVC3Hook/code/rollback_hooks.cpp").read_text()
        self.assertIn("XInputDiscovery_Init();", hooks)
        self.assertNotIn("EnableHook(0x140514950", hooks)
        self.assertNotIn("EnableHook(0x1409981c1", hooks)
        self.assertNotIn("EnableHook(0x140510220", hooks)
        self.assertIn("XInputDiscovery_Stop();", (ROOT / "UMVC3Hook/code/rollback.cpp").read_text())
        self.assertIn("XInputDiscovery_Stop();", (ROOT / "UMVC3Hook/dllmain.cpp").read_text())


if __name__ == "__main__":
    unittest.main()
