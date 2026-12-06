// Two games playing each other over a modelled connection, on a virtual clock:
// how much rollback the frame schedule of 2026-12-04 (commit 33cdbab) saves.
//
// Production code, compiled in once per peer (tools/test_input_timing_simulation.py
// extracts it into production_shared.inc and production_peer.inc):
//   - frame_schedule.cpp, whole: the wait before the input decision, its margin,
//     the frame deadline and the time-sync stretch;
//   - controller.cpp: time sync (SampleTimeSync, UpdateTimeSync);
//   - framestepper.cpp: StartMomentReached;
//   - LaunchMenu.cpp: the automatic input delay for a ping;
//   - netplay.h: InputPacket and its clock stamp layout.
//
// Modelled here, not production code:
//   - sMain::move's fixed-timing counters (doc/main.md);
//   - the order of a netplay frame and what each part costs (Costs below);
//   - Controller_OnFrameStart's packet acceptance, prediction, conflict check
//     and prediction budget, without input suggestions (a later commit);
//   - the service thread's packet stamp, the Steam bridge, the connection;
//   - the players: each pad changes at random moments.
//
// Each of the commit's four changes is a switch, so a run can be made with any
// of them alone; so is the second look for input at the frame's start
// (Controller_ResolveInputAtFrameStart), which came the day after, and the
// correction of earlier frames it makes there (`late_correct`). One game per
// run; prints its sums over both peers as JSON.
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <queue>
#include <random>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// What the production code is given in place of Windows and the rest of the mod.
// ---------------------------------------------------------------------------
struct LARGE_INTEGER { int64_t QuadPart; };
using ULONGLONG = unsigned long long;
using enet_uint32 = uint32_t;
static constexpr int64_t kQpcHz = 10'000'000; // QueryPerformanceFrequency on Windows 10 and later

static int64_t Ticks(double ms) { return (int64_t)std::llround(ms * (kQpcHz / 1000.0)); }
static double Ms(int64_t ticks) { return (double)ticks * 1000.0 / kQpcHz; }

struct Peer;
static Peer* g_cur = nullptr; // the peer whose code is running

static bool QueryPerformanceCounter(LARGE_INTEGER* value);
static bool QueryPerformanceFrequency(LARGE_INTEGER* value) { value->QuadPart = kQpcHz; return true; }
static uint64_t GetTickCount64();
static void FramePacing_WaitUntil(int64_t targetQpc, bool spin = true);
static uintptr_t _addr(uintptr_t address);
static uint32_t Netplay_GetAverageRTT();
static uint32_t Netplay_GetRTT() { return Netplay_GetAverageRTT(); }
static bool Netplay_IsActive() { return true; }
static bool FrameStepper_IsBattleSynchronized() { return true; }
static bool FrameStepper_IsMatchRestartPending() { return false; }
static void HookLog(const char*, ...) {}
enum class LagMetric { Pacing };
struct LagDiagnosticScope { explicit LagDiagnosticScope(LagMetric) {} ~LagDiagnosticScope() {} };

#include "production_shared.inc" // InputPacket, INPUT_*, kNetplayRollbackFrames, GetAutomaticNetplaySettings

// What the simulation calls and reads of one peer's copy of the production code.
struct PeerCode {
    void (*waitForDecision)();
    void (*waitForDeadline)(uint64_t main);
    float (*decisionMarginMs)();
    void (*sampleTimeSync)(const InputPacket& packet, int64_t arrivalQpc);
    void (*updateTimeSync)();
    bool (*startMomentReached)();
    bool (*frameAdvantage)(float* frames);
    int32_t* netFrameCount;
    int64_t* frameStartQpc;
    int64_t* qpcFrequency;
    float* localLead;
    int64_t* localReleaseQpc;
};

#define PEER_CODE_TABLE                                                                  \
    static PeerCode Code()                                                               \
    {                                                                                    \
        return {&FrameSchedule_WaitForDecision, &FrameSchedule_WaitForDeadline,          \
                &FrameSchedule_DecisionMarginMs, &SampleTimeSync, &UpdateTimeSync,       \
                &StartMomentReached, &Controller_GetFrameAdvantage, &g_netFrameCount,    \
                &g_frameStartQpc, &g_qpcFrequency, &g_localLead, &g_localReleaseQpc};    \
    }

namespace PeerCodeA {
static int32_t g_netFrameCount = -1;
static int64_t g_localReleaseQpc = 0;
#include "production_peer.inc"
PEER_CODE_TABLE
}
namespace PeerCodeB {
static int32_t g_netFrameCount = -1;
static int64_t g_localReleaseQpc = 0;
#include "production_peer.inc"
PEER_CODE_TABLE
}

