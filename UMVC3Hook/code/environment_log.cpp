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
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <dwmapi.h>
#include <cstring>

extern void HookLog(const char* fmt, ...);

namespace {

// The processor line as written at start-up, kept for the crash report.
char g_processorLine[256] = "processor: not read yet";
std::atomic<HWND> g_gameWindow {nullptr}; // the one last given to EnvironmentLog_Display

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

// The free blocks of one of the game's named heaps (MtScalableAllocator; all
// eight that 0x140256050 makes are one, the Resource heap among them). Free
// space is in two kinds of list, of blocks whose header says its size at +38
// (bits 1 up, in 16-byte units) and the next block at +20:
//   the heap's own list at +C0, of space no manager has taken;
//   each of the eight managers' (+D8, A8 bytes each) blank list at +58, of
//   space inside the pools it has taken.
// An allocation is given the first blank block that holds it, then a piece of
// the heap's list (0x1404CA650), so the largest block of either kind is the
// largest request the heap can meet. The game changes the lists under a lock
// for each manager (+80 in it) and one for the heap's list (+620); each is
// taken here if it is free at once and its list left out if it is not, since
// a crash report may be written with another thread stopped inside one.
struct FreeBlocks {
    uint64_t largest = 0, total = 0;
    uintptr_t beforeLargest = 0; // the block just below the largest free one
    unsigned count = 0, listsBusy = 0;
    bool walked = false;
};

void WalkFreeList(uintptr_t first, uintptr_t low, uintptr_t high, FreeBlocks& out)
{
    unsigned steps = 0;
    for (uintptr_t node = first; node && steps < 200000; ++steps) {
        if (node < low || node + 0x50 > high || (node & 0xF)) return; // not a block of this heap
        const uint64_t bytes = static_cast<uint64_t>(*reinterpret_cast<const uint32_t*>(node + 0x38) >> 1) << 4;
        out.total += bytes;
        ++out.count;
        if (bytes > out.largest) {
            out.largest = bytes;
            out.beforeLargest = *reinterpret_cast<const uintptr_t*>(node + 0x30);
        }
        node = *reinterpret_cast<const uintptr_t*>(node + 0x20);
    }
}

FreeBlocks ScalableHeapFreeBlocks(uintptr_t heap)
{
    FreeBlocks out;
    if (!Readable(heap, 0x660)) return out;
    const uintptr_t low = *reinterpret_cast<const uintptr_t*>(heap + 0x90);
    const uintptr_t high = *reinterpret_cast<const uintptr_t*>(heap + 0x98);
    const uint64_t capacity = *reinterpret_cast<const uint64_t*>(heap + 0x18);
    if (!low || high <= low || high - low != capacity || !Readable(low, high - low)) return out;
    out.walked = true;
    for (unsigned manager = 0; manager < 8; ++manager) {
        const uintptr_t record = heap + 0xD8 + manager * 0xA8;
        CRITICAL_SECTION* const lock = reinterpret_cast<CRITICAL_SECTION*>(record + 0x80);
        if (!TryEnterCriticalSection(lock)) { ++out.listsBusy; continue; }
        WalkFreeList(*reinterpret_cast<const uintptr_t*>(record + 0x58), low, high, out);
        LeaveCriticalSection(lock);
    }
    CRITICAL_SECTION* const lock = reinterpret_cast<CRITICAL_SECTION*>(heap + 0x620);
    if (TryEnterCriticalSection(lock)) {
        WalkFreeList(*reinterpret_cast<const uintptr_t*>(heap + 0xC0), low, high, out);
        LeaveCriticalSection(lock);
    } else {
        ++out.listsBusy;
    }
    return out;
}

// What is in the pool that stands just below the largest free block of such
// a heap: when free space is in pieces, that pool is what keeps the pieces
// apart, and it stays for as long as one allocation in it does. The heap's
// list is of whole pools; a manager takes one (0x50 header: +10 how many
// allocations are in it, +38 its size) and cuts it into blocks, each with a
// 0x50 header of its own (+38 size with bit 0 set while in use, +40 the size
// asked for; the 8 bytes before the allocation say how far it is from the
// block's start, 0x1404CB260). An allocation that is an MtObject is named by
// its class and, as a cResource is, by the path that follows at +0C; any
// other by its first bytes.
void DescribeAllocation(uintptr_t block, uintptr_t high, char* out, size_t size)
{
    const uint64_t asked = *reinterpret_cast<const uint64_t*>(block + 0x40);
    uintptr_t user = 0;
    for (uintptr_t align = 0x10; align <= 0x1000 && !user; align <<= 1) {
        const uintptr_t at = (block + 0x4F + align) & ~(align - 1);
        if (at + 0x30 <= high && *reinterpret_cast<const uint64_t*>(at - 8) == at - block) user = at;
    }
    if (!user) { snprintf(out, size, "%.2f MB (not read)", asked / 1048576.0); return; }
    char what[96] = {};
    const uintptr_t image = static_cast<uintptr_t>(_addr(0x140000000));
    const auto inImage = [&](uintptr_t address) { return address >= image && address < image + 0xF06000; };
    const uintptr_t vtable = *reinterpret_cast<const uintptr_t*>(user);
    if (inImage(vtable) && Readable(vtable, 0x28)) {
        const uintptr_t getDti = *reinterpret_cast<const uintptr_t*>(vtable + 0x20);
        if (inImage(getDti)) {
            const uintptr_t dti = reinterpret_cast<uintptr_t(__fastcall*)(uintptr_t)>(getDti)(user);
            const uintptr_t name = Readable(dti, 0x10) ? *reinterpret_cast<const uintptr_t*>(dti + 8) : 0;
            char path[48] = {};
            for (size_t i = 0; i + 1 < sizeof(path); ++i) {
                const char c = reinterpret_cast<const char*>(user + 0x0C)[i];
                if (c < 0x20 || c > 0x7E) break;
                path[i] = c;
            }
            if (Readable(name, 32))
                snprintf(what, sizeof(what), "%.31s%s%s", reinterpret_cast<const char*>(name), path[0] ? " " : "", path);
        }
    }
    if (!what[0]) {
        const uint8_t* const bytes = reinterpret_cast<const uint8_t*>(user);
        snprintf(what, sizeof(what), "data starting %02X %02X %02X %02X %02X %02X %02X %02X", bytes[0], bytes[1],
                 bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7]);
    }
    snprintf(out, size, "%.2f MB %s", asked / 1048576.0, what);
}

