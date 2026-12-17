// See environment_log.h.
#include "environment_log.h"

#include <cpuid.h>
#include <psapi.h>
#include <dxgi1_4.h>
#include "d3d9ex.h"
#include "rollback.h"
#include "mod_heap.h"
#include "mk10utils.h" // _addr
#include "thread_watch.h" // THREAD_WATCH
#include <cstdint>
#include <cstdio>
#include <cstring>

extern void HookLog(const char* fmt, ...);

namespace {

// The processor line as written at start-up, kept for the crash report.
char g_processorLine[256] = "processor: not read yet";

void LogProcessor()
{
    char brand[49] = {};
    unsigned regs[4] = {};
    if (__get_cpuid(0x80000000u, &regs[0], &regs[1], &regs[2], &regs[3]) &&
        regs[0] >= 0x80000004u) {
        for (unsigned leaf = 0; leaf < 3; ++leaf) {
            __get_cpuid(0x80000002u + leaf, &regs[0], &regs[1], &regs[2], &regs[3]);
            memcpy(brand + leaf * 16, regs, 16);
        }
    }
    const char* name = brand;
    while (*name == ' ') ++name;
    MEMORYSTATUSEX memory = {};
    memory.dwLength = sizeof(memory);
    GlobalMemoryStatusEx(&memory);
    // The exact chip and its microcode: crash reports where a register changed
    // with nothing writing it are compared across machines by these.
    unsigned signature = 0;
    if (__get_cpuid(1, &regs[0], &regs[1], &regs[2], &regs[3])) signature = regs[0];
    // Eight bytes; the running revision is the high half on Intel and the low
    // half on AMD, so both are printed.
    uint32_t microcode[2] = {};
    DWORD microcodeSize = sizeof(microcode);
    RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                 "Update Revision", RRF_RT_REG_BINARY, nullptr, microcode, &microcodeSize);
    std::snprintf(g_processorLine, sizeof(g_processorLine),
            "processor \"%s\" signature=0x%08X microcode=0x%08X/0x%08X "
            "logical cores=%lu memory=%llu MB",
            *name ? name : "unknown", signature, static_cast<unsigned>(microcode[1]),
            static_cast<unsigned>(microcode[0]), GetActiveProcessorCount(ALL_PROCESSOR_GROUPS),
            static_cast<unsigned long long>(memory.ullTotalPhys >> 20));
    HookLog("Environment: %s\n", g_processorLine);
}