// ---------------------------------------------------------------------------
// The run's settings.
// ---------------------------------------------------------------------------
struct Costs { // ms; each is varied by 15% either way, and one in a hundred takes about twice as long
    // Controller_OnFrameStart's packet drain and the frame's snapshot. The
    // margin a real game settled on with no rollback was 2.2 ms (third
    // longest of 300 plus 0.5).
    double decision = 0.9;
    // A correction: the restore, and each frame played again. Real games with
    // rollbacks 3 to 4 frames deep settled on margins of 4.9 and 5.2 ms.
    double restore = 0.4;
    double resimFrame = 0.85;
    double padRead = 0.15;   // frame start to the first character's pad read
    double simulate = 1.5;   // pad read to sRender::move
    double render = 2.5;     // sRender::move to the frame's end
};

struct Config {
    // The four changes of the commit.
    bool decisionWait = true;   // FrameSchedule_WaitForDecision ahead of the input decision
    bool sendAtPadRead = true;  // PublishInputAtCapture
    bool startTogether = true;  // StartMomentReached
    bool bridgeWake = true;     // Steam bridge thread woken by outgoing packets
    // Since 2026-12-05, Controller_ResolveInputAtFrameStart: the frame's own
    // input is looked for a second time, after the wait for the deadline.
    bool lateResolve = true;
    // The second look also corrects the earlier frames its packets disprove,
    // there and then, after the frame's deadline
    // (Rollback_CorrectAtFrameStart). That correction's time comes after the
    // frame's start (late_correct_ms). With `decisionWait` off this is the
    // order of a GGPO-style loop: the whole wait, then drain, correct and
    // simulate, and no margin; the game keeps the wait before the decision.
    bool lateCorrect = true;

    double latencyMs = 20.0;    // one way
    double jitterMs = 1.0;      // mean of the extra a packet takes (exponential)
    double asymmetryMs = 0.0;   // added from A to B, taken from B to A
    double lossPercent = 0.0;
    bool steam = false;         // through the Steam bridge
    int delay = -1;             // input delay in frames; -1: the automatic one for the ping
    double changesPerFrame = 0.18; // pad changes; a real game sent 566 in 3113 frames
    double seconds = 60.0;
    double driftPpm = 20.0;     // B's clock against A's
    double hitchEverySeconds = 0.0; // a frame that takes hitchMs longer, each peer
    double hitchMs = 30.0;
    double rttErrorMs = 2.0;    // how far the measured round trip is from the real one
    int seed = 1;               // one game per run: the production code's state is the process's
    Costs costs;
};

// ---------------------------------------------------------------------------
// Results.
// ---------------------------------------------------------------------------
static constexpr int kStartFrames = 300; // the first five seconds are counted apart

struct Tally {
    uint64_t frames = 0, rollbacks = 0, resimulated = 0, deepest = 0, waits = 0, late = 0;
    double waitMs = 0, lateMs = 0, leadMs = 0, marginMs = 0, offsetMs = 0, intervalErrorMs = 0;
    uint64_t offsetFrames = 0, intervals = 0;
    // Corrections made after the frame's start (lateCorrect), and what they took.
    uint64_t lateCorrections = 0;
    double lateCorrectMs = 0, lateCorrectMaxMs = 0;
    void Add(const Tally& other)
    {
        lateCorrections += other.lateCorrections;
        lateCorrectMs += other.lateCorrectMs;
        lateCorrectMaxMs = std::max(lateCorrectMaxMs, other.lateCorrectMaxMs);
        frames += other.frames; rollbacks += other.rollbacks; resimulated += other.resimulated;
        deepest = std::max(deepest, other.deepest); waits += other.waits; late += other.late;
        waitMs += other.waitMs; lateMs += other.lateMs; leadMs += other.leadMs;
        marginMs += other.marginMs; offsetMs += other.offsetMs;
        intervalErrorMs += other.intervalErrorMs; offsetFrames += other.offsetFrames;
        intervals += other.intervals;
    }
};

// ---------------------------------------------------------------------------
// One game.
// ---------------------------------------------------------------------------
static constexpr int kRing = 256;
static constexpr int kHistory = NET_HISTORY_SIZE;

struct Inbound { InputPacket packet; int64_t arrivalQpc; };

