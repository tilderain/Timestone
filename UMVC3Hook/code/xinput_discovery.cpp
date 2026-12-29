#include "../pch.h"
#include "xinput_discovery.h"
#include "dinput_hid_stringfix.h"
#include "gameplay_hooks.h"
#include "lag_diagnostics.h"
#include "mk10utils.h"
#include "netplay.h"
#include "spectate.h"
#include <XInput.h>
#include <objbase.h>
#include <atomic>
#include <cstdio>
#include <iterator>

extern void HookLog(const char* fmt, ...);

namespace {
using StateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
using CapsFn = DWORD(WINAPI*)(DWORD, DWORD, XINPUT_CAPABILITIES*);
using DetectFn = uint8_t(__fastcall*)(uintptr_t, uint32_t, uint32_t);
using XInputCheckFn = int(__fastcall*)(const GUID*);
StateFn originalState = nullptr;
CapsFn originalCaps = nullptr;
DetectFn originalDetect = nullptr;
XInputCheckFn originalXInputCheck = nullptr;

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
//
// Nor must a DirectInput pad that is pulled. Its slot had the same bit left,
// and that search was also what brought back a pad that only failed a read, so
// a lost pad is looked for if the list still has it LostPadListDelayMs later
// (a pulled one is gone from it by then, and its return is a new pad). Online,
// a new pad waits until the player is back in the lobby while they have one
// that works: a freeze is the opponent's too.
constexpr uint32_t SlotFlagsOffset = 0x68;
constexpr uint32_t SearchDirectInput = 0x10;
constexpr uint8_t DirectInputKind = 2;
constexpr uint8_t FirstXInputKind = 4;
constexpr ULONGLONG PadListIntervalMs = 1000;
std::atomic<bool> padListRequested{false}; // game thread asks, worker lists
std::atomic<bool> padsChanged{false};      // worker found a new pad, game thread takes it
std::atomic<bool> rescanRequested{false};  // the lobby asks for a search whatever the list says
ULONGLONG lastPadListRequest = 0;          // game thread only
bool ownPasses = false;                    // game thread only: the next search lists for itself
bool newPadUnsearched = false;             // game thread only: padsChanged taken, not yet looked for

// The joysticks and gamepads of the last listing. The worker writes them, and
// IsXInputProduct below reads them on the game thread.
struct ListedPad {
    HANDLE device;
    uint32_t product; // vendor id, product id << 16: Data1 of a DirectInput product GUID
    bool named;       // its device path could be read
    bool xinput;      // and has the mark of an XInput pad
};
constexpr UINT MaxListed = 128;
SRWLOCK listLock = SRWLOCK_INIT;
ListedPad listedPads[MaxListed];
UINT listedPadCount = 0;
std::atomic<int> listedForDirectInput{-1}; // of those, not XInput's; -1: not known
// The same as DirectInput has it, from the worker's EnumDevices; -1: no list.
// A stick can be more there than in the raw list: one of 2C22:2300 is two
// controllers to DirectInput and takes two slots at startup, while only one of
// its two collections is a joystick or gamepad (Josh's log of 2026-12-21).
std::atomic<int> directInputControllers{-1};
std::atomic<uint32_t> listings{0};         // how many listings are done

// Game thread only: what the slots held when they were last looked at.
constexpr uint32_t SlotButtonsOffset = 0x1BC;
constexpr ULONGLONG LostPadListDelayMs = 300;
uint8_t heldKind[XUSER_MAX_COUNT] = {};
uint8_t lostKind[XUSER_MAX_COUNT] = {};    // of the pad an empty slot had last; 0: none
ULONGLONG slotLostAt[XUSER_MAX_COUNT] = {}; // and when it went
// A search that finds none although the worker's list has a controller no slot
// holds is made again, once a second: a stick just put back was missed that way
// two of four times (Josh's log of 2026-12-21, 17:59), and stayed dead until it
// was pulled once more.
constexpr uint32_t MaxSearchRetries = 5;
uint32_t searchRetries = 0; // since the last thing there was to look for
uint32_t searchedSlot = 0;                  // the slot searches were last made for
bool usedInMatch[XUSER_MAX_COUNT] = {}; // has had a button down in this online session
bool lostInMatch = false;               // a slot lost such a pad, and no search since
bool lostPending = false;               // a DirectInput pad was lost at lostAt
bool lostListing = false;               // and a listing asked for since lostListingFrom
ULONGLONG lostAt = 0;
uint32_t lostListingFrom = 0;

// The list of controllers a DirectInput search goes through, made on the
// worker. Of the 55 ms a search took once WMI was out of it (2026-12-21, a
// stick put back in a match) nearly all was EnumDevices: searches that found
// nothing, and so opened nothing, took 50. The game's initJoyPad makes both of
// its passes on the IDirectInput8 at sPad+0xBE8. For the length of a search
// that pointer is DirectInputProxy, which gives the passes the worker's lists
// and hands every other call to the real object. The game still picks the
// controller, opens it and fills the slot itself, on its own thread.
constexpr uintptr_t DirectInputOffset = 0xBE8;
constexpr DWORD GameControllers = 4;            // DI8DEVCLASS_GAMECTRL
constexpr DWORD AttachedOnly = 1;               // DIEDFL_ATTACHEDONLY
constexpr DWORD ForceFeedbackOnly = 0x100;      // DIEDFL_FORCEFEEDBACK
constexpr size_t MaxInstanceSize = 1100;        // DIDEVICEINSTANCEW; the A one is smaller
constexpr uint32_t MaxInstances = 16;
using EnumCallback = int(WINAPI*)(const void* instance, void* context);
using EnumDevicesFn = long(WINAPI*)(void* self, DWORD type, EnumCallback callback, void* context,
                                    DWORD flags);
struct InstanceList {
    alignas(8) uint8_t instances[MaxInstances][MaxInstanceSize];
    uint32_t count;
    bool whole; // everything fitted
};
struct ControllerLists {
    InstanceList forceFeedback; // the game's first pass
    InstanceList all;           // its second, when the first chose nothing
    bool valid;
};
ControllerLists controllerLists{}; // under listLock; written by the worker
std::atomic<void*> directInput{nullptr}; // the game's object, held with a reference
std::atomic<bool> listControllers{false}; // the worker has to make the lists (again)

void** MethodsOf(void* object) { return *static_cast<void***>(object); }

int WINAPI KeepInstance(const void* instance, void* context)
{
    auto& list = *static_cast<InstanceList*>(context);
    const DWORD size = *static_cast<const DWORD*>(instance); // dwSize comes first
    if (list.count == MaxInstances || size > MaxInstanceSize) {
        list.whole = false;
        return 0; // DIENUM_STOP
    }
    memcpy(list.instances[list.count++], instance, size);
    return 1; // DIENUM_CONTINUE
}

// What the checks of one search cost, for the log.
unsigned checksFromList = 0, checksFromWindows = 0;
unsigned passesFromList = 0;
double windowsCheckMs = 0.0;
unsigned opens = 0, failedOpens = 0; // CreateDevice calls of the search
long lastOpenError = 0;

double NowMs()
{
    static double toMs = 0.0;
    LARGE_INTEGER value;
    if (toMs == 0.0) {
        QueryPerformanceFrequency(&value);
        toMs = 1000.0 / static_cast<double>(value.QuadPart);
    }
    QueryPerformanceCounter(&value);
    return static_cast<double>(value.QuadPart) * toMs;
}

// Worker only. XInput pads have "IG_" in their device path. The game's own
// DirectInput search leaves those out (0x140510220 looks for the same mark).
// A path that cannot be read counts as a pad DirectInput may have.
void ReadPadPath(ListedPad& pad)
{
    wchar_t path[512] = {};
    UINT size = static_cast<UINT>(std::size(path)); // characters for this query
    const UINT got = GetRawInputDeviceInfoW(pad.device, RIDI_DEVICENAME, path, &size);
    pad.named = got != 0 && got != static_cast<UINT>(-1);
    pad.xinput = false;
    if (!pad.named) return;
    path[std::size(path) - 1] = 0;
    for (const wchar_t* at = path; *at; ++at)
        if ((at[0] == L'I' || at[0] == L'i') && (at[1] == L'G' || at[1] == L'g') && at[2] == L'_')
            pad.xinput = true;
}

// Worker only. True when there is a joystick or gamepad for DirectInput that
// was not there last time; the first listing only records them. A pad that
// went away is no reason to search.
bool NewDirectInputPad()
{
    static bool known = false;
    static RAWINPUTDEVICELIST devices[MaxListed];
    static ListedPad pads[MaxListed];
    static UINT lastOverflow = 0;
    UINT count = MaxListed;
    const UINT listed = GetRawInputDeviceList(devices, &count, sizeof(RAWINPUTDEVICELIST));
    bool found = false;
    bool changed = !known;
    if (listed == static_cast<UINT>(-1)) {
        // More than fit: count now holds how many there are, of any kind.
        found = count != lastOverflow;
        changed |= found;
        lastOverflow = count;
        listedForDirectInput.store(-1);
    } else {
        lastOverflow = 0;
        UINT padCount = 0;
        int forDirectInput = 0;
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
            ListedPad& pad = pads[padCount++];
            pad = {devices[i].hDevice,
                   (info.hid.dwVendorId & 0xFFFF) | (info.hid.dwProductId << 16), false, false};
            // Handles are not reused at once, so a pad pulled and put back
            // is a new one even when the count is the same. Only this thread
            // writes the list, so it reads it without the lock.
            bool seen = false;
            for (UINT last = 0; last < listedPadCount && !seen; ++last)
                if (listedPads[last].device == pad.device && listedPads[last].named) {
                    pad = listedPads[last];
                    seen = true;
                }
            if (!seen) {
                ReadPadPath(pad);
                for (UINT last = 0; last < listedPadCount && !seen; ++last)
                    seen = listedPads[last].device == pad.device;
                if (!seen) changed = true;
                if (!seen && !pad.xinput) found = true;
            }
            if (!pad.xinput) ++forDirectInput;
        }
        if (padCount != listedPadCount) changed = true;
        AcquireSRWLockExclusive(&listLock);
        for (UINT i = 0; i < padCount; ++i)
            listedPads[i] = pads[i];
        listedPadCount = padCount;
        ReleaseSRWLockExclusive(&listLock);
        listedForDirectInput.store(forDirectInput);
    }
    if (changed) listControllers.store(true);
    const bool first = !known;
    known = true;
    return found && !first;
}