void DescribeBlock(uintptr_t pool, uintptr_t low, uintptr_t high, char* out, size_t size)
{
    out[0] = '\0';
    if (pool < low || pool + 0xA0 > high || (pool & 0xF)) return;
    const uint64_t poolBytes = static_cast<uint64_t>(*reinterpret_cast<const uint32_t*>(pool + 0x38) >> 1) << 4;
    const unsigned live = *reinterpret_cast<const uint32_t*>(pool + 0x10);
    if (poolBytes < 0xA0 || pool + poolBytes > high) return;
    int used = snprintf(out, size, "a pool of %.2f MB at +%.1f MB holding %u allocation%s", poolBytes / 1048576.0,
                        (pool - low) / 1048576.0, live, live == 1 ? "" : "s");
    unsigned named = 0, steps = 0;
    for (uintptr_t block = pool + 0x50; block + 0x50 <= pool + poolBytes && steps < 4096 && named < 3; ++steps) {
        const uint32_t word = *reinterpret_cast<const uint32_t*>(block + 0x38);
        const uint64_t bytes = static_cast<uint64_t>(word >> 1) << 4;
        if (bytes < 0x50) break;
        if ((word & 1) && used > 0 && static_cast<size_t>(used) < size) {
            char what[128];
            DescribeAllocation(block, pool + poolBytes, what, sizeof(what));
            used += snprintf(out + used, size - used, "%s%s", named ? "; " : ": ", what);
            ++named;
        }
        block += bytes;
    }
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
        // Whether that heap is full or in pieces: the crash has come with 19
        // to 40 MB of it free and a request of 1.5 to 3.6 MB refused.
        const FreeBlocks free = ScalableHeapFreeBlocks(heapAt(slot));
        if (!free.walked)
            append(", its free blocks not readable");
        else {
            append(", its largest free block %.2f MB of %.1f MB free in %u blocks%s", free.largest / 1048576.0,
                   free.total / 1048576.0, free.count, free.listsBusy ? " (a list in use was left out)" : "");
            const uintptr_t heap = heapAt(slot);
            char before[420];
            DescribeBlock(free.beforeLargest, *reinterpret_cast<const uintptr_t*>(heap + 0x90),
                          *reinterpret_cast<const uintptr_t*>(heap + 0x98), before, sizeof(before));
            if (before[0]) append(", below it %s", before);
        }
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

void EnvironmentLog_ProcessorSpeed(char* out, size_t size)
{
    // PROCESSOR_POWER_INFORMATION, one per logical core (of this thread's
    // processor group, where a machine has more than 64).
    struct CoreSpeed { ULONG number, maxMhz, currentMhz, mhzLimit, maxIdleState, currentIdleState; };
    using PowerInformation = LONG(WINAPI*)(int, void*, ULONG, void*, ULONG);
    static const PowerInformation ask = [] {
        const HMODULE module = LoadLibraryA("powrprof.dll");
        return module ? reinterpret_cast<PowerInformation>(reinterpret_cast<void*>(
                            GetProcAddress(module, "CallNtPowerInformation")))
                      : nullptr;
    }();
    snprintf(out, size, "processor speed not known");
    SYSTEM_INFO system = {};
    GetSystemInfo(&system);
    static CoreSpeed cores[256];
    const ULONG count = system.dwNumberOfProcessors < 256 ? system.dwNumberOfProcessors : 256;
    constexpr int kProcessorInformation = 11;
    if (!ask || !count ||
        ask(kProcessorInformation, nullptr, 0, cores, count * sizeof(CoreSpeed)) != 0)
        return;
    unsigned long long current = 0;
    ULONG rated = 0, allowed = ~0ul;
    for (ULONG i = 0; i < count; ++i) {
        current += cores[i].currentMhz;
        if (cores[i].maxMhz > rated) rated = cores[i].maxMhz;
        if (cores[i].mhzLimit < allowed) allowed = cores[i].mhzLimit;
    }
    snprintf(out, size, "processor %llu of %lu MHz (allowed %lu)", current / count, rated, allowed);
}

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
    g_gameWindow.store(window);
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

struct Text { // cut short rather than overrun
    char data[1024];
    size_t used;
    void Add(const char* format, ...)
    {
        va_list args;
        va_start(args, format);
        const int n = vsnprintf(data + used, sizeof(data) - used, format, args);
        va_end(args);
        if (n > 0) used = used + n < sizeof(data) ? used + n : sizeof(data) - 1;
    }
};

// "on", "off", or "?" for the monitor Windows calls `device` (\\.\DISPLAY1).
const char* HdrState(const wchar_t* device)
{
    static DISPLAYCONFIG_PATH_INFO paths[16];
    static DISPLAYCONFIG_MODE_INFO modes[64];
    UINT32 pathCount = 16, modeCount = 64;
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths, &modeCount, modes, nullptr) !=
        ERROR_SUCCESS)
        return "?";
    for (UINT32 i = 0; i < pathCount; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME name = {};
        name.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(name),
                       paths[i].sourceInfo.adapterId, paths[i].sourceInfo.id};
        if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS ||
            wcscmp(name.viewGdiDeviceName, device) != 0)
            continue;
        DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO color = {};
        color.header = {DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO, sizeof(color),
                        paths[i].targetInfo.adapterId, paths[i].targetInfo.id};
        if (DisplayConfigGetDeviceInfo(&color.header) != ERROR_SUCCESS) return "?";
        return color.advancedColorEnabled ? "on" : "off";
    }
    return "?";
}

