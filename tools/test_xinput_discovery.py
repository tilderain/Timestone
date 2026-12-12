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
constexpr DWORD ERROR_SUCCESS = 0, ERROR_DEVICE_NOT_CONNECTED = 1167;
constexpr DWORD WAIT_OBJECT_0 = 0, INFINITE = 0xffffffff;
constexpr int FALSE = 0, MH_OK = 0;
constexpr int GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS = 4, GET_MODULE_HANDLE_EX_FLAG_PIN = 1;
struct XINPUT_STATE { DWORD dwPacketNumber; uint8_t Gamepad[12]; };
struct XINPUT_CAPABILITIES { uint8_t Type, SubType; uint16_t Flags; uint8_t rest[16]; };
enum class LagMetric { XInputState, PadDetect, XInputDiscoveryState, XInputDiscoveryCaps };
constexpr bool LAG_BACKEND_TIMING_ENABLED = TIMING_VALUE;
struct LagDiagnosticScope { explicit LagDiagnosticScope(LagMetric) {} };
uint64_t LagDiagnostics_Begin(LagMetric) { return 1; }
void LagDiagnostics_End(LagMetric, uint64_t) {}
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
constexpr UINT RIDI_DEVICEINFO = 0x2000000b;
struct RAWINPUTDEVICELIST { HANDLE hDevice; DWORD dwType; };
struct RID_DEVICE_INFO {
    DWORD cbSize, dwType;
    struct { DWORD dwVendorId, dwProductId, dwVersionNumber; uint16_t usUsagePage, usUsage; } hid;
};
struct RawDevice { HANDLE handle; DWORD type; uint16_t page, usage; };
constexpr uint16_t Desktop = 1, Joystick = 4, Gamepad = 5, Consumer = 12;
// A mouse and a headset's volume keys: neither is a pad.
std::vector<RawDevice> rawDevices{{(void*)0x10, RIM_TYPEMOUSE, Desktop, 2},
                                  {(void*)0x20, RIM_TYPEHID, Consumer, 1}};
int rawListCalls = 0;
bool listingOnWorker = false;
UINT GetRawInputDeviceList(RAWINPUTDEVICELIST* list, UINT* count, UINT) {
    assert(listingOnWorker); // Never on the game thread.
    ++rawListCalls;
    if (*count < rawDevices.size()) { *count = (UINT)rawDevices.size(); return (UINT)-1; }
    for (size_t i = 0; i < rawDevices.size(); ++i) list[i] = {rawDevices[i].handle, rawDevices[i].type};
    return (UINT)rawDevices.size();
}
UINT GetRawInputDeviceInfoW(HANDLE handle, UINT command, void* data, UINT* size) {
    assert(listingOnWorker && command == RIDI_DEVICEINFO && *size == sizeof(RID_DEVICE_INFO));
    for (const auto& device : rawDevices) {
        if (device.handle != handle) continue;
        auto& info = *static_cast<RID_DEVICE_INFO*>(data);
        info.dwType = device.type;
        info.hid.usUsagePage = device.page;
        info.hid.usUsage = device.usage;
        return sizeof(RID_DEVICE_INFO);
    }
    return (UINT)-1;
}
'''

CHECKS = r'''
DWORD BackendState(DWORD user, XINPUT_STATE* state) {
    assert(!cacheLock); // No driver calls under the publication lock.
    probes.push_back(user);
    if (duringProbe) duringProbe();
    state->dwPacketNumber = 123;
    return user == 0 ? ERROR_SUCCESS : ERROR_DEVICE_NOT_CONNECTED;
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
void reset() {
    for (unsigned i = 0; i < 4; ++i) { cache[i] = {}; generations[i] = 0; }
    active = true; failLibrary = false; cacheLock = false; inDiscovery = false;
    now = 100; wakes = waits = nativeReads = nativeCaps = nativeDetects = 0;
    probes.clear(); capsProbes.clear(); duringProbe = nullptr;
    nativeResult = ERROR_SUCCESS;
    workerStatus = WorkerStatus::Ready;
    wakeEvent = (void*)1;
    padListRequested = false; padsChanged = false; lastPadListRequest = now;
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
    rawDevices.pop_back();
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
    expectedFlags = 0x18;
    std::memset(pad, 0, sizeof(pad));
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
                subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", str(cpp), "-o", str(exe)], check=True)
                subprocess.run([str(exe)], check=True)

    def test_single_hook_owner(self):
        hooks = (ROOT / "UMVC3Hook/code/rollback_hooks.cpp").read_text()
        self.assertIn("XInputDiscovery_Init();", hooks)
        self.assertNotIn("EnableHook(0x140514950", hooks)
        self.assertNotIn("EnableHook(0x1409981c1", hooks)
        self.assertIn("XInputDiscovery_Stop();", (ROOT / "UMVC3Hook/code/rollback.cpp").read_text())
        self.assertIn("XInputDiscovery_Stop();", (ROOT / "UMVC3Hook/dllmain.cpp").read_text())


if __name__ == "__main__":
    unittest.main()