// Worker only. Lists what the game's search would. The lists are used only if
// they have every pad of the raw input list that is DirectInput's: a pad just
// plugged in may be missing from DirectInput for a moment, and then the game
// makes its own passes, as it does without this.
void ListControllers()
{
    void* const object = directInput.load();
    if (!object || !listControllers.exchange(false)) return;
    static ControllerLists lists;
    const double start = NowMs();
    const DInputHidSearch guarded; // a device that does not answer would hold this thread
    const auto enumerate = reinterpret_cast<EnumDevicesFn>(MethodsOf(object)[4]);
    const auto pass = [&](InstanceList& list, DWORD flags) {
        list.count = 0;
        list.whole = true;
        return enumerate(object, GameControllers, &KeepInstance, &list, flags) >= 0 && list.whole;
    };
    lists.valid = pass(lists.forceFeedback, ForceFeedbackOnly | AttachedOnly) &&
                  pass(lists.all, AttachedOnly) && listedForDirectInput.load() >= 0;
    for (UINT i = 0; i < listedPadCount && lists.valid; ++i) {
        if (listedPads[i].xinput) continue;
        bool there = false;
        for (uint32_t j = 0; j < lists.all.count && !there; ++j) {
            uint32_t product; // guidProduct.Data1, after dwSize and guidInstance
            memcpy(&product, lists.all.instances[j] + 20, sizeof(product));
            there = product == listedPads[i].product;
        }
        lists.valid = there;
    }
    int controllers = 0;
    for (uint32_t j = 0; j < lists.all.count; ++j) {
        uint32_t product;
        memcpy(&product, lists.all.instances[j] + 20, sizeof(product));
        bool xinput = false;
        for (UINT i = 0; i < listedPadCount && !xinput; ++i)
            xinput = listedPads[i].xinput && listedPads[i].product == product;
        controllers += !xinput;
    }
    directInputControllers.store(lists.valid ? controllers : -1);
    AcquireSRWLockExclusive(&listLock);
    controllerLists = lists;
    ReleaseSRWLockExclusive(&listLock);
    static int logged = 0;
    if (logged < 16) {
        ++logged;
        HookLog("Input: DirectInput controllers listed in the background in %.1f ms (%u, %u with "
                "force feedback, %s)\n", NowMs() - start, lists.all.count, lists.forceFeedback.count,
                lists.valid ? "ready for the next search" : "incomplete, not used");
    }
}

