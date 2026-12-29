#include "../pch.h"
#include "dinput_hid_stringfix.h"
#include "gameplay_hooks.h"
#include "lag_diagnostics.h"
#include "mk10utils.h"
#include <hidsdi.h>
#include <algorithm>
#include <atomic>
#include <cwchar>
#include <iterator>

extern void HookLog(const char* fmt, ...);

// A HID device that does not answer when asked for its name froze the game for
// minutes (uploaded logs of 2026-12, one of them a keyboard with a display in
// it). sPad::initJoyPad (0x140513f10) calls IDirectInput8::EnumDevices on the
// game thread, DirectInput asks each HID device it lists for its product
// string (hid.dll HidD_GetProductString, a synchronous DeviceIoControl), and a
// device that stays silent holds the call for about ten seconds, on every pass
// of every search. The game has no use for the name.
//
// While a thread searches (the game's in initJoyPad, or the worker of
// xinput_discovery.cpp, which lists the devices ahead of it), a name request
//  - for a device that is no joystick, gamepad or multi-axis controller is not
//    sent: it fails at once, as it would have after the wait;
//  - for a controller is sent, and cancelled from a watchdog thread
//    (CancelSynchronousIo) when it has not come back in RequestLimitMs;
//  - for a controller that was cut off or slow once is not sent again this
//    session: it gets the answer it gave before, if it gave one. The game
//    compares the opened pad's product name with the JOYPAD/ProductName it
//    saved (initJoyPad), so a pad keeps one name through a session.
// Nothing is kept between runs, and other threads' requests (Steam's, the
// controller list of environment_log.cpp) are left alone.
namespace {
constexpr uintptr_t InitJoyPadAddress = 0x140513f10; // sPad::initJoyPad
constexpr ULONGLONG RequestLimitMs = 250;            // an answer takes a few ms
constexpr DWORD WatchdogPollMs = 20;

using StringFn = BOOLEAN(__stdcall*)(HANDLE, PVOID, ULONG);
using AttributesFn = BOOLEAN(__stdcall*)(HANDLE, PHIDD_ATTRIBUTES);
using GetPreparsedFn = BOOLEAN(__stdcall*)(HANDLE, PHIDP_PREPARSED_DATA*);
using FreePreparsedFn = BOOLEAN(__stdcall*)(PHIDP_PREPARSED_DATA);
using GetCapsFn = NTSTATUS(__stdcall*)(PHIDP_PREPARSED_DATA, PHIDP_CAPS);
using InitJoyPadFn = uint8_t(__fastcall*)(uint64_t, uint64_t);

constexpr const char* StringNames[] = {
    "HidD_GetProductString", "HidD_GetManufacturerString", "HidD_GetSerialNumberString"};
StringFn originalString[std::size(StringNames)] = {};
InitJoyPadFn originalInitJoyPad = nullptr;
AttributesFn getAttributes = nullptr;
GetPreparsedFn getPreparsed = nullptr;
FreePreparsedFn freePreparsed = nullptr;
GetCapsFn getCaps = nullptr;

thread_local int searchDepth = 0;       // this thread is searching
thread_local HANDLE ownThread = nullptr; // a real handle to this thread

// What Windows itself knows of the device; reading it does not reach the device.
struct DeviceKey {
    uint16_t vendor = 0, product = 0, version = 0, usagePage = 0, usage = 0;
    bool known = false; // false: nothing could be read, the device is not remembered
    bool operator==(const DeviceKey& o) const
    {
        return vendor == o.vendor && product == o.product && version == o.version &&
               usagePage == o.usagePage && usage == o.usage;
    }
};

// Under tableLock: the game thread and the worker can both be searching.
SRWLOCK tableLock = SRWLOCK_INIT;
DeviceKey refused[48]; // not controllers; kept so each is logged once
unsigned refusedCount = 0;
struct Controller {
    DeviceKey key;
    bool silent = false;                             // not asked again
    bool answered[std::size(StringNames)] = {};
    wchar_t answer[std::size(StringNames)][128] = {}; // what it said while it answered
};
Controller controllers[16];
unsigned controllerCount = 0;

// The requests the watchdog looks after, one a searching thread. `lock` is held by the watchdog across
// the cancel and taken by the caller before it leaves, so a cancel can never
// land on a later, unrelated call of that thread.
SRWLOCK lock = SRWLOCK_INIT;
HANDLE wakeEvent = nullptr;
struct Request {
    HANDLE thread = nullptr; // null: free
    ULONGLONG started = 0;
};
Request requests[2];

DeviceKey ReadKey(HANDLE device)
{
    DeviceKey key;
    HIDD_ATTRIBUTES attributes = {};
    attributes.Size = sizeof(attributes);
    PHIDP_PREPARSED_DATA preparsed = nullptr;
    if (!getAttributes(device, &attributes) || !getPreparsed(device, &preparsed) || !preparsed)
        return key;
    HIDP_CAPS caps = {};
    if (getCaps(preparsed, &caps) == HIDP_STATUS_SUCCESS) {
        key.vendor = attributes.VendorID;
        key.product = attributes.ProductID;
        key.version = attributes.VersionNumber;
        key.usagePage = caps.UsagePage;
        key.usage = caps.Usage;
        key.known = true;
    }
    freePreparsed(preparsed);
    return key;
}

// Generic desktop page: joystick (4), gamepad (5), multi-axis controller (8).
bool IsController(const DeviceKey& key)
{
    return key.usagePage == 1 && (key.usage == 4 || key.usage == 5 || key.usage == 8);
}

Controller* FindController(const DeviceKey& key)
{
    for (unsigned i = 0; i < controllerCount; ++i)
        if (controllers[i].key == key) return &controllers[i];
    if (controllerCount == std::size(controllers)) return nullptr;
    controllers[controllerCount].key = key;
    return &controllers[controllerCount++];
}

DWORD WINAPI Watchdog(void*)
{
    for (;;) {
        WaitForSingleObject(wakeEvent, INFINITE);
        for (;;) {
            AcquireSRWLockExclusive(&lock);
            bool active = false;
            for (const Request& request : requests) {
                if (!request.thread) continue;
                active = true;
                // Repeated until the call returns: the first may come before
                // the thread has entered the kernel.
                if (GetTickCount64() - request.started >= RequestLimitMs)
                    CancelSynchronousIo(request.thread);
            }
            ReleaseSRWLockExclusive(&lock);
            if (!active) break;
            Sleep(WatchdogPollMs);
        }
    }
}

BOOLEAN Guarded(unsigned which, HANDLE device, PVOID buffer, ULONG length)
{
    const StringFn original = originalString[which];
    if (searchDepth <= 0) return original(device, buffer, length);

    const DeviceKey key = ReadKey(device);
    if (key.known && !IsController(key)) {
        AcquireSRWLockExclusive(&tableLock);
        bool logged = refusedCount == std::size(refused);
        for (unsigned i = 0; i < refusedCount && !logged; ++i) logged = refused[i] == key;
        if (!logged) refused[refusedCount++] = key;
        ReleaseSRWLockExclusive(&tableLock);
        if (!logged)
            HookLog("Input: DirectInput asked HID device %04X:%04X (usage %X/%X) for its name; "
                    "not a game controller, so the request is not sent\n",
                    key.vendor, key.product, key.usagePage, key.usage);
        SetLastError(ERROR_GEN_FAILURE);
        return FALSE;
    }
    AcquireSRWLockExclusive(&tableLock);
    Controller* controller = key.known ? FindController(key) : nullptr;
    const bool silent = controller && controller->silent;
    const bool kept = silent && controller->answered[which] && buffer && length >= sizeof(wchar_t);
    if (kept) {
        const size_t room = length / sizeof(wchar_t);
        wcsncpy(static_cast<wchar_t*>(buffer), controller->answer[which], room);
        static_cast<wchar_t*>(buffer)[room - 1] = L'\0';
    }
    ReleaseSRWLockExclusive(&tableLock);
    if (silent) {
        if (kept) return TRUE;
        SetLastError(ERROR_GEN_FAILURE);
        return FALSE;
    }

    if (!ownThread &&
        !DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &ownThread,
                         0, FALSE, DUPLICATE_SAME_ACCESS))
        ownThread = nullptr;
    const ULONGLONG started = GetTickCount64();
    Request* watched = nullptr;
    if (ownThread) {
        AcquireSRWLockExclusive(&lock);
        for (Request& request : requests)
            if (!watched && !request.thread) watched = &request;
        if (watched) *watched = {ownThread, started};
        ReleaseSRWLockExclusive(&lock);
        if (watched) SetEvent(wakeEvent);
    }
    const BOOLEAN result = original(device, buffer, length);
    const DWORD error = GetLastError();
    if (watched) {
        AcquireSRWLockExclusive(&lock);
        watched->thread = nullptr;
        ReleaseSRWLockExclusive(&lock);
    }
    const ULONGLONG took = GetTickCount64() - started;
    AcquireSRWLockExclusive(&tableLock);
    if (took >= RequestLimitMs) {
        // Slow even when the cancel did nothing: not asked again either way.
        if (controller) controller->silent = true;
    } else if (result && controller && buffer && length >= sizeof(wchar_t)) {
        wchar_t* answer = controller->answer[which];
        const size_t count = std::min<size_t>(length / sizeof(wchar_t), std::size(controller->answer[which]));
        wcsncpy(answer, static_cast<const wchar_t*>(buffer), count);
        answer[count - 1] = L'\0';
        controller->answered[which] = true;
    }
    ReleaseSRWLockExclusive(&tableLock);
    if (took >= RequestLimitMs)
        HookLog("Input: HID controller %04X:%04X (usage %X/%X) did not answer %s for %llu ms "
                "(%s, result %u)%s\n",
                key.vendor, key.product, key.usagePage, key.usage, StringNames[which],
                static_cast<unsigned long long>(took),
                !watched ? "not watched" : took < 2 * RequestLimitMs ? "cut off"
                                                                     : "the cancel did not end it at once",
                static_cast<unsigned>(result),
                controller ? "; it is not asked again this session" : "");
    SetLastError(error);
    return result;
}

