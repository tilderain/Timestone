// See thread_watch.h.
#include "thread_watch.h"

#if THREAD_WATCH_ENABLED

#include "../kiero/minhook/include/MinHook.h"
#include <cstdint>
#include <cstring>

extern void HookLog(const char* fmt, ...);

namespace {

enum Op : LONG { Suspend, GetContext, SetContext, QueueApc, Continue, OpCount };
const char* const OpNames[OpCount] = {"suspend", "read context", "write context", "queue APC", "continue"};

constexpr LONG RingSize = 256, FrameCount = 6, Listed = 40;

// Written from inside the hooked calls, on any thread, possibly while other
// threads are suspended: no locks, no allocation. A reader skips an entry
// whose sequence does not match its place (being written, or overwritten).
struct Entry {
    volatile LONG sequence;
    LONG op;
    DWORD caller, target;
    DWORD contextFlags;
    uint64_t rip;
    LONGLONG time;
    void* frames[FrameCount];
};
Entry g_ring[RingSize];
volatile LONG g_count = 0;
volatile LONG g_opCounts[OpCount] = {};

// Cost bound. Finding the target thread's id is a system call and walking the
// stack takes microseconds, so only the first DetailedPerWindow calls in any
// 100 ms get them; the rest cost two counter updates and a clock read. The
// time spent in here is itself counted, so a log line can show the real cost.
constexpr LONG DetailedPerWindow = 8;
LONGLONG g_frequency = 0;
volatile LONGLONG g_windowStart = 0;
volatile LONG g_windowUsed = 0;
volatile LONG g_detailed = 0;
volatile LONGLONG g_spentTicks = 0, g_longestTicks = 0;

__attribute__((noinline)) void Record(Op op, HANDLE thread, const CONTEXT* context)
{
    const LONG sequence = InterlockedIncrement(&g_count);
    InterlockedIncrement(&g_opCounts[op]);
    Entry& entry = g_ring[(sequence - 1) % RingSize];
    entry.sequence = 0;
    entry.op = op;
    entry.caller = GetCurrentThreadId();
    entry.contextFlags = context ? context->ContextFlags : 0;
    entry.rip = context && op != GetContext ? context->Rip : 0;
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    entry.time = now.QuadPart;
    if (now.QuadPart - g_windowStart > g_frequency / 10) {
        g_windowStart = now.QuadPart;
        g_windowUsed = 0;
    }
    std::memset(entry.frames, 0, sizeof(entry.frames));
    if (InterlockedIncrement(&g_windowUsed) <= DetailedPerWindow) {
        InterlockedIncrement(&g_detailed);
        entry.target = thread ? GetThreadId(thread) : entry.caller;
        // Skips this function and the detour: starts at whoever made the call.
        RtlCaptureStackBackTrace(2, FrameCount, entry.frames, nullptr);
    } else {
        entry.target = thread ? 0 : entry.caller; // Not looked up.
    }
    entry.sequence = sequence;
    LARGE_INTEGER end{};
    QueryPerformanceCounter(&end);
    const LONGLONG spent = end.QuadPart - now.QuadPart;
    InterlockedExchangeAdd64(&g_spentTicks, spent);
    if (spent > g_longestTicks) g_longestTicks = spent; // A lost race only understates it.
}

NTSTATUS (NTAPI* oSuspend)(HANDLE, PULONG) = nullptr;
NTSTATUS (NTAPI* oGetContext)(HANDLE, PCONTEXT) = nullptr;
NTSTATUS (NTAPI* oSetContext)(HANDLE, PCONTEXT) = nullptr;
NTSTATUS (NTAPI* oContinue)(PCONTEXT, BOOLEAN) = nullptr;
NTSTATUS (NTAPI* oQueueApc)(HANDLE, PVOID, PVOID, PVOID, PVOID) = nullptr;
NTSTATUS (NTAPI* oQueueApcEx)(HANDLE, HANDLE, PVOID, PVOID, PVOID, PVOID) = nullptr;
NTSTATUS (NTAPI* oQueueApcEx2)(HANDLE, HANDLE, ULONG, PVOID, PVOID, PVOID, PVOID) = nullptr;

__attribute__((noinline)) NTSTATUS NTAPI HookSuspend(HANDLE thread, PULONG previous)
{
    Record(Suspend, thread, nullptr);
    return oSuspend(thread, previous);
}

__attribute__((noinline)) NTSTATUS NTAPI HookGetContext(HANDLE thread, PCONTEXT context)
{
    Record(GetContext, thread, context);
    return oGetContext(thread, context);
}

__attribute__((noinline)) NTSTATUS NTAPI HookSetContext(HANDLE thread, PCONTEXT context)
{
    Record(SetContext, thread, context);
    return oSetContext(thread, context);
}

// Does not return when it succeeds: the thread resumes at context->Rip.
__attribute__((noinline)) NTSTATUS NTAPI HookContinue(PCONTEXT context, BOOLEAN alert)
{
    Record(Continue, nullptr, context);
    return oContinue(context, alert);
}

__attribute__((noinline)) NTSTATUS NTAPI HookQueueApc(HANDLE thread, PVOID routine, PVOID a, PVOID b, PVOID c)
{
    Record(QueueApc, thread, nullptr);
    return oQueueApc(thread, routine, a, b, c);
}

__attribute__((noinline)) NTSTATUS NTAPI HookQueueApcEx(HANDLE thread, HANDLE reserve, PVOID routine,
                                                       PVOID a, PVOID b, PVOID c)
{
    Record(QueueApc, thread, nullptr);
    return oQueueApcEx(thread, reserve, routine, a, b, c);
}

__attribute__((noinline)) NTSTATUS NTAPI HookQueueApcEx2(HANDLE thread, HANDLE reserve, ULONG flags,
                                                        PVOID routine, PVOID a, PVOID b, PVOID c)
{
    Record(QueueApc, thread, nullptr);
    return oQueueApcEx2(thread, reserve, flags, routine, a, b, c);
}

void WriteFrame(FILE* file, void* frame)
{
    HMODULE module = nullptr;
    char path[MAX_PATH] = {};
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCSTR>(frame), &module) && module &&
        GetModuleFileNameA(module, path, MAX_PATH)) {
        const char* slash = std::strrchr(path, '\\');
        std::fprintf(file, " %s+0x%llX", slash ? slash + 1 : path,
            static_cast<unsigned long long>(uintptr_t(frame) - uintptr_t(module)));
    } else {
        std::fprintf(file, " 0x%llX", static_cast<unsigned long long>(uintptr_t(frame)));
    }
}

} // namespace