void LogWindows()
{
    // RtlGetVersion: GetVersionEx answers with the manifest's version.
    RTL_OSVERSIONINFOW version = {};
    version.dwOSVersionInfoSize = sizeof(version);
    const HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    using GetVersionFn = LONG(WINAPI*)(RTL_OSVERSIONINFOW*);
    auto getVersion = reinterpret_cast<GetVersionFn>(
        reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion")));
    if (getVersion) getVersion(&version);
    using WineVersionFn = const char*(__cdecl*)();
    auto wineVersion = reinterpret_cast<WineVersionFn>(
        reinterpret_cast<void*>(GetProcAddress(ntdll, "wine_get_version")));
    HookLog("Environment: Windows %lu.%lu build %lu%s%s\n", version.dwMajorVersion,
            version.dwMinorVersion, version.dwBuildNumber, wineVersion ? " under Wine " : "",
            wineVersion ? wineVersion() : "");
}

void LogPower()
{
    SYSTEM_POWER_STATUS status = {};
    if (!GetSystemPowerStatus(&status)) return;
    const char* source = status.ACLineStatus == 1 ? "mains"
        : status.ACLineStatus == 0 ? "BATTERY" : "unknown";
    const bool hasBattery = !(status.BatteryFlag & 128) && status.BatteryFlag != 255;

    // The plan by its well-known GUID; a vendor's own plan is printed raw.
    char plan[64] = "unknown";
    if (const HMODULE powrprof = LoadLibraryA("powrprof.dll")) {
        using GetSchemeFn = DWORD(WINAPI*)(HKEY, GUID**);
        auto getScheme = reinterpret_cast<GetSchemeFn>(
            reinterpret_cast<void*>(GetProcAddress(powrprof, "PowerGetActiveScheme")));
        GUID* scheme = nullptr;
        if (getScheme && getScheme(nullptr, &scheme) == ERROR_SUCCESS && scheme) {
            switch (scheme->Data1) {
            case 0xA1841308u: strcpy(plan, "POWER SAVER"); break;
            case 0x381B4222u: strcpy(plan, "balanced"); break;
            case 0x8C5E7FDAu: strcpy(plan, "high performance"); break;
            case 0xE9A42B02u: strcpy(plan, "ultimate performance"); break;
            default:
                snprintf(plan, sizeof(plan), "%08lX-%04X-%04X", scheme->Data1, scheme->Data2,
                         scheme->Data3);
            }
            LocalFree(scheme);
        }
        FreeLibrary(powrprof);
    }
    // SystemStatusFlag, which older headers still call Reserved1.
    const bool saver = reinterpret_cast<const BYTE*>(&status)[3] == 1;
    char battery[32] = "none";
    if (hasBattery) {
        if (status.BatteryLifePercent <= 100)
            snprintf(battery, sizeof(battery), "%u%%", status.BatteryLifePercent);
        else
            strcpy(battery, "present");
    }
    HookLog("Environment: power source=%s battery=%s battery saver=%s plan=%s\n", source,
            battery, saver ? "ON" : "off", plan);
}

bool StartsWithNoCase(const char* text, const char* prefix, size_t length)
{
    return length && _strnicmp(text, prefix, length) == 0 &&
           (text[length] == '\\' || text[length] == '/');
}

// What this process holds on each graphics adapter it draws with, as Windows'
// video memory manager counts it (every Direct3D version's allocations are in
// the figure): dedicated memory, then what has spilled into shared memory,
// each against the budget Windows currently gives the process. dxgi.dll is
// loaded by name: nothing else here needs it.
void DescribeVideoMemory(char* out, size_t size)
{
    snprintf(out, size, "unknown");
    using CreateFactory = HRESULT(WINAPI*)(REFIID, void**);
    const HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
    const auto create = reinterpret_cast<CreateFactory>(reinterpret_cast<void*>(
        dxgi ? GetProcAddress(dxgi, "CreateDXGIFactory1") : nullptr));
    IDXGIFactory1* factory = nullptr;
    if (!create || FAILED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))))
        return;
    int used = 0;
    IDXGIAdapter1* adapter = nullptr;
    for (UINT index = 0; factory->EnumAdapters1(index, &adapter) == S_OK; ++index) {
        IDXGIAdapter3* memory = nullptr;
        // Left at zero by a query that fails; an adapter the game does not
        // draw with holds nothing of ours and is left out.
        DXGI_QUERY_VIDEO_MEMORY_INFO local = {}, shared = {};
        if (SUCCEEDED(adapter->QueryInterface(__uuidof(IDXGIAdapter3),
                                              reinterpret_cast<void**>(&memory)))) {
            memory->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local);
            memory->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared);
            memory->Release();
        }
        adapter->Release();
        if ((local.CurrentUsage || shared.CurrentUsage) && static_cast<size_t>(used) < size)
            used += snprintf(out + used, size - used,
                             "%sadapter %u dedicated %llu of %llu MB, shared %llu of %llu MB",
                             used ? "; " : "", index, local.CurrentUsage >> 20, local.Budget >> 20,
                             shared.CurrentUsage >> 20, shared.Budget >> 20);
    }
    factory->Release();
    if (!used) snprintf(out, size, "nothing reported");
}

// Private committed memory, summed region by region. Windows reports the same
// figure as the process's private bytes; Wine reports zero there, so logs from
// Linux had only the working set, which the system trims at will.
uint64_t PrivateCommittedByRegions()
{
    uint64_t total = 0;
    MEMORY_BASIC_INFORMATION region = {};
    for (uintptr_t address = 0;
         VirtualQuery(reinterpret_cast<const void*>(address), &region, sizeof(region)) == sizeof(region);) {
        if (region.State == MEM_COMMIT && region.Type == MEM_PRIVATE) total += region.RegionSize;
        const uintptr_t next = reinterpret_cast<uintptr_t>(region.BaseAddress) + region.RegionSize;
        if (next <= address) break;
        address = next;
    }
    return total;
}