template<unsigned Which>
BOOLEAN __stdcall GuardedString(HANDLE device, PVOID buffer, ULONG length)
{
    return Guarded(Which, device, buffer, length);
}

uint8_t __fastcall SearchDirectInput(uint64_t pad, uint64_t argument)
{
    LagDiagnosticScope diagnostic(LagMetric::DirectInputFind);
    const DInputHidSearch search;
    return originalInitJoyPad(pad, argument);
}
} // namespace

DInputHidSearch::DInputHidSearch() { ++searchDepth; }
DInputHidSearch::~DInputHidSearch() { --searchDepth; }

void DInputHidStringFix_Init()
{
    // The search hook also carries the DirectInput discovery timing, so it is
    // installed whether or not the guard can be.
    const LPVOID search = reinterpret_cast<LPVOID>(_addr(InitJoyPadAddress));
    MH_STATUS status = GameplayHooks_Create(search, reinterpret_cast<LPVOID>(&SearchDirectInput),
                                            reinterpret_cast<LPVOID*>(&originalInitJoyPad));
    if (status != MH_OK) {
        HookLog("Input: DirectInput search hook failed (%d); HID name requests are not guarded\n",
                status);
        return;
    }
    GameplayHooks_QueueEnable(search);

    // Loaded here and never freed: its functions are detoured below.
    const HMODULE hid = LoadLibraryW(L"hid.dll");
    const auto find = [hid](const char* name) {
        return hid ? reinterpret_cast<void*>(GetProcAddress(hid, name)) : nullptr;
    };
    getAttributes = reinterpret_cast<AttributesFn>(find("HidD_GetAttributes"));
    getPreparsed = reinterpret_cast<GetPreparsedFn>(find("HidD_GetPreparsedData"));
    freePreparsed = reinterpret_cast<FreePreparsedFn>(find("HidD_FreePreparsedData"));
    getCaps = reinterpret_cast<GetCapsFn>(find("HidP_GetCaps"));
    wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const HANDLE watchdog = getAttributes && getPreparsed && freePreparsed && getCaps && wakeEvent
        ? CreateThread(nullptr, 0, Watchdog, nullptr, 0, nullptr) : nullptr;
    if (!watchdog) {
        HookLog("Input: HID name requests are not guarded (hid.dll %p, error %lu)\n",
                static_cast<void*>(hid), GetLastError());
        return;
    }
    CloseHandle(watchdog);

    constexpr StringFn detours[] = {&GuardedString<0>, &GuardedString<1>, &GuardedString<2>};
    for (unsigned i = 0; i < std::size(StringNames); ++i) {
        const LPVOID target = find(StringNames[i]);
        status = target ? GameplayHooks_Create(target, reinterpret_cast<LPVOID>(detours[i]),
                                               reinterpret_cast<LPVOID*>(&originalString[i]))
                        : MH_ERROR_FUNCTION_NOT_FOUND;
        if (status == MH_OK)
            GameplayHooks_QueueEnable(target);
        else
            HookLog("Input: %s is not guarded (%d)\n", StringNames[i], status);
    }
}
