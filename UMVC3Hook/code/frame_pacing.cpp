#include "frame_pacing.h"

#include "controller.h"
#include "d3d9ex.h"
#include "display_sync_logic.h"
#include "load_diag.h"
#include "mk10utils.h"

#include <Windows.h>
#include <d3d9.h>
#include <atomic>
#include <cmath>
#include <cstdio>

extern void HookLog(const char* fmt, ...);
extern bool IsLaunchVsyncEnabled();

namespace {

constexpr double kTargetMs = 1000.0 / 60.0;
constexpr double kLateMs = kTargetMs + 1.0;
constexpr int kWindow = 120;          // frames of pacing history (two seconds)
constexpr int kDisplaySeconds = 10;   // seconds of repeat/drop history
constexpr uintptr_t PTR_SRENDER = 0x140E179A8;
constexpr size_t SRENDER_DEVICE = 0xB0;
// IID_IDirect3DSwapChain9Ex; the import libraries here do not carry it.
const GUID kSwapChainExId = {0x91886caf, 0x1c3d, 0x4d2e, {0xa0, 0xab, 0x3e, 0x4c, 0x7d, 0x8d, 0x33, 0x03}};

SRWLOCK g_lock = SRWLOCK_INIT;
const double g_qpcToMs = [] {
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    return 1000.0 / static_cast<double>(frequency.QuadPart);
}();
LONGLONG g_lastPresent = 0;
// Two seconds of: time between presents, and the same frames split up into
// when each started, how long its work took before Present was called, and
// how long Present held the thread.
struct Ring {
    float values[kWindow] = {};
    int count = 0, next = 0;
    void Add(float value) {
        values[next] = value;
        next = (next + 1) % kWindow;
        if (count < kWindow) ++count;
    }
};
Ring g_intervals, g_starts, g_work, g_presentTime;
LONGLONG g_lastStart = 0;   // previous frame start
LONGLONG g_frameStart = 0;  // this frame's, until its Present
LONGLONG g_presentedStart = 0; // the start of the frame now in Present, 0 if not seen

// A frame this long after the one before it is written to the log with where
// the time went, unless the game is loading (long frames are ordinary then).
constexpr double kStallMs = 250.0;

// Even pacing (FramePacing_BeforePresent).
// The hold point is set from five seconds of work times: the third longest
// of them (about the 99th percentile) plus a margin. One exceptional frame, a
// rollback say, is late once and does not hold every frame after it back.
constexpr int kHoldWindow = 300;
constexpr float kHoldMarginMs = 0.5f;
float g_holdWork[kHoldWindow] = {};
int g_holdWorkCount = 0, g_holdWorkNext = 0;
constexpr float kHoldLimitMs = 10.0f;  // never held further into the frame than this
constexpr float kHoldEaseMs = 0.03f;   // most the hold comes down by in one frame
float g_holdMs = 0.0f;                 // the hold in use, for display

// TEMPORARY (2026-11-19): one summary line every two seconds while even
// pacing is being tuned. A line costs about 0.3 ms in the frame it is written
// from. Remove with the PACING block in FramePacing_OnPresent.
constexpr bool kPacingLog = false;
struct PacingLogWindow {
    int frames = 0, held = 0, exceeded = 0;
    float holdMin = 0.0f, holdMax = 0.0f, overMax = 0.0f;
} g_log;
// How late the two waits returned at worst (ms past their target): the hold
// before Present, and whatever else used FramePacing_WaitUntil (frame start).
float g_logHoldLate = 0.0f;
std::atomic<float> g_logWaitLate{0.0f};

constexpr DWORD kHighResolutionTimer = 0x00000002; // CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
// 1 once a high-resolution timer has been created, 0 when one cannot be (or
// one stopped working), -1 before the first try.
std::atomic<int> g_preciseTimer{-1};

bool PreciseTimerAvailable()
{
    int value = g_preciseTimer.load(std::memory_order_relaxed);
    if (value < 0) {
        HANDLE probe = CreateWaitableTimerExW(nullptr, nullptr, kHighResolutionTimer,
                                              TIMER_ALL_ACCESS);
        value = probe ? 1 : 0;
        if (probe) CloseHandle(probe);
        g_preciseTimer.store(value, std::memory_order_relaxed);
        HookLog("FramePacing: high-resolution timer %s\n",
                value ? "available" : "unavailable; waits use Sleep(1) and a spin of up to 2 ms");
    }
    return value != 0;
}

// Which refresh each frame appears on (display_sync_logic.h), from the flip
// swapchain's present statistics. Under g_lock.
DisplaySyncLogic::Tracker g_display(1.0 / g_qpcToMs);
bool g_displayValid = false;
// For the panel: one bucket per second, so the totals shown cover a fixed
// stretch of time.
struct Bucket { LONGLONG second; uint32_t uneven, dropped; };
Bucket g_buckets[kDisplaySeconds] = {};
// What the last game summary had counted, and what the log last said.
DisplaySyncLogic::Counters g_displayAtSummary;
int g_displayLogged = -1; // 0 no statistics, 1 statistics, 2 latch known
float g_displayHeldMs = 0.0f; // how long this frame's present was held for the latch

// A present never waits for the latch past this long after its frame began:
// the next frame's input decision needs the time (frame_schedule.cpp).
constexpr double kLatchHoldLimitMs = 12.0;

bool IsGameDevice(IDirect3DDevice9* device)
{
    const uint64_t render = *reinterpret_cast<uint64_t*>(_addr(PTR_SRENDER));
    return render && device &&
        *reinterpret_cast<IDirect3DDevice9**>(render + SRENDER_DEVICE) == device;
}

Bucket& BucketFor(LONGLONG nowMs)
{
    const LONGLONG second = nowMs / 1000;
    Bucket& bucket = g_buckets[second % kDisplaySeconds];
    if (bucket.second != second) bucket = {second, 0, 0};
    return bucket;
}

// The statistics, and the id the present just made was given. The implicit
// swapchain is looked up and released every time: a reference kept across
// frames would make the next Reset fail.
// Returns 1 with both filled in, 0 when there are none (a backend that does
// not implement them answers with zeros), -1 when they have started again.
int ReadPresentStats(IDirect3DDevice9* device, D3DPRESENTSTATS* stats, UINT* lastPresent)
{
    constexpr HRESULT kDisjoint = static_cast<HRESULT>(0x88760877L); // D3DERR_PRESENT_STATISTICS_DISJOINT
    if (!D3D9Ex_IsDevice(device)) return 0;
    IDirect3DSwapChain9* chain = nullptr;
    if (FAILED(device->GetSwapChain(0, &chain)) || !chain) return 0;
    IDirect3DSwapChain9Ex* chainEx = nullptr;
    HRESULT result = chain->QueryInterface(kSwapChainExId,
                                           reinterpret_cast<void**>(&chainEx));
    chain->Release();
    if (FAILED(result) || !chainEx) return 0;
    *stats = {};
    *lastPresent = 0;
    result = chainEx->GetPresentStats(stats);
    const HRESULT countResult = chainEx->GetLastPresentCount(lastPresent);
    chainEx->Release();
    if (result == kDisjoint) return -1;
    return SUCCEEDED(result) && SUCCEEDED(countResult) && stats->SyncQPCTime.QuadPart != 0 ? 1 : 0;
}

// After a present, with g_lock held: `read` is what ReadPresentStats answered.
void UpdateDisplay(int read, const D3DPRESENTSTATS& stats, UINT lastPresent, LONGLONG submitted,
                   LONGLONG now)
{
    if (read <= 0) {
        if (read < 0 || g_displayValid) g_display.Reset();
        g_displayValid = false;
        return;
    }
    g_displayValid = true;
    const DisplaySyncLogic::Counters before = g_display.counters;
    g_display.Submitted(lastPresent, submitted);
    g_display.Read({stats.PresentCount, stats.PresentRefreshCount, stats.SyncRefreshCount,
                    stats.SyncQPCTime.QuadPart}, now);
    const DisplaySyncLogic::Counters& after = g_display.counters;
    if (after.uneven != before.uneven || after.dropped != before.dropped) {
        Bucket& bucket = BucketFor(static_cast<LONGLONG>(now * g_qpcToMs));
        bucket.uneven += after.uneven - before.uneven;
        bucket.dropped += after.dropped - before.dropped;
    }
}

// One line when what is known about the display changes. Outside the lock.
void LogDisplayState(int state, double hz, double after, double before, double lo, double hi)
{
    if (state == 0)
        HookLog("FramePacing: display: no present statistics (%s); presents are not timed "
                "against the refresh\n", D3D9Ex_BackendName());
    else if (state == 1)
        HookLog("FramePacing: display: present statistics at %.3f Hz; finding where a present "
                "has to be made by to appear on the next refresh\n", hz);
    else
        HookLog("FramePacing: display: %.3f Hz, a present appears on the next refresh when made "
                "more than %.2f to %.2f ms before it; presents %.2f to %.2f ms before one are "
                "held until after%s\n", hz, after, before, lo, hi,
                IsLaunchVsyncEnabled() ? " (not with VSync on)" : "");
}

// Registers the calling thread with the multimedia class scheduler as a game
// thread (avrt.dll, loaded on demand), or failing that raises its priority a
// step. Once per thread; it stays that way.
bool BoostWaitingThread()
{
    using SetCharacteristics = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
    bool registered = false;
    if (HMODULE avrt = LoadLibraryW(L"avrt.dll")) {
        if (auto set = reinterpret_cast<SetCharacteristics>(
                GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW"))) {
            DWORD task = 0;
            registered = set(L"Games", &task) != nullptr;
        }
    }
    if (!registered) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    HookLog("FramePacing: thread %lu %s\n", GetCurrentThreadId(),
            registered ? "registered with the multimedia scheduler (Games)"
                       : "priority raised (multimedia scheduler unavailable)");
    return registered;
}

// Called after every Present of the game's device, outside the lock.
void LogStall(LONGLONG previousPresent, LONGLONG frameStart, LONGLONG beforePresent, LONGLONG now)
{
    // What the frames up to this one spent on netcode, by difference.
    static int64_t lastWaitQpc = 0;
    static uint32_t lastResimulated = 0;
    int64_t waitQpc;
    uint32_t resimulated;
    Controller_GetLagTotals(&waitQpc, &resimulated);
    const double inputWaitMs = (waitQpc - lastWaitQpc) * g_qpcToMs;
    const uint32_t resimulatedFrames = resimulated - lastResimulated;
    lastWaitQpc = waitQpc;
    lastResimulated = resimulated;

    if (!previousPresent || (now - previousPresent) * g_qpcToMs < kStallMs) return;
    if (LoadDiag_Loading()) return;
    char parts[96];
    if (frameStart >= previousPresent && beforePresent >= frameStart)
        snprintf(parts, sizeof(parts), "%.0f ms before the frame began, %.0f ms of work, %.0f ms in Present",
                 (frameStart - previousPresent) * g_qpcToMs, (beforePresent - frameStart) * g_qpcToMs,
                 (now - beforePresent) * g_qpcToMs);
    else // a Present with no frame start of its own
        snprintf(parts, sizeof(parts), "%.0f ms before Present, %.0f ms in Present",
                 (beforePresent - previousPresent) * g_qpcToMs, (now - beforePresent) * g_qpcToMs);
    const HWND front = GetForegroundWindow();
    DWORD frontProcess = 0;
    if (front) GetWindowThreadProcessId(front, &frontProcess);
    HookLog("FramePacing: the picture stood still for %.0f ms: %s | %.0f ms of it waiting for "
            "the opponent's input, %u frames resimulated | net frame %d, window %s t=%lu\n",
            (now - previousPresent) * g_qpcToMs, parts, inputWaitMs, resimulatedFrames,
            Controller_GetNetFrameCount(),
            frontProcess == GetCurrentProcessId() ? "in front" : "not in front", GetTickCount());
}

} // namespace

void FramePacing_OnFrameStart()
{
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    AcquireSRWLockExclusive(&g_lock);
    if (g_lastStart)
        g_starts.Add(static_cast<float>((counter.QuadPart - g_lastStart) * g_qpcToMs));
    g_lastStart = g_frameStart = counter.QuadPart;
    ReleaseSRWLockExclusive(&g_lock);
}

static void NoteWaitLate(LONGLONG now, LONGLONG target)
{
    if (!kPacingLog) return;
    const float late = static_cast<float>((now - target) * g_qpcToMs);
    if (late > g_logWaitLate.load(std::memory_order_relaxed))
        g_logWaitLate.store(late, std::memory_order_relaxed);
}

void FramePacing_WaitUntil(int64_t targetQpc, bool spin)
{
    const double ticksPerMs = 1.0 / g_qpcToMs;
    // A timer that can wake within a fraction of a millisecond (Windows 10
    // 1803 and later); without one, Sleep(1), which can run a millisecond over.
    thread_local HANDLE timer = PreciseTimerAvailable()
        ? CreateWaitableTimerExW(nullptr, nullptr, kHighResolutionTimer, TIMER_ALL_ACCESS)
        : nullptr;
    // The sleep is aimed kSpinMs short of the target and the rest is spun.
    // A sleep alone was tried: it usually lands within 0.2 ms, but about
    // once a minute it woke 1 to 2 ms late (once 4 ms), and each of those was
    // a frame shown that late. One millisecond of spin brings all of those
    // but the rarest under a millisecond late, for half the processor time
    // two would take. `overshootMs` (how late sleeps have landed lately)
    // only widens the spin on a system whose sleeps are worse than that.
    thread_local double overshootMs = 0.0;
    constexpr double kSpinMs = 1.0, kMostSpinMs = 4.0;
    // A thread the system treats as a game's is woken more promptly, which is
    // what lets the spin go.
    thread_local const bool boosted = BoostWaitingThread();
    (void)boosted;

    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    for (;;) {
        const double remainingMs = (targetQpc - now.QuadPart) / ticksPerMs;
        if (remainingMs <= 0.0) {
            NoteWaitLate(now.QuadPart, targetQpc);
            return;
        }
        double spinMs = overshootMs * 1.25;
        if (spinMs < kSpinMs) spinMs = kSpinMs;
        if (spinMs > kMostSpinMs) spinMs = kMostSpinMs;
        if (!spin) spinMs = 0.0;
        const double sleepMs = remainingMs - spinMs;
        if (sleepMs < 0.05 || (!timer && sleepMs < 1.0)) break; // the rest is spun
        const LONGLONG before = now.QuadPart;
        if (timer) {
            LARGE_INTEGER due;
            due.QuadPart = -static_cast<LONGLONG>(sleepMs * 10000.0); // relative, 100 ns units
            if (!SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) ||
                WaitForSingleObject(timer, 50) != WAIT_OBJECT_0) {
                CloseHandle(timer);
                timer = nullptr; // not usable here: Sleep from now on
                if (g_preciseTimer.exchange(0, std::memory_order_relaxed) != 0)
                    HookLog("FramePacing: high-resolution timer stopped working; "
                            "waits use Sleep(1) and a spin of up to 2 ms\n");
                continue;
            }
        } else {
            Sleep(1);
        }
        QueryPerformanceCounter(&now);
        const double asked = timer ? sleepMs : 1.0;
        const double over = (now.QuadPart - before) / ticksPerMs - asked;
        // A typical figure, not the worst: it moves a tenth of the way to
        // each new sample, so one late wake does not widen the spin.
        overshootMs += ((over > 0.0 ? over : 0.0) - overshootMs) * 0.1;
    }
    if (!spin) return;
    do {
        YieldProcessor();
        QueryPerformanceCounter(&now);
    } while (now.QuadPart < targetQpc);
    NoteWaitLate(now.QuadPart, targetQpc);
}