struct Peer {
    int id = 0;
    PeerCode code{};
    const Config* config = nullptr;
    int delay = 1;
    // Clock: `now` is the simulation's time in ticks; the peer's own
    // performance counter runs from another origin at a slightly other rate.
    int64_t now = 0;
    int64_t qpcBase = 0;
    double qpcRate = 1.0;
    int64_t Qpc(int64_t at) const { return qpcBase + (int64_t)std::llround((double)at * qpcRate); }
    int64_t FromQpc(int64_t qpc) const { return (int64_t)std::ceil((double)(qpc - qpcBase) / qpcRate); }

    // sMain, as far as pacing reads it (doc/main.md).
    alignas(8) uint8_t main[0x100] = {};
    uint64_t mainPointer = 0;
    template <class T> T& Main(size_t offset) { return *(T*)(main + offset); }

    // controller.cpp's state.
    int32_t frame = 0;
    uint32_t received[kRing] = {}, used[kRing] = {}, scheduled[kRing] = {};
    int32_t confirmedFrame[kRing], scheduledFrame[kRing];
    int32_t lastRemoteFrame = -1;
    uint32_t lastRemoteInput = 0;
    uint32_t localPending = 0;
    bool capturePublished = false;
    std::deque<Inbound> inbound;
    bool waiting = false;
    int64_t waitStart = 0;
    int32_t pendingDepth = 0;
    // netplay.cpp's state.
    int32_t clockFrame = -1;
    int64_t clockStartQpc = 0;
    InputPacket lastPacket{};
    bool hasPacket = false;
    int64_t lastSend = 0;
    uint32_t measuredRtt = 0;

    // The player.
    std::vector<int64_t> padChanges;
    size_t padChange = 0;
    uint32_t PadAt(int64_t at)
    {
        while (padChange < padChanges.size() && padChanges[padChange] <= at) ++padChange;
        return (uint32_t)padChange * 2654435761u | 1u; // a different value after every change
    }

    std::mt19937_64 random;
    double Uniform(double low, double high)
    {
        return low + (high - low) * std::uniform_real_distribution<double>(0.0, 1.0)(random);
    }
    int64_t Cost(double ms)
    {
        double scale = Uniform(0.85, 1.15);
        if (Uniform(0.0, 1.0) < 0.01) scale = Uniform(1.5, 2.5);
        return Ticks(ms * scale);
    }

    // Measurements.
    int64_t decidedAt = 0;
    int64_t previousStart = -1;
    std::vector<int64_t> frameStarts;
    Tally start, steady;
    Tally& Bucket() { return frame < kStartFrames ? start : steady; }

    bool Confirmed(int32_t f) const { return f >= 0 && confirmedFrame[f % kRing] == f; }
};

static bool QueryPerformanceCounter(LARGE_INTEGER* value)
{
    value->QuadPart = g_cur->Qpc(g_cur->now);
    return true;
}
static uint64_t GetTickCount64() { return (uint64_t)(g_cur->Qpc(g_cur->now) / (kQpcHz / 1000)); }
static uintptr_t _addr(uintptr_t) { return (uintptr_t)&g_cur->mainPointer; }
static uint32_t Netplay_GetAverageRTT() { return g_cur->measuredRtt; }

// frame_pacing.cpp: with `spin` the wait ends on the tick. Without it the wait
// is the timer sleep alone, which wakes a little after its time, and once in a
// while a millisecond or two after.
static void FramePacing_WaitUntil(int64_t targetQpc, bool spin)
{
    Peer& peer = *g_cur;
    int64_t target = peer.FromQpc(targetQpc);
    if (target <= peer.now) return;
    if (!spin) {
        const bool lateWake = peer.Uniform(0.0, 1.0) < 0.01;
        target += Ticks(lateWake ? peer.Uniform(0.5, 2.0) : peer.Uniform(0.0, 0.5));
    }
    peer.now = target;
}

// sMain::move in fixed frame timing: the real counter takes the time since the
// last call, scaled by the frame rate; the game sleeps a millisecond at a time
// while it is short of the ideal counter; the ideal counter then moves on one
// frame, and a real counter still past it is cut back to it (more than a frame
// late: the rest is dropped).
static void NativeMainMove(Peer& peer)
{
    const float fps = peer.Main<float>(0x50);
    auto advance = [&] {
        const int64_t qpc = peer.Qpc(peer.now);
        peer.Main<int64_t>(0x60) += (int64_t)((double)(qpc - peer.Main<int64_t>(0x70)) * fps);
        peer.Main<int64_t>(0x70) = qpc;
    };
    advance();
    while (peer.Main<int64_t>(0x60) < peer.Main<int64_t>(0x68)) {
        peer.now += Ticks(peer.Uniform(1.0, 2.0)); // Sleep(1)
        advance();
    }
    peer.Main<int64_t>(0x68) += kQpcHz;
    if (peer.Main<int64_t>(0x60) > peer.Main<int64_t>(0x68))
        peer.Main<int64_t>(0x60) = peer.Main<int64_t>(0x68);
}