bool Readable(uintptr_t address, size_t size)
{
    MEMORY_BASIC_INFORMATION region = {};
    if (!address || VirtualQuery(reinterpret_cast<const void*>(address), &region, sizeof(region)) != sizeof(region))
        return false;
    if (region.State != MEM_COMMIT || (region.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
    const uintptr_t end = reinterpret_cast<uintptr_t>(region.BaseAddress) + region.RegionSize;
    return size <= end - address;
}

} // namespace

// The game's own heaps (MtMemoryAllocator's table of 64, 0x140D762F0): bytes
// in use at +8, the most ever in use at +10, capacity at +18, name at +21.
// A class allocates from the slot in bits 23..28 of its DTI's word at +30;
// rMotionList's (DTI 0x140E17EC0) is named because its load is where a full
// heap has been crashing (umvc3.exe+0x5A34E6, null from the allocator).
void EnvironmentLog_GameHeaps(char* out, size_t size)
{
    if (!out || !size) return;
    out[0] = '\0';
    size_t used = 0;
    const auto append = [&](const char* format, auto... values) {
        if (used >= size) return;
        const int written = snprintf(out + used, size - used, format, values...);
        if (written > 0) used += static_cast<size_t>(written);
    };
    const uintptr_t table = static_cast<uintptr_t>(_addr(0x140D762F0));
    if (!Readable(table, 64 * sizeof(uint64_t))) { append("table not readable"); return; }
    // Many slots share one heap (three of them the Resource heap, about fifty
    // the default one): each heap is said once, at its first slot, with the
    // others that are the same heap after it.
    const auto heapAt = [&](unsigned slot) { return reinterpret_cast<const uint64_t*>(table)[slot]; };
    const auto nameOf = [](uintptr_t heap, char* name) {
        for (size_t i = 0; i < 15; ++i) {
            const char c = reinterpret_cast<const char*>(heap + 0x21)[i];
            if (c < 0x20 || c > 0x7E) break;
            name[i] = c;
        }
    };
    for (unsigned slot = 0; slot < 64; ++slot) {
        const uintptr_t heap = heapAt(slot);
        if (!Readable(heap, 0x60)) continue;
        bool seen = false;
        for (unsigned before = 0; before < slot && !seen; ++before) seen = heapAt(before) == heap;
        if (seen) continue;
        const uint64_t inUse = *reinterpret_cast<const uint64_t*>(heap + 0x08);
        const uint64_t peak = *reinterpret_cast<const uint64_t*>(heap + 0x10);
        const uint64_t capacity = *reinterpret_cast<const uint64_t*>(heap + 0x18);
        if (!inUse && !peak) continue;
        char name[16] = {};
        nameOf(heap, name);
        append("%s%u %s %.1f/%.1f/%.1f", used ? "; " : "", slot, name, inUse / 1048576.0, peak / 1048576.0,
               capacity / 1048576.0);
        unsigned same = 0;
        for (unsigned after = slot + 1; after < 64; ++after)
            if (heapAt(after) == heap) {
                if (same < 4) append("%s%u", same ? "," : " (also ", after);
                ++same;
            }
        if (same > 4) append(" and %u more)", same - 4);
        else if (same) append(")");
    }
    const uintptr_t motionDti = static_cast<uintptr_t>(_addr(0x140E17EC0));
    if (Readable(motionDti, 0x38)) {
        const unsigned slot = (*reinterpret_cast<const uint32_t*>(motionDti + 0x30) >> 23) & 0x3F;
        char name[16] = {};
        if (Readable(heapAt(slot), 0x60)) nameOf(heapAt(slot), name);
        append(" | motion lists load from heap %u (%s)", slot, name);
    }
}

void EnvironmentLog_Memory(const char* when)
{
    ThreadWatch_LogCost(when); // THREAD_WATCH
    const HANDLE self = GetCurrentProcess();
    PROCESS_MEMORY_COUNTERS_EX process = {};
    GetProcessMemoryInfo(self, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&process),
                         sizeof(process));
    MEMORYSTATUSEX system = {};
    system.dwLength = sizeof(system);
    GlobalMemoryStatusEx(&system);
    DWORD handles = 0;
    GetProcessHandleCount(self, &handles);
    char video[256];
    DescribeVideoMemory(video, sizeof(video));
    // What the mod's own snapshot code accounts for; committed growth beyond
    // this figure's growth is held by something else.
    const bool counted = process.PrivateUsage != 0;
    const uint64_t committed = counted ? process.PrivateUsage : PrivateCommittedByRegions();
    uint64_t modBytes = 0, modBlocks = 0;
    ModHeap_Totals(&modBytes, &modBlocks);
    char held[384];
    Rollback_DescribeHeldMemory(held, sizeof(held));
    // "committed" is what only this process can be holding (private bytes);
    // "commit left" is what Windows can still promise to all programs.
    HookLog("Memory: %s | process committed %llu MB%s, in RAM %llu MB | system RAM free %llu MB, "
            "commit left %llu MB | handles %lu, GDI %lu, USER %lu | video: %s | "
            "9Ex textures with a memory copy %u | mod heap %.1f MB in %llu blocks | "
            "mod snapshots hold %s\n",
            when, committed >> 20, counted ? "" : " (summed by region)",
            static_cast<uint64_t>(process.WorkingSetSize) >> 20, system.ullAvailPhys >> 20,
            system.ullAvailPageFile >> 20, handles, GetGuiResources(self, GR_GDIOBJECTS),
            GetGuiResources(self, GR_USEROBJECTS), video, D3D9Ex_StagedTextures(),
            static_cast<double>(modBytes) / (1024.0 * 1024.0), modBlocks, held);
    char heaps[1800];
    EnvironmentLog_GameHeaps(heaps, sizeof(heaps));
    HookLog("Memory: %s | game heaps, MB in use/peak/capacity: %s\n", when, heaps);
}