// The game asks this of every controller a DirectInput search lists, and its
// own answer (0x140510220) goes through every Plug and Play device of the
// machine over WMI each time. The list has the same ids and the same mark.
// 1 or 0 when it is sure, -1 when the game has to look for itself: a GUID that
// is not made of the two ids, a controller not listed, or a path not read.
int IsXInputProduct(const GUID* product)
{
    static constexpr uint8_t PidVid[8] = {0, 0, 'P', 'I', 'D', 'V', 'I', 'D'};
    if (!product || product->Data2 != 0 || product->Data3 != 0 ||
        memcmp(product->Data4, PidVid, sizeof(PidVid)) != 0)
        return -1;
    int answer = -1;
    bool unread = false;
    AcquireSRWLockExclusive(&listLock); // the worker only copies under it
    for (UINT i = 0; i < listedPadCount; ++i) {
        if (listedPads[i].product != product->Data1) continue;
        if (listedPads[i].xinput) {
            answer = 1;
            break;
        }
        if (!listedPads[i].named) unread = true;
        answer = 0;
    }
    ReleaseSRWLockExclusive(&listLock);
    return answer == 0 && unread ? -1 : answer;
}

// See DirectInputOffset. The methods other than EnumDevices go to the real
// object with the arguments they came with: all of them are integers or
// pointers, so only their number matters.
template<int Method, typename... Args>
uintptr_t WINAPI PassOn(void*, Args... args)
{
    void* const object = directInput.load();
    return reinterpret_cast<uintptr_t(WINAPI*)(void*, Args...)>(MethodsOf(object)[Method])(
        object, args...);
}

