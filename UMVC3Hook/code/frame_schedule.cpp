// When a frame starts, and when a netplay frame takes the opponent's input.
// See frame_schedule.h.
#include "../pch.h"
#include "frame_schedule.h"

#include "controller.h"
#include "frame_pacing.h"
#include "lag_diagnostics.h"
#include "mk10utils.h"
#include "rollback.h"

#include <atomic>

static constexpr uintptr_t PTR_SMAIN = 0x140e177e8;

// sMain::move paces a frame with a loop of Sleep(1) until its real counter
// (+0x60) reaches the ideal one (+0x68): each frame then starts up to a
// millisecond or so late, by a different amount every time (measured: frame
// starts 15.7 to 17.7 ms apart). The mod waits out the same interval first, to
// the tick (FramePacing_WaitUntil: a timer sleep, then a short spin). The
// native loop then finds the time already up and does not sleep.
//
// The moment the native loop would stop waiting, or false when it would not
// wait at all (variable frame timing, a frame already late).
//
// evenIfPast: the deadline of a frame that is already late too, for measuring
// against it (FrameSchedule_TakeDeadlineQpc).
static bool FrameDeadline(uint64_t main, int64_t* deadline, bool evenIfPast = false)
{
    if (!*(uint8_t*)(main + 0x58)) return false;      // mFrameWait: fixed frame timing only
    const int64_t real = *(int64_t*)(main + 0x60);    // mRealCounter
    const int64_t ideal = *(int64_t*)(main + 0x68);   // mIdealCounter
    const int64_t previous = *(int64_t*)(main + 0x70); // mPrevCounter: QPC at the last update
    const float fps = *(float*)(main + 0x50);         // mFps scales elapsed ticks into the counters
    if (previous <= 0 || fps < 1.0f || (ideal <= real && !evenIfPast)) return false;
    static int64_t frequency = 0;
    if (!frequency) {
        LARGE_INTEGER value;
        QueryPerformanceFrequency(&value);
        frequency = value.QuadPart;
    }
    // Ticks until the native sum reaches the ideal counter, and a little
    // over, so its float arithmetic cannot land just short and sleep again.
    const int64_t remaining = (int64_t)((double)(ideal - real) / (double)fps) + frequency / 20000;
    if (remaining > frequency / 20) return false;     // more than 50 ms: not ordinary pacing
    *deadline = previous + remaining;
    return true;
}

// Whole frame times to add before the next paced frame starts.
static int g_delayFrames = 0;
void Rollback_DelayNextFrame(int frames)
{
    if (frames > 0) g_delayFrames += frames;
}

// Moves this frame's deadline before anything waits for it. Called by both
// waits of a netplay frame: the stretch is applied by the first only.
static bool g_frameStretched = false;
static void AdjustFrameSchedule(uint64_t main)
{
    const bool stretched = g_frameStretched;
    g_frameStretched = true;
    if (!*(uint8_t*)(main + 0x58)) { // mFrameWait: fixed frame timing only
        g_delayFrames = 0;
        return;
    }
    static int64_t ticksPerFrame = 0;
    if (!ticksPerFrame) {
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        ticksPerFrame = frequency.QuadPart;
    }
    // Time sync (controller.cpp): while this game runs ahead of the
    // opponent's, each frame is asked to start a little later. In fixed frame
    // timing sMain::move waits until its real counter reaches the ideal one
    // (+0x68), and one frame is one second's worth of counter ticks on both;
    // moving the ideal counter on by a fraction of that lengthens this frame
    // by the same fraction, with no frame held or dropped.
    const float stretch = stretched ? 0.0f : Controller_GetFrameStretch();
    if (stretch > 0.0f)
        *(int64_t*)(main + 0x68) += (int64_t)((double)stretch * (double)ticksPerFrame);
    // A frame's worth more is one frame time more to wait, and the frames
    // after it keep the new schedule.
    if (g_delayFrames > 0)
        *(int64_t*)(main + 0x68) += (int64_t)g_delayFrames * ticksPerFrame;
    g_delayFrames = 0;
}

// ---------------------------------------------------------------------------
// The wait before a netplay frame's input decision.
//
// A frame's work is: take the opponent's input that has arrived, correct the
// frames it disproves (rollback), snapshot, then wait for the frame's time,
// read the pad and simulate. Until 2026-12-04 the wait came after the
// decision, and it is most of the frame (about 12 ms of 16.7): input that
// arrived during it was not used for the frame about to be simulated, and
// cost a one-frame rollback at the next. At one frame of input delay that was
// every change of the opponent's input, on any connection.
//
// Now most of the wait is taken first (FrameSchedule_WaitForDecision, called
// ahead of Controller_OnFrameStart), up to a margin before the deadline that
// the decision, a correction and the snapshot fit in.
// FrameSchedule_WaitForDeadline waits out whatever is left. The margin follows what that work has taken lately: the
// third longest of the last five seconds (about the 99th percentile) and half
// a millisecond, as for the even-pacing hold in frame_pacing.cpp. A
// correction longer than the margin starts its frame that much late, which
// sMain::move carries into the next one.
//
// The margin costs the frame's own input nothing: what arrives during it is
// taken as the frame starts (Controller_ResolveInputAtFrameStart). It is only
// the correction of earlier frames that waits for the next frame's decision.
// ---------------------------------------------------------------------------
static constexpr int kDecisionWindow = 300;
static constexpr float kDecisionMarginSlackMs = 0.5f;
static constexpr float kDecisionMarginLeastMs = 2.0f;
static constexpr float kDecisionMarginMostMs = 10.0f; // about the wait there was before
static constexpr float kDecisionMarginFirstMs = 3.0f; // until there is something to go by
static float g_decisionWork[kDecisionWindow] = {};
static int g_decisionWorkCount = 0, g_decisionWorkNext = 0;
static int64_t g_decisionStartQpc = 0; // 0: this frame had no wait before its decision
static std::atomic<float> g_decisionMarginMs{0.0f};