const char* EnvironmentLog_ProcessorLine() { return g_processorLine; }

void EnvironmentLog_Boot()
{
    LogProcessor();
    LogWindows();
    LogPower();
}

void EnvironmentLog_Modules()
{
    static SRWLOCK lock = SRWLOCK_INIT;
    static char last[2048];
    struct Guard {
        SRWLOCK& held;
        explicit Guard(SRWLOCK& l) : held(l) { AcquireSRWLockExclusive(&held); }
        ~Guard() { ReleaseSRWLockExclusive(&held); }
    } guard(lock);

    char windows[MAX_PATH] = {}, game[MAX_PATH] = {};
    size_t windowsLength = GetWindowsDirectoryA(windows, sizeof(windows));
    if (windowsLength >= sizeof(windows)) windowsLength = 0;
    size_t gameLength = 0;
    if (GetModuleFileNameA(nullptr, game, sizeof(game))) {
        char* slash = strrchr(game, '\\');
        if (slash) { *slash = '\0'; gameLength = static_cast<size_t>(slash - game); }
    }

    static HMODULE modules[1024];
    DWORD bytes = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &bytes)) return;
    DWORD count = bytes / sizeof(HMODULE);
    if (count > 1024) count = 1024;

    // Windows' own DLLs are left out, and so is what ships in the game's
    // folder root with the game. What remains is short: this mod, other
    // mods beside it, and whatever injected itself from elsewhere.
    static const char* const kGameOwn[] = {
        "steam_api64.dll",
    };
    char text[sizeof(last)] = {};
    size_t used = 0;
    unsigned listed = 0, dropped = 0;
    for (DWORD i = 1; i < count; ++i) { // 0 is the game's exe
        char path[MAX_PATH] = {};
        if (!GetModuleFileNameA(modules[i], path, sizeof(path))) continue;
        if (StartsWithNoCase(path, windows, windowsLength)) continue;
        const char* slash = strrchr(path, '\\');
        const char* name = slash ? slash + 1 : path;
        const bool inGameFolder = StartsWithNoCase(path, game, gameLength);
        bool own = false;
        if (inGameFolder && name == path + gameLength + 1)
            for (const char* known : kGameOwn) own |= _stricmp(name, known) == 0;
        if (own) continue;
        // In the game's folder the name says enough; anything from
        // elsewhere keeps its folder, which is what identifies it.
        const char* shown = inGameFolder ? path + gameLength + 1 : path;
        const size_t need = strlen(shown) + 2;
        if (used + need >= sizeof(text)) { ++dropped; continue; }
        if (used) { text[used++] = ','; text[used++] = ' '; }
        memcpy(text + used, shown, need - 2);
        used += need - 2;
        ++listed;
    }
    text[used] = '\0';
    if (strcmp(text, last) == 0) return;
    memcpy(last, text, sizeof(last));
    HookLog("Environment: %u DLLs from outside Windows and the game (of %lu loaded)%s: %s\n",
            listed + dropped, count, dropped ? " [list cut short]" : "", used ? text : "none");
}