// ---------------------------------------------------------------------------
// The two games and the connection between them.
// ---------------------------------------------------------------------------
enum class Step { FrameBegin, Decide, AfterResim, Paced, LateResolve, PadRead, PreRender, FrameEnd, Arrive, Resend };

struct Event {
    int64_t at;
    uint64_t order;
    Step step;
    int peer;
    size_t packet;
    bool operator>(const Event& other) const
    {
        return at != other.at ? at > other.at : order > other.order;
    }
};

struct Simulation {
    Config config;
    Peer peers[2];
    std::priority_queue<Event, std::vector<Event>, std::greater<Event>> events;
    std::vector<Inbound> packets;
    uint64_t order = 0;
    int64_t end = 0;
    std::mt19937_64 network;
    double startOffsetMs = 0;

    double NetUniform() { return std::uniform_real_distribution<double>(0.0, 1.0)(network); }
    void Schedule(int64_t at, Step step, int peer, size_t packet = 0)
    {
        events.push({at, order++, step, peer, packet});
    }

    // One trip from `from` to the other peer, without the Steam bridge.
    int64_t Trip(int from)
    {
        const double sign = from == 0 ? 1.0 : -1.0;
        double ms = config.latencyMs + sign * config.asymmetryMs;
        if (ms < 0.1) ms = 0.1;
        if (config.jitterMs > 0.0) {
            double extra = -std::log(1.0 - NetUniform()) * config.jitterMs;
            if (extra > config.jitterMs * 10.0) extra = config.jitterMs * 10.0;
            ms += extra;
        }
        return Ticks(ms);
    }

    // The service thread sends what the game put in the mailbox: woken at
    // once, it stamps the packet with the game's frame clock (netplay.cpp)
    // and sends it. Through Steam the packet then waits for the bridge thread,
    // and at the other end for that side's bridge thread to look.
    void Transmit(Peer& peer, InputPacket packet, int64_t at)
    {
        int64_t sent = at + Ticks(0.05 + 0.1 * NetUniform());
        peer.lastPacket = packet;
        peer.hasPacket = true;
        peer.lastSend = at;
        Schedule(at + Ticks(16.0), Step::Resend, peer.id);
        if (peer.clockFrame >= 0) {
            int64_t phase = (peer.Qpc(sent) - peer.clockStartQpc) * 60 * INPUT_CLOCK_PHASE_ONE / kQpcHz;
            if (phase < 0) phase = 0;
            if (phase > INPUT_CLOCK_PHASE_ONE) phase = INPUT_CLOCK_PHASE_ONE;
            packet.flags = INPUT_FLAG_REAL | INPUT_FLAG_CLOCK |
                ((uint32_t)phase << INPUT_CLOCK_PHASE_SHIFT) |
                ((uint32_t)peer.clockFrame << INPUT_CLOCK_FRAME_SHIFT);
        }
        if (config.steam)
            sent += Ticks(config.bridgeWake ? 0.05 + 0.1 * NetUniform() : 2.0 * NetUniform());
        const bool lost = NetUniform() * 100.0 < config.lossPercent;
        int64_t arrival = sent + Trip(peer.id);
        arrival += Ticks(config.steam ? 1.5 * NetUniform() : 0.05 + 0.1 * NetUniform());
        if (lost) return;
        Peer& other = peers[1 - peer.id];
        packets.push_back({packet, other.Qpc(arrival)});
        Schedule(arrival, Step::Arrive, other.id, packets.size() - 1);
    }

    // PublishFrameInput: the captured input is scheduled `delay` frames on,
    // and the newest sixteen frames go out.
    void Publish(Peer& peer)
    {
        const int32_t target = peer.frame + peer.delay;
        if (peer.scheduledFrame[target % kRing] != target) {
            peer.scheduledFrame[target % kRing] = target;
            peer.scheduled[target % kRing] = peer.localPending;
        }
        InputPacket packet{};
        packet.start_frame = (uint32_t)(target - kHistory + 1);
        for (int i = 0; i < kHistory; ++i) {
            const int32_t f = target - kHistory + 1 + i;
            packet.inputs[i] = f >= 0 && peer.scheduledFrame[f % kRing] == f ? peer.scheduled[f % kRing] : 0;
        }
        packet.frame_advantage = (int32_t)(*peer.code.localLead * 256.0f);
        packet.flags = INPUT_FLAG_REAL;
        Transmit(peer, packet, peer.now);
    }