long WINAPI ProxyEnumDevices(void*, DWORD type, EnumCallback callback, void* context, DWORD flags)
{
    static InstanceList list; // game thread only; the callback runs without the lock
    if (type == GameControllers &&
        (flags == AttachedOnly || flags == (ForceFeedbackOnly | AttachedOnly))) {
        AcquireSRWLockExclusive(&listLock);
        const bool valid = controllerLists.valid;
        if (valid)
            list = flags == AttachedOnly ? controllerLists.all : controllerLists.forceFeedback;
        ReleaseSRWLockExclusive(&listLock);
        if (valid) {
            ++passesFromList;
            for (uint32_t i = 0; i < list.count; ++i)
                if (!callback(list.instances[i], context)) break;
            return 0; // DI_OK
        }
    }
    void* const object = directInput.load();
    return reinterpret_cast<EnumDevicesFn>(MethodsOf(object)[4])(object, type, callback, context, flags);
}

// CreateDevice, for the log: why a listed controller was not taken.
long WINAPI ProxyCreateDevice(void*, const GUID* instance, void** device, void* outer)
{
    void* const object = directInput.load();
    const long result = reinterpret_cast<long(WINAPI*)(void*, const GUID*, void**, void*)>(
        MethodsOf(object)[3])(object, instance, device, outer);
    ++opens;
    if (result < 0) {
        ++failedOpens;
        lastOpenError = result;
    }
    return result;
}