static double QpcToMs()
{
    static double value = 0.0;
    if (value == 0.0) {
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        value = 1000.0 / (double)frequency.QuadPart;
    }
    return value;
}

static float DecisionMarginMs()
{
    if (g_decisionWorkCount < 30) return kDecisionMarginFirstMs;
    float top[3] = {}; // the three longest, longest first
    for (int i = 0; i < g_decisionWorkCount; ++i) {
        const float value = g_decisionWork[i];
        if (value > top[0]) { top[2] = top[1]; top[1] = top[0]; top[0] = value; }
        else if (value > top[1]) { top[2] = top[1]; top[1] = value; }
        else if (value > top[2]) top[2] = value;
    }
    float margin = top[2] + kDecisionMarginSlackMs;
    if (margin < kDecisionMarginLeastMs) margin = kDecisionMarginLeastMs;
    if (margin > kDecisionMarginMostMs) margin = kDecisionMarginMostMs;
    return margin;
}

static FrameScheduleTimes g_times;

const FrameScheduleTimes& FrameSchedule_Times()
{
    return g_times;
}

static int64_t NowQpc()
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

void FrameSchedule_WaitForDecision()
{
    g_decisionStartQpc = 0;
    g_times = {};
    g_times.decisionEntered = NowQpc();
    const uint64_t main = *(uint64_t*)_addr(PTR_SMAIN);
    if (!main) return;
    AdjustFrameSchedule(main);
    int64_t deadline = 0;
    if (!FrameDeadline(main, &deadline)) return;
    const float margin = DecisionMarginMs();
    g_decisionMarginMs.store(margin, std::memory_order_relaxed);
    const int64_t target = deadline - (int64_t)((double)margin / QpcToMs());
    LARGE_INTEGER entered;
    QueryPerformanceCounter(&entered);
    {
        // A sleep alone: the wait that has to end on the tick is the one for
        // the deadline (FrameSchedule_WaitForDeadline). Spinning out the end of this one as
        // well was a second millisecond of processor time in every frame.
        LagDiagnosticScope diagnostic(LagMetric::Pacing);
        FramePacing_WaitUntil(target, false);
    }
    g_times.decisionTarget = target;
    g_times.decisionWoke = NowQpc();
    // The work is timed from where the wait was to end, so a sleep that runs
    // over counts as work and the margin comes to allow for it.
    g_decisionStartQpc = target > entered.QuadPart ? target : entered.QuadPart;
}

float FrameSchedule_DecisionMarginMs()
{
    return g_decisionMarginMs.load(std::memory_order_relaxed);
}

// The decision's work is over: the frame is about to wait for its time.
static void NoteFrameDecisionWork()
{
    if (!g_decisionStartQpc) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    float work = (float)((double)(now.QuadPart - g_decisionStartQpc) * QpcToMs());
    if (work < 0.0f) work = 0.0f; // the sleep ended a little early
    g_decisionStartQpc = 0;
    // A frame held for the opponent's input, or a correction longer than the
    // margin may be, is late whatever the margin is.
    if (work > kDecisionMarginMostMs) return;
    g_decisionWork[g_decisionWorkNext] = work;
    g_decisionWorkNext = (g_decisionWorkNext + 1) % kDecisionWindow;
    if (g_decisionWorkCount < kDecisionWindow) ++g_decisionWorkCount;
}

// The deadline of the frame FrameSchedule_WaitForDeadline last waited for.
static int64_t g_frameDeadlineQpc = 0;

void FrameSchedule_WaitForDeadline(uint64_t main)
{
    NoteFrameDecisionWork();
    AdjustFrameSchedule(main);
    g_frameStretched = false; // the native move that follows ends this frame's schedule
    int64_t deadline = 0;
    g_frameDeadlineQpc = FrameDeadline(main, &deadline, true) ? deadline : 0;
    g_times.deadline = g_frameDeadlineQpc;
    g_times.deadlineEntered = NowQpc();
    if (FrameDeadline(main, &deadline)) FramePacing_WaitUntil(deadline);
    g_times.deadlineWoke = NowQpc();
}

int64_t FrameSchedule_TakeDeadlineQpc()
{
    const int64_t deadline = g_frameDeadlineQpc;
    g_frameDeadlineQpc = 0;
    return deadline;
}

// ---------------------------------------------------------------------------
// DIAGNOSTIC: slow_section.h.
// ---------------------------------------------------------------------------
#include "slow_section.h"
#include "controller.h"
#include "netplay.h"
#include <atomic>
extern void HookLog(const char* fmt, ...);

int64_t SlowSection_Begin()
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

void SlowSection_End(const char* name, int64_t start, double slowMs)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const double ms = (double)(now.QuadPart - start) * QpcToMs();
    if (ms < slowMs || !Netplay_IsActive()) return;
    HookLog("Frame: slow: %s took %.2f ms (net frame %d, thread %lu)\n", name, ms,
            Controller_GetNetFrameCount(), GetCurrentThreadId());
}