    // DrainAndProcessPackets, and the drain inside Controller_ResolveRemoteInput
    // (which takes no time-sync sample).
    void Drain(Peer& peer, bool sample)
    {
        while (!peer.inbound.empty()) {
            const Inbound in = peer.inbound.front();
            peer.inbound.pop_front();
            if (sample) peer.code.sampleTimeSync(in.packet, in.arrivalQpc);
            for (int i = 0; i < kHistory; ++i) {
                const int32_t f = (int32_t)in.packet.start_frame + i;
                if (f < 0) continue;
                if (!peer.Confirmed(f) || f > peer.frame) {
                    peer.received[f % kRing] = in.packet.inputs[i];
                    peer.confirmedFrame[f % kRing] = f;
                }
                if (f > peer.lastRemoteFrame) {
                    peer.lastRemoteFrame = f;
                    peer.lastRemoteInput = in.packet.inputs[i];
                }
            }
        }
    }

    // PredictRemoteInput: what they last sent.
    uint32_t Predict(const Peer& peer, int32_t frame)
    {
        for (int32_t f = frame - 1; f >= 0 && f >= frame - 250; --f)
            if (peer.Confirmed(f)) return peer.received[f % kRing];
        return peer.lastRemoteInput;
    }
    void Resolve(Peer& peer, int32_t frame)
    {
        peer.used[frame % kRing] = peer.Confirmed(frame) ? peer.received[frame % kRing] : Predict(peer, frame);
    }

    // The earliest frame played on a guess that the opponent's input has
    // since disproved, or -1.
    int32_t Conflict(const Peer& peer)
    {
        for (int32_t f = std::max(0, peer.frame - kNetplayRollbackFrames); f < peer.frame; ++f)
            if (peer.Confirmed(f) && peer.received[f % kRing] != peer.used[f % kRing]) return f;
        return -1;
    }

    // Rollback_ReSimulate from `conflict` to the current frame.
    void Correct(Peer& peer, int32_t conflict)
    {
        const int32_t depth = peer.frame - conflict;
        Tally& tally = peer.Bucket();
        ++tally.rollbacks;
        tally.resimulated += depth;
        tally.deepest = std::max<uint64_t>(tally.deepest, depth);
        for (int32_t f = conflict; f < peer.frame; ++f) Resolve(peer, f);
        peer.now += peer.Cost(peer.config->costs.restore);
        for (int32_t i = 0; i < depth; ++i) peer.now += peer.Cost(peer.config->costs.resimFrame);
    }

    // Controller_OnFrameStart.
    void Decide(Peer& peer)
    {
        const int32_t budget = kNetplayRollbackFrames;
        if (!peer.waiting) {
            *peer.code.netFrameCount = peer.frame;
            *peer.code.qpcFrequency = kQpcHz;
            *peer.code.frameStartQpc = peer.Qpc(peer.now);
            peer.clockFrame = peer.frame;
            peer.clockStartQpc = peer.Qpc(peer.now);
            peer.localPending = 0;
            peer.capturePublished = false;
        }
        Drain(peer, true);
        // The prediction budget: no further than `budget` frames past the
        // opponent's input.
        if (peer.frame > budget && !peer.Confirmed(peer.frame - budget)) {
            if (!peer.waiting) {
                peer.waiting = true;
                peer.waitStart = peer.now;
                ++peer.Bucket().waits;
            }
            return; // until a packet arrives
        }
        if (peer.waiting) {
            peer.waiting = false;
            peer.Bucket().waitMs += Ms(peer.now - peer.waitStart);
        }
        peer.decidedAt = peer.now;

        const int32_t conflict = Conflict(peer);
        Resolve(peer, peer.frame);
        peer.code.updateTimeSync();
        if (conflict >= 0) {
            Correct(peer, conflict);
            Schedule(peer.now, Step::AfterResim, peer.id);
        } else {
            peer.now += peer.Cost(peer.config->costs.decision);
            Schedule(peer.now, Step::Paced, peer.id);
        }
    }