using Arg = uintptr_t;
void* const proxyMethods[] = { // IDirectInput8, A or W
    (void*)&PassOn<0, Arg, Arg>,                // QueryInterface
    (void*)&PassOn<1>,                          // AddRef
    (void*)&PassOn<2>,                          // Release
    (void*)&ProxyCreateDevice,                  // CreateDevice
    (void*)&ProxyEnumDevices,                   // EnumDevices
    (void*)&PassOn<5, Arg>,                     // GetDeviceStatus
    (void*)&PassOn<6, Arg, Arg>,                // RunControlPanel
    (void*)&PassOn<7, Arg, Arg>,                // Initialize
    (void*)&PassOn<8, Arg, Arg, Arg>,           // FindDevice
    (void*)&PassOn<9, Arg, Arg, Arg, Arg, Arg>, // EnumDevicesBySemantics
    (void*)&PassOn<10, Arg, Arg, Arg, Arg>,     // ConfigureDevices
};
struct { void* const* methods; } DirectInputProxy{proxyMethods};

// Game thread. The object is made once by the game and kept; the reference is
// for the worker, which may be listing while the game closes.
void WatchDirectInput(uintptr_t pad)
{
    void* const object = *reinterpret_cast<void**>(pad + DirectInputOffset);
    if (!object || object == directInput.load()) return;
    reinterpret_cast<unsigned long(WINAPI*)(void*)>(MethodsOf(object)[1])(object); // AddRef
    directInput.store(object);
    listControllers.store(true);
}

// Puts the proxy in place while the game searches for a pad.
struct ProxyScope {
    void** place = nullptr;
    ProxyScope(uintptr_t pad, bool wanted)
    {
        void** const at = reinterpret_cast<void**>(pad + DirectInputOffset);
        if (!wanted || !*at || *at != directInput.load()) return;
        place = at;
        *place = &DirectInputProxy;
    }
    ~ProxyScope()
    {
        if (place && *place == &DirectInputProxy) *place = directInput.load();
    }
};

int __fastcall XInputCheck(const GUID* product)
{
    if (GameplayHooks_IsActive()) {
        const int answer = IsXInputProduct(product);
        if (answer >= 0) {
            ++checksFromList;
            return answer;
        }
    }
    const double start = NowMs();
    int answer;
    if constexpr (LAG_BACKEND_TIMING_ENABLED) {
        LagDiagnosticScope timing(LagMetric::InputWmi);
        answer = originalXInputCheck(product);
    } else {
        answer = originalXInputCheck(product);
    }
    ++checksFromWindows;
    windowsCheckMs += NowMs() - start;
    return answer;
}

// No lock is held across a driver call. This worker performs the discovery I/O;
// a DirectInput search the lists cannot serve still does its own.
DWORD WINAPI Worker(void*)
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED); // for EnumDevices; the thread lives as long as the game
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
        if (padListRequested.exchange(false)) {
            const bool newPad = NewDirectInputPad();
            ListControllers(); // before the game thread hears of the pad
            if (newPad)
                padsChanged.store(true);
            ++listings;
        }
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

bool WorkerLists()
{
    const auto status = workerStatus.load();
    return status == WorkerStatus::Starting || status == WorkerStatus::Ready;
}

// Whether the list has a DirectInput pad no slot holds. True when not known.
bool UnheldDirectInputPad(uintptr_t pad)
{
    const int controllers = directInputControllers.load();
    const int listed = controllers >= 0 ? controllers : listedForDirectInput.load();
    int held = 0;
    for (uint32_t slot = 0; slot < XUSER_MAX_COUNT; ++slot)
        held += SlotKind(pad, slot) == DirectInputKind;
    return listed < 0 || listed > held;
}

void RequestPadList(ULONGLONG now)
{
    lastPadListRequest = now;
    padListRequested.store(true);
    if (wakeEvent)
        SetEvent(wakeEvent);
}