void ThreadWatch_Install()
{
    const MH_STATUS init = MH_Initialize();
    if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) {
        HookLog("ThreadWatch: not installed (MinHook %d)\n", int(init));
        return;
    }
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    g_frequency = frequency.QuadPart;
    const HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    const struct { const char* name; void* detour; void** original; } hooks[] = {
        {"NtSuspendThread", reinterpret_cast<void*>(&HookSuspend), reinterpret_cast<void**>(&oSuspend)},
        {"NtGetContextThread", reinterpret_cast<void*>(&HookGetContext), reinterpret_cast<void**>(&oGetContext)},
        {"NtSetContextThread", reinterpret_cast<void*>(&HookSetContext), reinterpret_cast<void**>(&oSetContext)},
        {"NtContinue", reinterpret_cast<void*>(&HookContinue), reinterpret_cast<void**>(&oContinue)},
        {"NtQueueApcThread", reinterpret_cast<void*>(&HookQueueApc), reinterpret_cast<void**>(&oQueueApc)},
        {"NtQueueApcThreadEx", reinterpret_cast<void*>(&HookQueueApcEx), reinterpret_cast<void**>(&oQueueApcEx)},
        {"NtQueueApcThreadEx2", reinterpret_cast<void*>(&HookQueueApcEx2), reinterpret_cast<void**>(&oQueueApcEx2)},
    };
    char missing[160] = {};
    for (const auto& hook : hooks) {
        void* target = ntdll ? reinterpret_cast<void*>(GetProcAddress(ntdll, hook.name)) : nullptr;
        if (target && MH_CreateHook(target, hook.detour, hook.original) == MH_OK &&
            MH_QueueEnableHook(target) == MH_OK)
            continue;
        std::strncat(missing, " ", sizeof(missing) - std::strlen(missing) - 1);
        std::strncat(missing, hook.name, sizeof(missing) - std::strlen(missing) - 1);
    }
    MH_ApplyQueued(); // One stop of the other threads for all of them.
    HookLog("ThreadWatch: installed%s%s\n", missing[0] ? "; not hooked:" : "", missing);
}

void ThreadWatch_LogCost(const char* when)
{
    if (!g_frequency) return;
    HookLog("ThreadWatch: %s | calls %ld (with caller and target %ld) | time spent recording %.3f ms in total, "
            "longest one %.1f us\n", when, static_cast<long>(g_count), static_cast<long>(g_detailed),
            double(g_spentTicks) * 1000.0 / double(g_frequency),
            double(g_longestTicks) * 1000000.0 / double(g_frequency));
}

void ThreadWatch_Report(FILE* file, DWORD thread)
{
    const LONG total = g_count;
    LARGE_INTEGER now{}, frequency{};
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    std::fprintf(file, "thread calls made in this process since load (another process's are not seen):");
    for (LONG op = 0; op < OpCount; ++op)
        std::fprintf(file, " %s=%ld", OpNames[op], static_cast<long>(g_opCounts[op]));
    std::fprintf(file, "; recording took %.3f ms in total, longest %.1f us",
        g_frequency ? double(g_spentTicks) * 1000.0 / double(g_frequency) : 0.0,
        g_frequency ? double(g_longestTicks) * 1000000.0 / double(g_frequency) : 0.0);
    std::fprintf(file, "; last %ld listed, newest first, each with who made it\n",
        static_cast<long>(total < Listed ? total : Listed));
    for (LONG back = 0; back < Listed && back < total && back < RingSize; ++back) {
        const LONG sequence = total - back;
        const Entry& entry = g_ring[(sequence - 1) % RingSize];
        if (entry.sequence != sequence) continue;
        const double ms = frequency.QuadPart
            ? double(now.QuadPart - entry.time) * 1000.0 / double(frequency.QuadPart) : 0.0;
        std::fprintf(file, "  #%ld %.3f ms earlier: thread %lu%s, %s", static_cast<long>(sequence), ms,
            static_cast<unsigned long>(entry.caller), entry.caller == thread ? " (this thread)" : "",
            OpNames[entry.op]);
        if (!entry.target)
            std::fprintf(file, " of a thread not looked up (over %ld calls in 100 ms)", static_cast<long>(DetailedPerWindow));
        else if (entry.target != entry.caller)
            std::fprintf(file, " of thread %lu%s", static_cast<unsigned long>(entry.target),
                entry.target == thread ? " (this thread)" : "");
        if (entry.contextFlags) std::fprintf(file, " flags=0x%08lX", static_cast<unsigned long>(entry.contextFlags));
        if (entry.rip) std::fprintf(file, " rip=0x%llX", static_cast<unsigned long long>(entry.rip));
        if (entry.frames[0]) std::fprintf(file, " from");
        for (void* frame : entry.frames)
            if (frame) WriteFrame(file, frame);
        std::fprintf(file, "\n");
    }
}

#endif // THREAD_WATCH_ENABLED