    void Run(Step step, Peer& peer)
    {
        g_cur = &peer;
        const Costs& costs = config.costs;
        switch (step) {
        case Step::FrameBegin:
            if (config.decisionWait) peer.code.waitForDecision();
            Schedule(peer.now, Step::Decide, peer.id);
            break;
        case Step::Decide:
            Decide(peer);
            break;
        case Step::AfterResim:
            // hkMvc3MainMove after a correction: the frame's input is resolved
            // again (with what came during the correction), then the snapshot.
            if (!peer.Confirmed(peer.frame)) Drain(peer, false);
            Resolve(peer, peer.frame);
            peer.now += peer.Cost(costs.decision);
            Schedule(peer.now, Step::Paced, peer.id);
            break;
        case Step::Paced: {
            // hkMainMove: the wait for the frame's deadline, then the native move.
            peer.code.waitForDeadline(peer.mainPointer);
            const int64_t toGo = peer.Main<int64_t>(0x68) - peer.Main<int64_t>(0x60);
            const bool paced = toGo > 0;
            const int64_t deadline = peer.FromQpc(
                peer.Main<int64_t>(0x70) + (int64_t)((double)toGo / peer.Main<float>(0x50)));
            NativeMainMove(peer);
            Tally& tally = peer.Bucket();
            ++tally.frames;
            tally.leadMs += Ms(peer.now - peer.decidedAt);
            if (paced && peer.now - deadline > Ticks(0.5)) {
                ++tally.late;
                tally.lateMs += Ms(peer.now - deadline);
            }
            if (peer.previousStart >= 0) {
                tally.intervalErrorMs += std::fabs(Ms(peer.now - peer.previousStart) - 1000.0 / 60.0);
                ++tally.intervals;
            }
            peer.previousStart = peer.now;
            peer.frameStarts.push_back(peer.now);
            Schedule(peer.now, config.lateResolve || config.lateCorrect ? Step::LateResolve : Step::PadRead,
                     peer.id);
            break;
        }
        case Step::LateResolve:
            // Controller_ResolveInputAtFrameStart: the frame's own input looked
            // for once more. Corrections of earlier frames stay where they were.
            if (config.lateCorrect) {
                // Every packet is taken, and what they say of earlier frames
                // is corrected now, then the frame's snapshot is taken again.
                // All of it is after the frame's start.
                Drain(peer, true);
                const int32_t conflict = Conflict(peer);
                Resolve(peer, peer.frame);
                if (conflict >= 0) {
                    const int64_t began = peer.now;
                    Correct(peer, conflict);
                    if (!peer.Confirmed(peer.frame)) Drain(peer, false);
                    Resolve(peer, peer.frame);
                    peer.now += peer.Cost(costs.decision);
                    Tally& tally = peer.Bucket();
                    const double took = Ms(peer.now - began);
                    ++tally.lateCorrections;
                    tally.lateCorrectMs += took;
                    tally.lateCorrectMaxMs = std::max(tally.lateCorrectMaxMs, took);
                }
            } else if (!peer.Confirmed(peer.frame)) {
                Drain(peer, true);
                Resolve(peer, peer.frame);
            }
            Schedule(peer.now, Step::PadRead, peer.id);
            break;
        case Step::PadRead:
            peer.now += peer.Cost(costs.padRead);
            peer.localPending = peer.PadAt(peer.now);
            // PublishInputAtCapture; not in the neutral frames a game starts on.
            if (config.sendAtPadRead && peer.frame > peer.delay + kNetplayRollbackFrames) {
                Publish(peer);
                peer.capturePublished = true;
            }
            peer.now += peer.Cost(costs.simulate);
            if (config.hitchEverySeconds > 0.0 &&
                peer.Uniform(0.0, 1.0) < 1.0 / (config.hitchEverySeconds * 60.0))
                peer.now += Ticks(config.hitchMs);
            Schedule(peer.now, Step::PreRender, peer.id);
            break;
        case Step::PreRender:
            if (!peer.capturePublished) Publish(peer); // Controller_PublishInputBeforeRender
            Schedule(peer.now + peer.Cost(costs.render), Step::FrameEnd, peer.id);
            break;
        case Step::FrameEnd:
            Publish(peer); // Controller_OnFrameEnd
            ++peer.frame;
            if (peer.now < end) Schedule(peer.now, Step::FrameBegin, peer.id);
            break;
        case Step::Arrive:
        case Step::Resend:
            break; // Play
        }
    }