void EnvironmentLog_Display(HWND window, unsigned width, unsigned height, bool windowed,
                            bool vsync)
{
    static SRWLOCK lock = SRWLOCK_INIT;
    static char last[192];
    struct Guard {
        SRWLOCK& held;
        explicit Guard(SRWLOCK& l) : held(l) { AcquireSRWLockExclusive(&held); }
        ~Guard() { ReleaseSRWLockExclusive(&held); }
    } guard(lock);

    const char* mode = "fullscreen";
    if (windowed) {
        const LONG_PTR style = window ? GetWindowLongPtrA(window, GWL_STYLE) : 0;
        mode = window && !(style & WS_CAPTION) ? "borderless" : "windowed";
    }
    char monitorText[96] = "unknown";
    MONITORINFOEXA info = {};
    info.cbSize = sizeof(info);
    const HMONITOR monitor = window ? MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST) : nullptr;
    DEVMODEA current = {};
    current.dmSize = sizeof(current);
    if (monitor && GetMonitorInfoA(monitor, &info) &&
        EnumDisplaySettingsA(info.szDevice, ENUM_CURRENT_SETTINGS, &current))
        snprintf(monitorText, sizeof(monitorText), "%lux%lu at %lu Hz%s", current.dmPelsWidth,
                 current.dmPelsHeight, current.dmDisplayFrequency,
                 info.dwFlags & MONITORINFOF_PRIMARY ? "" : " (not the primary)");

    char text[sizeof(last)];
    snprintf(text, sizeof(text), "back buffer %ux%u %s vsync=%d, monitor %s", width, height,
             mode, vsync ? 1 : 0, monitorText);
    if (strcmp(text, last) == 0) return;
    memcpy(last, text, sizeof(last));
    HookLog("Environment: display %s\n", text);
}

namespace {

DWORD WINAPI ControllersThread(void*)
{
    UINT count = 0;
    if (GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST)) != 0 || !count) {
        HookLog("Input: no input devices could be listed\n");
        return 0;
    }
    static RAWINPUTDEVICELIST devices[128];
    if (count > 128) count = 128;
    count = GetRawInputDeviceList(devices, &count, sizeof(RAWINPUTDEVICELIST));
    if (count == static_cast<UINT>(-1)) return 0;

    using GetProductFn = BOOLEAN(__stdcall*)(HANDLE, void*, ULONG);
    const HMODULE hid = LoadLibraryA("hid.dll");
    auto getProduct = hid ? reinterpret_cast<GetProductFn>(reinterpret_cast<void*>(
        GetProcAddress(hid, "HidD_GetProductString"))) : nullptr;

    unsigned found = 0;
    for (UINT i = 0; i < count; ++i) {
        if (devices[i].dwType != RIM_TYPEHID) continue;
        RID_DEVICE_INFO info = {};
        info.cbSize = sizeof(info);
        UINT size = sizeof(info);
        if (GetRawInputDeviceInfoA(devices[i].hDevice, RIDI_DEVICEINFO, &info, &size) ==
            static_cast<UINT>(-1)) continue;
        // Generic desktop page: joystick (4), gamepad (5), multi-axis (8).
        if (info.hid.usUsagePage != 1 ||
            (info.hid.usUsage != 4 && info.hid.usUsage != 5 && info.hid.usUsage != 8)) continue;
        char path[512] = {};
        size = sizeof(path);
        if (GetRawInputDeviceInfoA(devices[i].hDevice, RIDI_DEVICENAME, path, &size) ==
            static_cast<UINT>(-1)) path[0] = '\0';
        char name[128] = "unnamed";
        if (getProduct && path[0]) {
            const HANDLE file = CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                            OPEN_EXISTING, 0, nullptr);
            if (file != INVALID_HANDLE_VALUE) {
                wchar_t product[127] = {};
                if (getProduct(file, product, sizeof(product)) && product[0])
                    WideCharToMultiByte(CP_UTF8, 0, product, -1, name, sizeof(name), nullptr,
                                        nullptr);
                name[sizeof(name) - 1] = '\0';
                CloseHandle(file);
            }
        }
        // Windows marks the HID side of an XInput controller with "IG_".
        const bool xinput = strstr(path, "IG_") || strstr(path, "ig_");
        HookLog("Input: controller \"%s\" %04lX:%04lX %s\n", name, info.hid.dwVendorId,
                info.hid.dwProductId, xinput ? "XInput" : "DirectInput only");
        ++found;
    }
    if (!found) HookLog("Input: no game controller is plugged in (keyboard only)\n");
    if (hid) FreeLibrary(hid);
    return 0;
}

LONG g_controllersBusy = 0;

DWORD WINAPI ControllersThreadEntry(void* argument)
{
    ControllersThread(argument);
    InterlockedExchange(&g_controllersBusy, 0);
    return 0;
}

} // namespace

void EnvironmentLog_Controllers()
{
    if (InterlockedExchange(&g_controllersBusy, 1)) return; // the last one is still asking
    const HANDLE thread = CreateThread(nullptr, 0, ControllersThreadEntry, nullptr, 0, nullptr);
    if (thread) CloseHandle(thread);
    else InterlockedExchange(&g_controllersBusy, 0);
}