BOOL CALLBACK AddMonitor(HMONITOR monitor, HDC, LPRECT, LPARAM param)
{
    Text& text = *reinterpret_cast<Text*>(param);
    MONITORINFOEXW info = {};
    info.cbSize = sizeof(info);
    DEVMODEW mode = {};
    mode.dmSize = sizeof(mode);
    if (!GetMonitorInfoW(monitor, &info) ||
        !EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode))
        return TRUE;
    text.Add("%s%lux%lu at %lu Hz HDR %s%s%s%s", text.used ? ", " : "", mode.dmPelsWidth,
             mode.dmPelsHeight, mode.dmDisplayFrequency, HdrState(info.szDevice),
             info.dwFlags & MONITORINFOF_PRIMARY ? " primary" : "",
             mode.dmDisplayOrientation != DMDO_DEFAULT ? " rotated" : "",
             monitor == MonitorFromWindow(g_gameWindow.load(), MONITOR_DEFAULTTONEAREST)
                 ? " (the game's)" : "");
    return TRUE;
}

// The windows above the game's that share screen with it, by program: no
// titles, which can say what somebody is doing.
void AddWindowsOver(HWND game, Text& text)
{
    RECT own = {};
    GetWindowRect(game, &own);
    unsigned found = 0;
    using GetAttribute = HRESULT(WINAPI*)(HWND, DWORD, PVOID, DWORD); // on demand, as elsewhere
    const HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
    const auto getAttribute = dwm ? reinterpret_cast<GetAttribute>(
        reinterpret_cast<void*>(GetProcAddress(dwm, "DwmGetWindowAttribute"))) : nullptr;
    HWND window = GetWindow(game, GW_HWNDPREV);
    for (int i = 0; window && i < 1000; ++i, window = GetWindow(window, GW_HWNDPREV)) {
        RECT rect = {}, shared = {};
        DWORD process = 0, cloaked = 0;
        GetWindowThreadProcessId(window, &process);
        if (!IsWindowVisible(window) || IsIconic(window) || process == GetCurrentProcessId() ||
            !GetWindowRect(window, &rect) || !IntersectRect(&shared, &rect, &own) ||
            (getAttribute && SUCCEEDED(getAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
             cloaked)) // cloaked: Windows calls it visible and does not show it
            continue;
        if (++found > 8) continue;
        char path[MAX_PATH] = {};
        DWORD size = sizeof(path);
        if (HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process)) {
            if (!QueryFullProcessImageNameA(handle, 0, path, &size)) path[0] = '\0';
            CloseHandle(handle);
        }
        const char* slash = strrchr(path, '\\');
        const LONG_PTR style = GetWindowLongPtrA(window, GWL_EXSTYLE);
        text.Add("%s%s %ldx%ld%s%s", found > 1 ? ", " : "", slash ? slash + 1 : "?",
                 shared.right - shared.left, shared.bottom - shared.top,
                 style & WS_EX_LAYERED ? " layered" : "",
                 style & WS_EX_TRANSPARENT ? " click-through" : "");
    }
    if (!found) text.Add("none");
    else if (found > 8) text.Add(" and %u more", found - 8);
}

DWORD WINAPI ScreensThread(void*)
{
    static std::atomic<bool> running {false};
    if (running.exchange(true)) return 0;
    static Text last, monitors, over;
    monitors = over = Text{};
    const HWND game = g_gameWindow.load();
    EnumDisplayMonitors(nullptr, nullptr, AddMonitor, reinterpret_cast<LPARAM>(&monitors));
    AddWindowsOver(game, over);
    Text now = {};
    now.Add("%d monitors: %s | game %s, windows over it: %s", GetSystemMetrics(SM_CMONITORS),
            monitors.data, GetForegroundWindow() == game ? "in front" : "not in front", over.data);
    if (strcmp(now.data, last.data) != 0) {
        last = now;
        HookLog("Environment: screens: %s\n", now.data);
    }
    running.store(false);
    return 0;
}
} // namespace

void EnvironmentLog_Screens()
{
    if (!g_gameWindow.load()) return;
    if (HANDLE thread = CreateThread(nullptr, 0, ScreensThread, nullptr, 0, nullptr))
        CloseHandle(thread);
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