    // The barrier before the game. Each side is ready at its own moment,
    // releases once it has seen the other ready, and starts once it has both
    // releases; with `startTogether`, not before StartMomentReached says so.
    void Start(std::mt19937_64& random)
    {
        auto uniform = [&](double low, double high) {
            return low + (high - low) * std::uniform_real_distribution<double>(0.0, 1.0)(random);
        };
        int64_t ready[2] = {Ticks(1000.0), Ticks(1000.0 + uniform(30.0, 400.0))};
        if (uniform(0.0, 1.0) < 0.5) std::swap(ready[0], ready[1]);
        int64_t release[2], remoteRelease[2], start[2];
        for (int i = 0; i < 2; ++i)
            release[i] = std::max(ready[i], ready[1 - i] + Trip(1 - i));
        for (int i = 0; i < 2; ++i)
            remoteRelease[i] = release[1 - i] + Trip(1 - i);
        for (int i = 0; i < 2; ++i) {
            Peer& peer = peers[i];
            g_cur = &peer;
            peer.now = std::max(release[i], remoteRelease[i]);
            if (config.startTogether) {
                *peer.code.localReleaseQpc = peer.Qpc(release[i]);
                while (!peer.code.startMomentReached()) peer.now += Ticks(0.25);
            }
            start[i] = peer.now;
            // No paced frame has run since the load: the first one starts at once.
            peer.Main<float>(0x50) = 60.0f;
            peer.Main<uint8_t>(0x58) = 1;
            peer.Main<int64_t>(0x70) = peer.Qpc(peer.now) - kQpcHz;
            Schedule(peer.now, Step::FrameBegin, i);
        }
        startOffsetMs = std::fabs(Ms(start[0] - start[1]));
        end = std::max(start[0], start[1]) + Ticks(config.seconds * 1000.0);
    }

    explicit Simulation(const Config& settings, int seed) : config(settings)
    {
        std::mt19937_64 random(seed * 7919u + 17u);
        network.seed(seed * 104729u + 5u);
        const double roundTrip = 2.0 * (config.latencyMs + config.jitterMs) + (config.steam ? 2.0 : 0.4);
        int delay = config.delay;
        if (delay < 0) delay = GetAutomaticNetplaySettings((enet_uint32)std::lround(roundTrip)).delay;
        const PeerCode code[2] = {PeerCodeA::Code(), PeerCodeB::Code()};
        for (int i = 0; i < 2; ++i) {
            Peer& peer = peers[i];
            peer.id = i;
            peer.code = code[i];
            peer.config = &config;
            peer.delay = delay;
            peer.mainPointer = (uint64_t)peer.main;
            peer.qpcBase = (i + 1) * 3'600'000'000ll + (int64_t)(random() % 1'000'000);
            peer.qpcRate = i == 0 ? 1.0 : 1.0 + config.driftPpm * 1e-6;
            peer.random.seed(random());
            std::fill(std::begin(peer.confirmedFrame), std::end(peer.confirmedFrame), -1);
            std::fill(std::begin(peer.scheduledFrame), std::end(peer.scheduledFrame), -1);
            std::uniform_real_distribution<double> rttError(-config.rttErrorMs, config.rttErrorMs);
            peer.measuredRtt = (uint32_t)std::max(0.0, std::round(roundTrip + rttError(random)));
            // The player: the time to the next change is exponential.
            std::mt19937_64 hands(seed * 31337u + i);
            const double meanMs = 1000.0 / 60.0 / config.changesPerFrame;
            for (double at = 0.0; at < (config.seconds + 5.0) * 1000.0;) {
                at += -std::log(1.0 - std::uniform_real_distribution<double>(0.0, 1.0)(hands)) * meanMs;
                peer.padChanges.push_back(Ticks(at));
            }
        }
        Start(random);
    }

    void Play()
    {
        while (!events.empty()) {
            const Event event = events.top();
            events.pop();
            Peer& peer = peers[event.peer];
            if (event.step == Step::Resend) {
                // INPUT_RESEND_INTERVAL_MS: the newest packet again when nothing
                // has gone out for 16 ms (a game held up for input).
                if (event.at < end + Ticks(1000.0) && peer.hasPacket &&
                    event.at - peer.lastSend >= Ticks(16.0))
                    Transmit(peer, peer.lastPacket, event.at);
                continue;
            }
            if (event.step == Step::Arrive) {
                g_cur = &peer;
                peer.inbound.push_back(packets[event.packet]);
                if (peer.waiting) {
                    if (peer.now < event.at) peer.now = event.at;
                    Decide(peer);
                }
                continue;
            }
            assert(event.at >= peer.now);
            peer.now = event.at;
            Run(event.step, peer);
        }
        // How far apart the two games were, frame for frame.
        const size_t frames = std::min(peers[0].frameStarts.size(), peers[1].frameStarts.size());
        for (size_t f = 0; f < frames; ++f) {
            Tally& tally = f < (size_t)kStartFrames ? peers[0].start : peers[0].steady;
            tally.offsetMs += std::fabs(Ms(peers[0].frameStarts[f] - peers[1].frameStarts[f]));
            ++tally.offsetFrames;
        }
        for (Peer& peer : peers) {
            g_cur = &peer;
            peer.steady.marginMs = peer.code.decisionMarginMs();
        }
    }
};