// Whenever an empty slot asks, which with fewer than four pads is every frame.
// A slot that holds a pad owes no search. The game leaves the bit set there
// (from the start of the game, or from the search that filled it) and would
// spend it in the frame the pad is pulled. Without the worker's list a
// DirectInput pad keeps it: nothing else would look for that pad again.
void WatchSlots(uintptr_t pad, ULONGLONG now)
{
    // The netplay session: loading, every game, and the results and character
    // select between them, until the player is on the way back to the lobby.
    const bool match = Netplay_IsActive() && !Spectate_IsViewing();
    if (!match) lostInMatch = false;
    for (uint32_t slot = 0; slot < XUSER_MAX_COUNT; ++slot) {
        const uint8_t kind = SlotKind(pad, slot);
        if (kind != 0) lostKind[slot] = 0;
        if (kind == 0 && heldKind[slot] != 0) {
            lostKind[slot] = heldKind[slot];
            slotLostAt[slot] = now;
            if (match && usedInMatch[slot]) lostInMatch = true;
            if (heldKind[slot] == DirectInputKind && WorkerLists()) {
                lostPending = true;
                lostListing = false;
                lostAt = now;
            }
        }
        if (!match || kind == 0)
            usedInMatch[slot] = false;
        else if (*reinterpret_cast<const uint32_t*>(pad + SlotButtonsOffset + slot * 0x2E0) != 0)
            usedInMatch[slot] = true;
        if (kind >= FirstXInputKind || (kind == DirectInputKind && WorkerLists()))
            *reinterpret_cast<uint32_t*>(pad + SlotFlagsOffset + slot * 0x2E0) &= ~SearchDirectInput;
        heldKind[slot] = kind;
    }
}

// The slot a pad found now should go to. The game fills the lowest empty one,
// but outside the lobby and online matches a player is read from one slot
// only. With an XInput pad in slot 0 when a stick was found, player 1 was on
// slot 1; that pad gone, the stick put back went to slot 0 and was dead until
// the main menu (Josh's log of 2026-12-21, 17:46). So a pad goes back to the
// slot that lost one: one of the same kind if there is any, of those the ones
// lost last, and of a stick that had several slots the lowest first.
uint32_t SlotForPad(uintptr_t pad, uint32_t lowest, bool xinput)
{
    constexpr ULONGLONG LostTogetherMs = 1000;
    for (const bool sameKind : {true, false}) {
        ULONGLONG last = 0;
        bool any = false;
        const auto candidate = [&](uint32_t slot) {
            return SlotKind(pad, slot) == 0 && lostKind[slot] != 0 &&
                   (!sameKind || (lostKind[slot] >= FirstXInputKind) == xinput);
        };
        for (uint32_t slot = 0; slot < XUSER_MAX_COUNT; ++slot)
            if (candidate(slot) && (!any || slotLostAt[slot] > last)) {
                last = slotLostAt[slot];
                any = true;
            }
        for (uint32_t slot = 0; slot < XUSER_MAX_COUNT && any; ++slot)
            if (candidate(slot) && last - slotLostAt[slot] < LostTogetherMs) return slot;
    }
    return lowest;
}

// A search still owed to the slot chosen before goes with the choice.
void ChooseSlot(uintptr_t pad, uint32_t slot)
{
    if (slot == searchedSlot) return;
    auto& before = *reinterpret_cast<uint32_t*>(pad + SlotFlagsOffset + searchedSlot * 0x2E0);
    if (SlotKind(pad, searchedSlot) == 0 && (before & SearchDirectInput)) {
        before &= ~SearchDirectInput;
        *reinterpret_cast<uint32_t*>(pad + SlotFlagsOffset + slot * 0x2E0) |= SearchDirectInput;
    }
    searchedSlot = slot;
}

// In an online session, with a pad that has been played with and none lost: a
// pad plugged in now is an extra one.
bool NewPadCanWait()
{
    if (lostInMatch) return false;
    for (const bool used : usedInMatch)
        if (used) return true;
    return false; // not online, or no pad in use: it may be the one to play with
}

// Whether a DirectInput pad that dropped out is still plugged in.
bool LostPadStillListed(uintptr_t pad, ULONGLONG now)
{
    if (!lostPending) return false;
    if (!lostListing) {
        if (now - lostAt < LostPadListDelayMs) return false;
        lostListing = true;
        lostListingFrom = listings.load();
        RequestPadList(now);
        return false;
    }
    if (padListRequested.load() || listings.load() == lostListingFrom) return false;
    lostPending = lostListing = false;
    return UnheldDirectInputPad(pad);
}