int64_t FramePacing_BeforePresent(IDirect3DDevice9* device)
{
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    if (!IsGameDevice(device)) return counter.QuadPart;
    AcquireSRWLockExclusive(&g_lock);
    const LONGLONG start = g_frameStart;
    g_frameStart = 0; // one Present per frame start; work is recorded here
    g_presentedStart = start;
    LONGLONG target = 0;
    g_holdMs = 0.0f;
    g_displayHeldMs = 0.0f;
    if (start && counter.QuadPart >= start) {
        const float work = static_cast<float>((counter.QuadPart - start) * g_qpcToMs);
        // VSync paces the frame itself; with it on there is nothing to even out.
        if (!IsLaunchVsyncEnabled() && g_holdWorkCount >= 30) {
            float top[3] = {}; // the three longest, longest first
            for (int i = 0; i < g_holdWorkCount; ++i) {
                const float value = g_holdWork[i];
                // A frame longer than the hold may be is late whatever the
                // hold is; counting it only held every other frame back
                // (2026-11-20: work 1 to 3 ms, held to 10 ms for seconds).
                if (value > kHoldLimitMs) continue;
                if (value > top[0]) { top[2] = top[1]; top[1] = top[0]; top[0] = value; }
                else if (value > top[1]) { top[2] = top[1]; top[1] = value; }
                else if (value > top[2]) top[2] = value;
            }
            float hold = top[2] + kHoldMarginMs;
            if (hold > kHoldLimitMs) hold = kHoldLimitMs;
            // The hold point moving is itself an uneven frame, so it only
            // moves gradually on the way down (1.8 ms a second); it rises at
            // once, since the frames that raised it were late anyway.
            static float eased = 0.0f;
            if (hold >= eased) eased = hold;
            else eased = eased - hold > kHoldEaseMs ? eased - kHoldEaseMs : hold;
            hold = eased;
            if (kPacingLog) {
                if (!g_log.held || hold < g_log.holdMin) g_log.holdMin = hold;
                if (hold > g_log.holdMax) g_log.holdMax = hold;
                ++g_log.held;
                if (work > hold) {
                    ++g_log.exceeded;
                    if (work - hold > g_log.overMax) g_log.overMax = work - hold;
                }
            }
            if (hold > work) {
                g_holdMs = hold;
                target = start + static_cast<LONGLONG>(hold / g_qpcToMs);
            }
        }
        g_work.Add(work);
        g_holdWork[g_holdWorkNext] = work;
        g_holdWorkNext = (g_holdWorkNext + 1) % kHoldWindow;
        if (g_holdWorkCount < kHoldWindow) ++g_holdWorkCount;
        // Then the display: a present that would land where it may or may not
        // make the next refresh waits until it certainly does not
        // (display_sync_logic.h). VSync on waits for the refresh by itself.
        if (!IsLaunchVsyncEnabled() && g_displayValid) {
            const LONGLONG at = target > counter.QuadPart ? target : counter.QuadPart;
            const LONGLONG limit = start + static_cast<LONGLONG>(kLatchHoldLimitMs / g_qpcToMs);
            const LONGLONG held = g_display.Guard(at, limit);
            if (held > at) {
                g_displayHeldMs = static_cast<float>((held - at) * g_qpcToMs);
                target = held;
            }
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (!target) return counter.QuadPart;
    FramePacing_WaitUntil(target);
    QueryPerformanceCounter(&counter);
    if (kPacingLog) {
        const float late = static_cast<float>((counter.QuadPart - target) * g_qpcToMs);
        if (late > g_logHoldLate) g_logHoldLate = late;
    }
    return counter.QuadPart;
}

void FramePacing_OnPresent(IDirect3DDevice9* device, int64_t beforeToken)
{
    if (!IsGameDevice(device)) return;
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    // Present statistics: several COM calls, so a backend without them is
    // asked again after two seconds, then four, up to a minute (DXVK writes a
    // line to its own log every time it is asked).
    D3DPRESENTSTATS presentStats = {};
    UINT lastPresent = 0;
    int read = 0;
    const LONGLONG nowMs = static_cast<LONGLONG>(counter.QuadPart * g_qpcToMs);
    static LONGLONG retryMs = 0, retryAfterMs = 2000; // the presenting thread's own
    if (nowMs >= retryMs) {
        read = ReadPresentStats(device, &presentStats, &lastPresent);
        if (read > 0) {
            retryAfterMs = 2000;
        } else if (read == 0) { // started again (-1) is asked again at the next frame
            retryMs = nowMs + retryAfterMs;
            if (retryAfterMs < 60000) retryAfterMs *= 2;
        }
    }
    int state = -1;
    double hz = 0.0, latchAfter = 0.0, latchBefore = 0.0, bandLo = 0.0, bandHi = 0.0;
    AcquireSRWLockExclusive(&g_lock);
    UpdateDisplay(read, presentStats, lastPresent, beforeToken ? beforeToken : counter.QuadPart,
                  counter.QuadPart);
    {
        bool both = false;
        const bool band = g_display.Band(&bandLo, &bandHi);
        const int now = !g_displayValid ? 0 : band ? 2 : 1;
        // No statistics is said once (the retries find the same), and the
        // rest only once the rate is measured.
        const bool sayable = now == 0 ? g_displayLogged < 0 && read == 0
                                      : g_display.RefreshHz() > 0.0;
        if (now != g_displayLogged && sayable && !(now == 1 && g_displayLogged == 2)) {
            g_displayLogged = state = now;
            hz = g_display.RefreshHz();
            g_display.Bounds(&latchAfter, &latchBefore, &both);
        }
    }
    if (beforeToken)
        g_presentTime.Add(static_cast<float>((counter.QuadPart - beforeToken) * g_qpcToMs));
    const LONGLONG previousPresent = g_lastPresent, frameStart = g_presentedStart;
    if (g_lastPresent)
        g_intervals.Add(static_cast<float>((counter.QuadPart - g_lastPresent) * g_qpcToMs));
    g_lastPresent = counter.QuadPart;
    PacingLogWindow log;
    const bool report = kPacingLog && ++g_log.frames >= kWindow;
    if (report) {
        log = g_log;
        g_log = {};
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (state >= 0) LogDisplayState(state, hz, latchAfter, latchBefore, bandLo, bandHi);
    LogStall(previousPresent, frameStart, beforeToken, counter.QuadPart);

    if (report) {
        // early/late: frames more than 1 ms short of / over 16.67 ms.
        // exceeded: frames whose work ran past the hold point, and by how much.
        const FramePacingStats stats = FramePacing_Get();
        int early = 0;
        AcquireSRWLockShared(&g_lock);
        for (int i = 0; i < g_intervals.count; ++i)
            if (g_intervals.values[i] < kTargetMs - 1.0) ++early;
        ReleaseSRWLockShared(&g_lock);
        // wait_late / hold_late: the latest any wait, and the hold wait,
        // returned past its target (a first wait entered late counts too).
        const float waitLate = g_logWaitLate.exchange(0.0f, std::memory_order_relaxed);
        const float holdLate = g_logHoldLate;
        g_logHoldLate = 0.0f;
        HookLog("PACING 2s avg=%.2f worst=%.2f late=%u early=%d start_worst=%.2f work=%.2f-%.2f "
                "present_max=%.2f hold=%.2f-%.2f held=%d exceeded=%d over_max=%.2f "
                "wait_late=%.2f hold_late=%.2f vsync=%d even=%d timer=%d backend=\"%s\"\n",
                stats.averageMs, stats.worstMs, stats.late, early, stats.startWorstMs,
                stats.workMinMs, stats.workMaxMs, stats.presentMaxMs, log.holdMin, log.holdMax,
                log.held, log.exceeded, log.overMax, waitLate, holdLate,
                IsLaunchVsyncEnabled() ? 1 : 0,
                IsLaunchVsyncEnabled() ? 0 : 1, PreciseTimerAvailable() ? 1 : 0, D3D9Ex_BackendName());
    }
}

FramePacingStats FramePacing_Get()
{
    FramePacingStats stats = {};
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    AcquireSRWLockShared(&g_lock);
    if (g_intervals.count >= 30) {
        double sum = 0.0, worst = 0.0;
        for (int i = 0; i < g_intervals.count; ++i) {
            sum += g_intervals.values[i];
            const double off = std::fabs(g_intervals.values[i] - kTargetMs);
            if (off > worst) worst = off;
            if (g_intervals.values[i] > kLateMs) ++stats.late;
        }
        stats.valid = true;
        stats.averageMs = static_cast<float>(sum / g_intervals.count);
        stats.worstMs = static_cast<float>(worst);
    }
    for (int i = 0; i < g_starts.count; ++i) {
        const float off = std::fabs(g_starts.values[i] - static_cast<float>(kTargetMs));
        if (off > stats.startWorstMs) stats.startWorstMs = off;
    }
    for (int i = 0; i < g_work.count; ++i) {
        if (!i || g_work.values[i] < stats.workMinMs) stats.workMinMs = g_work.values[i];
        if (g_work.values[i] > stats.workMaxMs) stats.workMaxMs = g_work.values[i];
    }
    for (int i = 0; i < g_presentTime.count; ++i)
        if (g_presentTime.values[i] > stats.presentMaxMs) stats.presentMaxMs = g_presentTime.values[i];
    stats.holdMs = g_holdMs;
    stats.displayValid = g_displayValid && g_display.RefreshHz() > 0.0;
    stats.refreshHz = static_cast<float>(g_display.RefreshHz());
    stats.latchHeldMs = g_displayHeldMs;
    {
        double lo, hi;
        stats.latchKnown = g_display.Band(&lo, &hi);
    }
    const LONGLONG second = static_cast<LONGLONG>(counter.QuadPart * g_qpcToMs) / 1000;
    for (const Bucket& bucket : g_buckets) {
        if (second - bucket.second >= kDisplaySeconds) continue;
        stats.uneven += bucket.uneven;
        stats.dropped += bucket.dropped;
    }
    ReleaseSRWLockShared(&g_lock);
    return stats;
}

void FramePacing_LogGameSummary()
{
    using DisplaySyncLogic::Counters;
    AcquireSRWLockExclusive(&g_lock);
    const Counters now = g_display.counters, then = g_displayAtSummary;
    g_display.counters.heldMostMs = 0.0; // the longest is per game
    g_displayAtSummary = g_display.counters;
    const bool valid = g_displayValid;
    const double hz = g_display.RefreshHz(), noise = g_display.ClockNoiseMs();
    double after = 0.0, before = 0.0, lo = 0.0, hi = 0.0;
    bool both = false;
    const bool bounds = g_display.Bounds(&after, &before, &both);
    const bool band = g_display.Band(&lo, &hi);
    int frames = 0, refreshes = 0;
    g_display.Pattern(&frames, &refreshes);
    ReleaseSRWLockExclusive(&g_lock);
    if (!valid || hz <= 0.0) {
        HookLog("FramePacing: game summary: no present statistics (%s), vsync=%d\n",
                D3D9Ex_BackendName(), IsLaunchVsyncEnabled() ? 1 : 0);
        return;
    }
    const uint32_t shown = now.shown - then.shown, held = now.held - then.held;
    char latch[160];
    if (band)
        snprintf(latch, sizeof(latch), "latch %.2f to %.2f ms before a refresh%s, presents "
                 "%.2f to %.2f ms before one held", after, before, both ? " (both seen)" : "",
                 lo, hi);
    else if (bounds)
        snprintf(latch, sizeof(latch), "latch %.2f to %.2f ms before a refresh%s, nothing held "
                 "for it", after, before, both ? " (both seen)" : "");
    else
        snprintf(latch, sizeof(latch), "latch not known");
    // refreshes: how many frames stayed up for 0, 1, 2, 3, 4 and 5 or more.
    HookLog("FramePacing: game summary: display %.3f Hz (a 60 fps pattern of %d frames in %d "
            "refreshes, refresh times off by %.2f ms), vsync=%d | %u frames shown: %u off the "
            "pattern of %u checked, %u never shown, %u not seen either way | refreshes a frame "
            "stayed up 0:%u 1:%u 2:%u 3:%u 4:%u 5+:%u | %s | held %u presents (avg %.2f ms, "
            "most %.2f ms), %u had no time to be | %u shown late by something else, %u "
            "statistics made no sense, latch learnt again %u times\n",
            hz, frames, refreshes, noise, IsLaunchVsyncEnabled() ? 1 : 0,
            shown, now.uneven - then.uneven, now.patterned - then.patterned,
            now.dropped - then.dropped, now.unseen - then.unseen,
            now.refreshes[0] - then.refreshes[0], now.refreshes[1] - then.refreshes[1],
            now.refreshes[2] - then.refreshes[2], now.refreshes[3] - then.refreshes[3],
            now.refreshes[4] - then.refreshes[4], now.refreshes[5] - then.refreshes[5],
            latch, held, held ? (now.heldMs - then.heldMs) / held : 0.0, now.heldMostMs,
            now.notHeld - then.notHeld, now.stalls - then.stalls, now.odd - then.odd,
            now.relearned - then.relearned);
}