// ---------------------------------------------------------------------------
static void Print(const char* name, const Tally& tally, const char* tail)
{
    std::printf("\"%s\": {\"frames\": %llu, \"rollbacks\": %llu, \"resimulated\": %llu, "
                "\"deepest\": %llu, \"waits\": %llu, \"wait_ms\": %.3f, \"late\": %llu, "
                "\"late_ms\": %.3f, \"lead_ms\": %.3f, \"margin_ms\": %.3f, \"peers\": 2, "
                "\"offset_ms\": %.3f, \"offset_frames\": %llu, \"interval_error_ms\": %.3f, "
                "\"intervals\": %llu, \"late_corrections\": %llu, \"late_correct_ms\": %.3f, "
                "\"late_correct_max_ms\": %.3f}%s",
                name, (unsigned long long)tally.frames, (unsigned long long)tally.rollbacks,
                (unsigned long long)tally.resimulated, (unsigned long long)tally.deepest,
                (unsigned long long)tally.waits, tally.waitMs, (unsigned long long)tally.late,
                tally.lateMs, tally.leadMs, tally.marginMs, tally.offsetMs,
                (unsigned long long)tally.offsetFrames, tally.intervalErrorMs,
                (unsigned long long)tally.intervals, (unsigned long long)tally.lateCorrections,
                tally.lateCorrectMs, tally.lateCorrectMaxMs, tail);
}

int main(int argc, char** argv)
{
    Config config;
    for (int i = 1; i < argc; ++i) {
        const char* equals = std::strchr(argv[i], '=');
        if (!equals) { std::fprintf(stderr, "expected name=value: %s\n", argv[i]); return 2; }
        const std::string name(argv[i], equals - argv[i]);
        const double value = std::atof(equals + 1);
        if (name == "decision_wait") config.decisionWait = value != 0;
        else if (name == "send_at_pad_read") config.sendAtPadRead = value != 0;
        else if (name == "start_together") config.startTogether = value != 0;
        else if (name == "bridge_wake") config.bridgeWake = value != 0;
        else if (name == "late_resolve") config.lateResolve = value != 0;
        else if (name == "late_correct") config.lateCorrect = value != 0;
        else if (name == "latency") config.latencyMs = value;
        else if (name == "jitter") config.jitterMs = value;
        else if (name == "asymmetry") config.asymmetryMs = value;
        else if (name == "loss") config.lossPercent = value;
        else if (name == "steam") config.steam = value != 0;
        else if (name == "delay") config.delay = (int)value;
        else if (name == "changes") config.changesPerFrame = value;
        else if (name == "seconds") config.seconds = value;
        else if (name == "drift") config.driftPpm = value;
        else if (name == "hitch_every") config.hitchEverySeconds = value;
        else if (name == "hitch_ms") config.hitchMs = value;
        else if (name == "rtt_error") config.rttErrorMs = value;
        else if (name == "seed") config.seed = (int)value;
        else if (name == "cost_decision") config.costs.decision = value;
        else if (name == "cost_restore") config.costs.restore = value;
        else if (name == "cost_resim_frame") config.costs.resimFrame = value;
        else if (name == "cost_pad_read") config.costs.padRead = value;
        else if (name == "cost_simulate") config.costs.simulate = value;
        else if (name == "cost_render") config.costs.render = value;
        else { std::fprintf(stderr, "unknown setting: %s\n", name.c_str()); return 2; }
    }

    Simulation simulation(config, config.seed);
    simulation.Play();
    Tally start, steady;
    for (Peer& peer : simulation.peers) {
        start.Add(peer.start);
        steady.Add(peer.steady);
    }
    Tally all = start;
    all.Add(steady);
    std::printf("{\"delay\": %d, \"start_offset_ms\": %.3f, ", simulation.peers[0].delay,
                simulation.startOffsetMs);
    Print("first_5s", start, ", ");
    Print("after_5s", steady, ", ");
    Print("all", all, "}\n");
    return 0;
}