// Game thread, for the empty slot that is to be filled (SlotForPad).
void SearchDirectInputAgain(uintptr_t pad, uint32_t slot, uint32_t& flags, ULONGLONG now)
{
    WatchDirectInput(pad);
    if (now - lastPadListRequest >= PadListIntervalMs)
        RequestPadList(now);
    const bool lostPad = LostPadStillListed(pad, now);
    bool newPad = false;
    static bool waiting = false;
    if (padsChanged.load()) {
        if (!lostPad && NewPadCanWait()) {
            if (!waiting)
                HookLog("Input: a DirectInput pad was plugged in; it is looked for back in the lobby\n");
            waiting = true;
        } else {
            waiting = false;
            padsChanged.store(false);
            newPad = true;
        }
    }
    const bool rescan = rescanRequested.exchange(false);
    if (!newPad && !lostPad && !rescan)
        return;
    searchRetries = 0;
    if (newPad || lostPad)
        newPadUnsearched = true;
    if (rescan)
        ownPasses = true; // Steam knows of a pad the lists may not have
    // Stored as well as passed: this call can be inside the game's one second
    // between attempts, or waiting for the XInput snapshot.
    *reinterpret_cast<uint32_t*>(pad + SlotFlagsOffset + slot * 0x2E0) |= SearchDirectInput;
    flags |= SearchDirectInput;
    static int logged = 0;
    if (logged < 16) {
        ++logged;
        HookLog("Input: controller rescan (%s); pad slot %u looks for DirectInput pads again; slots "
                "hold kinds %u/%u/%u/%u, empty ones had %u/%u/%u/%u\n",
                newPad ? "new pad" : lostPad ? "lost pad" : "lobby", slot, SlotKind(pad, 0),
                SlotKind(pad, 1), SlotKind(pad, 2), SlotKind(pad, 3), lostKind[0], lostKind[1],
                lostKind[2], lostKind[3]);
    }
}

// A search that found a DirectInput pad says nothing about a second one that
// was plugged with it (a hub): when the list has one more, the slot that is
// now to be filled gets a search too. The same goes for a new
// DirectInput pad when XInput filled the slot that was to find it.
void AfterSearch(uintptr_t pad, uint32_t slot, uint32_t flags, double tookMs)
{
    if (!(flags & SearchDirectInput))
        return;
    const uint8_t kind = SlotKind(pad, slot);
    const uint32_t stored = *reinterpret_cast<const uint32_t*>(pad + SlotFlagsOffset + slot * 0x2E0);
    if (kind == 0 && (stored & SearchDirectInput))
        return; // the game has not looked yet: it does once a second
    const bool filledByXInput = kind >= FirstXInputKind;
    const bool next = kind == DirectInputKind ? UnheldDirectInputPad(pad)
                                              : filledByXInput && newPadUnsearched;
    ownPasses = false;
    // Not when Windows had to be asked about a controller: that freezes.
    const bool again = kind == 0 && passesFromList && !checksFromWindows &&
                       directInputControllers.load() >= 0 && UnheldDirectInputPad(pad) &&
                       searchRetries < MaxSearchRetries;
    if (kind == DirectInputKind) searchRetries = 0;
    if (!filledByXInput) {
        newPadUnsearched = false;
        lostInMatch = false;
        static int logged = 0;
        if (logged < 32) {
            ++logged;
            HookLog("Input: the DirectInput search for pad slot %u took %.1f ms (controllers listed %s; "
                    "%u checks answered from the pad list, %u by Windows in %.1f ms; %u opened, %u "
                    "failed, last error 0x%08lX) and found %s%s\n",
                    slot, tookMs, passesFromList ? "in the background" : "by the search",
                    checksFromList, checksFromWindows, windowsCheckMs,
                    opens, failedOpens, static_cast<unsigned long>(lastOpenError) & 0xFFFFFFFFul,
                    kind == DirectInputKind ? "a pad" : "none", again ? "; it is made again" : "");
        }
    }
    if (again) {
        ++searchRetries;
        newPadUnsearched = true;
        *reinterpret_cast<uint32_t*>(pad + SlotFlagsOffset + slot * 0x2E0) |= SearchDirectInput;
        listControllers.store(true); // a fresh list for it
        RequestPadList(GetTickCount64());
        return;
    }
    if (!next)
        return;
    for (uint32_t lowest = 0; lowest < XUSER_MAX_COUNT; ++lowest) {
        if (SlotKind(pad, lowest) != 0)
            continue;
        const uint32_t other = SlotForPad(pad, lowest, false);
        *reinterpret_cast<uint32_t*>(pad + SlotFlagsOffset + other * 0x2E0) |= SearchDirectInput;
        searchedSlot = other;
        return;
    }
}

uint8_t __fastcall Redetect(uintptr_t pad, uint32_t slot, uint32_t flags)
{
    if (!GameplayHooks_IsActive() || slot >= XUSER_MAX_COUNT || SlotKind(pad, slot) != 0)
        return originalDetect(pad, slot, flags);
    const ULONGLONG now = GetTickCount64();
    WatchSlots(pad, now);
    const uint32_t asking = slot;
    const bool ready = workerStatus.load() == WorkerStatus::Ready && PrepareSnapshot(pad);
    if (WorkerLists()) { // without it the snapshot does not say which kind is found
        bool xinput = false;
        for (const Sample& sample : discovery)
            xinput |= ready && sample.stateResult == ERROR_SUCCESS;
        slot = SlotForPad(pad, asking, xinput);
        ChooseSlot(pad, slot);
        const uint32_t stored = *reinterpret_cast<const uint32_t*>(pad + SlotFlagsOffset + slot * 0x2E0);
        // The stored bit only when a search is owed: every slot starts with
        // it, and the lobby asks for the upper ones without it on purpose.
        flags = slot != asking ? stored
                               : flags | (newPadUnsearched ? stored & SearchDirectInput : 0);
    }
    SearchDirectInputAgain(pad, slot, flags, now);
    checksFromList = checksFromWindows = passesFromList = 0;
    windowsCheckMs = 0.0;
    opens = failedOpens = 0;
    lastOpenError = 0;
    const auto status = workerStatus.load();
    uint8_t found;
    double start = 0.0;
    if (status == WorkerStatus::Starting || status == WorkerStatus::Ready) {
        if (!ready)
            return 0;
        // Keep native slot assignment, subtype mapping and DirectInput fallback.
        // The snapshot stays coherent for both API calls throughout this dispatch.
        struct Scope {
            bool previous = inDiscovery;
            Scope() { inDiscovery = true; }
            ~Scope() { inDiscovery = previous; }
        } scope;
        ProxyScope proxy(pad, (flags & SearchDirectInput) && !ownPasses);
        start = NowMs();
        if constexpr (LAG_BACKEND_TIMING_ENABLED) {
            LagDiagnosticScope timing(LagMetric::PadDetect);
            found = originalDetect(pad, slot, flags);
        } else {
            found = originalDetect(pad, slot, flags);
        }
    } else {
        start = NowMs();
        found = originalDetect(pad, slot, flags);
    }
    AfterSearch(pad, slot, flags, NowMs() - start);
    return slot == asking ? found : 0; // the slot that asked is still empty
}
}

void XInputDiscovery_RequestRescan()
{
    for (auto& generation : generations) ++generation;
    rescanRequested.store(true);
}

void XInputDiscovery_Init()
{
    HookLog("Input: controller search of commit %.7s%s\n", UMVC3HOOK_GIT_COMMIT,
            UMVC3HOOK_GIT_DIRTY ? " with changes" : "");
    // All hooks are created before any are queued, so a create failure
    // cannot enable cached discovery without intercepting its API calls.
    const struct { uintptr_t address; void* hook; void** original; } hooks[] = {
        {0x140514950, (void*)&Redetect, (void**)&originalDetect},
        {0x1409981C1, (void*)&ReadState, (void**)&originalState},
        {0x1409981E5, (void*)&ReadCaps, (void**)&originalCaps},
        {0x140510220, (void*)&XInputCheck, (void**)&originalXInputCheck},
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
