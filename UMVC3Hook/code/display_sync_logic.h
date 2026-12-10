#pragma once
// Which display refresh each presented frame appears on, and keeping presents
// away from the moment the display picks its frame.
//
// With VSync off the game presents on its own 60 fps clock, which is not the
// display's: the two drift. A frame is shown at the first refresh whose
// pick-up point (the "latch") comes after the present, and the latch moves by
// a fraction of a millisecond from refresh to refresh. While presents land
// near it, some frames make the refresh and some do not, in no order: a frame
// shown twice, the next not at all, for as long as the drift takes to carry
// the presents past (seconds on a 59.94 Hz display, far longer on one close
// to 60.00). That is the stutter a frame counter does not show.
//
// The D3D9Ex flip swapchain reports, for the last frame displayed, which
// refresh it appeared on and when a refresh was (D3DPRESENTSTATS). From a
// frame's present time that gives its lead: how long before its refresh it
// was presented. Leads say where the latch is:
//  - a frame shown with lead x was in time at x: the latch is no more than x
//    before the refresh;
//  - the same frame missed the refresh before, at x less one refresh period:
//    the latch is more than that before the refresh.
// So the least lead seen is an upper bound and the greatest, less a period, a
// lower one. Between the two is where a present cannot be relied on: either
// nothing has been presented there yet, or (the bounds having crossed) both
// outcomes were seen there.
//
// A present that would fall in that stretch is held until its end, where it
// is certain to wait for the next refresh. The drift then costs one frame
// shown twice, or one skipped, each time it carries the presents across, which
// is what the difference in rates costs in any case. The held frames are shown
// up to the width of the stretch later than they would be (3 ms at most).
//
// Pure logic: no Windows, so tools/test_display_sync.py can run it against a
// simulated display. Times are performance counter ticks; durations are ms.

#include <cmath>
#include <cstdint>

namespace DisplaySyncLogic {

struct Stats {
    uint32_t presentCount;   // id of the last present displayed
    uint32_t presentRefresh; // the refresh it appeared on
    uint32_t syncRefresh;    // a refresh...
    int64_t syncQpc;         // ...and when it was
};

constexpr double kGameFrameMs = 1000.0 / 60.0;
// A present nearer the latch than this, either side, is not relied on once
// both outcomes have been seen there.
constexpr double kMarginMs = 0.4;
// While nothing contradicts the bounds, the stretch ends this far short of
// the least lead seen: a frame presented right there is known to be in time.
constexpr double kKnownGoodMs = 0.25;
// The start of the stretch moves this much earlier once a frame has been held
// there, and back when the presents have left: a present wavering about the
// edge would otherwise be held on some frames and not on others, which is the
// stutter over again.
constexpr double kHysteresisMs = 0.75;
// The stretch is avoided only while it is no wider than this (and than 0.4
// of a refresh): it is how much later a held frame is shown.
constexpr double kWidestMs = 3.0;
// A frame shown this much later than any latch position explains was held up
// by something else (the compositor, a stall) and says nothing about the latch.
constexpr double kStallMs = 3.0;
// The refresh times reported are trusted while one differs from the last by
// less than this on average, after allowing for the period.
constexpr double kClockNoiseMs = 0.3;
// Crossed bounds come back together by this much a second each, so a wrong
// sample is forgotten in time; real jitter is found again by the frame it
// moves. One sample moves a bound past the other by no more than kStepMs, so
// that it takes several to widen the stretch much.
constexpr double kForgetMsPerSecond = 0.0005;
constexpr double kStepMs = 0.5;

struct Counters {
    uint32_t shown = 0;       // frames seen displayed
    uint32_t dropped = 0;     // presents never displayed
    uint32_t unseen = 0;      // presents passed over between two looks: shown or not, unknown
    uint32_t refreshes[6] = {}; // frames that stayed up for 0..4 and 5 or more refreshes
    uint32_t uneven = 0;      // frames off the display's repeating pattern (see Pattern)
    uint32_t patterned = 0;   // frames that could be checked against it
    uint32_t held = 0;        // presents held past the latch
    double heldMs = 0.0, heldMostMs = 0.0;
    uint32_t notHeld = 0;     // would have been, but the frame had no time left
    uint32_t stalls = 0;      // shown later than the latch explains
    uint32_t odd = 0;         // statistics that made no sense (lead out of range)
    uint32_t relearned = 0;   // the latch position was thrown away and learnt again
};

class Tracker {
public:
    explicit Tracker(double ticksPerMs = 10000.0) : tpm(ticksPerMs) {}

    // Statistics start again (a reset, a mode change): the refresh clock and
    // the latch are learnt anew. The counters are kept.
    void Reset()
    {
        const Counters kept = counters;
        const double ticks = tpm;
        *this = Tracker(ticks);
        counters = kept;
    }

    // A present was made at `qpc` and given `id`.
    void Submitted(uint32_t id, int64_t qpc)
    {
        Submit& slot = submits[id % kSubmits];
        slot = {id, qpc, true};
    }

    // The statistics as they are at `now`, after a present.
    void Read(const Stats& s, int64_t now)
    {
        if (!s.syncQpc) return;
        // The counts started again, or the clock went back.
        if (havePrev && (s.syncRefresh < prev.syncRefresh ||
                         (s.syncRefresh > prev.syncRefresh && s.syncQpc <= prev.syncQpc) ||
                         static_cast<int32_t>(s.presentCount - prev.presentCount) < 0 ||
                         s.syncRefresh - prev.syncRefresh > 100000)) {
            Reset();
        }
        UpdateClock(s);
        UpdateOutcome(s, now);
        prev = s;
        havePrev = true;
    }

    // A present is about to be made at `at`. Returns when to make it: `at`,
    // or the end of the stretch about the latch when `at` is inside it. Never
    // later than `limit`: a frame without that much time is presented at once.
    int64_t Guard(int64_t at, int64_t limit)
    {
        // Each frame of the display's pattern meets the refresh at its own
        // point (five of them at 144 Hz, 1.4 ms apart) and drifts from there,
        // so each keeps its own side of the edge.
        int frames, refreshes;
        Pattern(&frames, &refreshes);
        bool& widened = widenedFor[frames ? guarded++ % static_cast<uint32_t>(frames) : 0];
        double lo, hi;
        if (!Band(&lo, &hi) || !havePrev) return at;
        if (at - prev.syncQpc > static_cast<int64_t>(500.0 * tpm) || at < prev.syncQpc) return at;
        // Before refresh n the stretch runs from (refresh - hi) to (refresh - lo).
        const double firstEnd = static_cast<double>(prev.syncQpc) - lo * tpm;
        const double cycles = std::floor((static_cast<double>(at) - firstEnd) / period) + 1.0;
        const double end = firstEnd + cycles * period; // the first end after `at`
        const double begin = end - (hi - lo) * tpm;
        const double hysteresis = kHysteresisMs * tpm;
        const double edge = begin - (widened ? hysteresis : 0.0);
        const double t = static_cast<double>(at);
        if (t < edge) {
            if (t >= begin - 2.0 * hysteresis && t < begin - hysteresis) widened = false;
            return at;
        }
        const int64_t target = static_cast<int64_t>(std::ceil(end));
        if (target > limit) {
            ++counters.notHeld;
            return at;
        }
        if (t < begin + hysteresis) widened = true;
        const double ms = static_cast<double>(target - at) / tpm;
        ++counters.held;
        counters.heldMs += ms;
        if (ms > counters.heldMostMs) counters.heldMostMs = ms;
        return target;
    }

    // --- What is known ---------------------------------------------------------------
    bool ClockValid() const { return periodSamples >= 2 && noiseMs < kClockNoiseMs; }
    double PeriodMs() const { return periodSamples ? period / tpm : 0.0; }
    double RefreshHz() const { return periodSamples ? 1000.0 * tpm / period : 0.0; }
    double ClockNoiseMs() const { return noiseMs; }
    // The bounds on the latch: it is more than `after` ms before a refresh
    // and no more than `before`. False before any frame has been seen shown.
    bool Bounds(double* after, double* before, bool* bothSeen) const
    {
        if (!haveLead) return false;
        *after = maxLead - PeriodMs();
        *before = minLead;
        *bothSeen = crossed;
        return true;
    }
    // The stretch of leads that is avoided. False while there is none: not
    // learnt yet, too wide to avoid, or nothing in doubt.
    bool Band(double* lo, double* hi) const
    {
        double low, high;
        if (!Doubt(&low, &high) || high - low > Widest()) return false;
        *lo = low;
        *hi = high;
        return true;
    }
    // The same before the width limit: what is in doubt at all.
    bool Doubt(double* lo, double* hi) const
    {
        if (!haveLead || !ClockValid()) return false;
        const double least = minLead, most = maxLead - PeriodMs();
        if (!crossed && least - most > 2.0 * kMarginMs) {
            // Nothing presented between the two yet.
            *lo = most;
            *hi = least - kKnownGoodMs;
        } else {
            // The latch is found (the bounds have met), or both outcomes
            // were seen between them: the margin either side.
            const double middle = (least + most) / 2.0;
            const double half = (crossed ? (most - least) / 2.0 : 0.0) + kMarginMs;
            *lo = middle - half;
            *hi = middle + half;
        }
        return *hi > *lo;
    }
    // Game frames and display refreshes in the pattern a 60 fps game makes on
    // this display: 1 and 1 at 60 Hz, 1 and 2 at 120, 5 and 12 at 144. Zero
    // frames when the rate fits none of up to six frames.
    void Pattern(int* frames, int* refreshes) const
    {
        *frames = *refreshes = 0;
        if (!periodSamples) return;
        const double ratio = kGameFrameMs / PeriodMs();
        for (int p = 1; p <= 6; ++p) {
            const double q = std::round(ratio * p);
            if (q >= 1.0 && std::fabs(ratio * p - q) < 0.03) {
                *frames = p;
                *refreshes = static_cast<int>(q);
                return;
            }
        }
    }

    Counters counters;

private:
    double Widest() const
    {
        const double part = 0.4 * PeriodMs();
        return part < kWidestMs ? part : kWidestMs;
    }

    void ForgetLatch()
    {
        haveLead = false;
        crossed = false;
        for (bool& widened : widenedFor) widened = false;
        wideMs = 0.0;
        stallScore = 0.0;
    }

    void UpdateClock(const Stats& s)
    {
        if (!haveBase) {
            base = s;
            haveBase = true;
            return;
        }
        const uint32_t refreshes = s.syncRefresh - base.syncRefresh;
        if (refreshes >= 30) {
            const double measured = static_cast<double>(s.syncQpc - base.syncQpc) / refreshes;
            base = s;
            if (measured > 1.0 * tpm && measured < 50.0 * tpm) {
                if (!periodSamples) {
                    period = measured;
                } else if (std::fabs(measured - period) > 0.02 * period) {
                    // Another refresh rate: everything learnt was for the old one.
                    period = measured;
                    periodSamples = 0;
                    noiseMs = 0.0;
                    ForgetLatch();
                } else {
                    period += (measured - period) * 0.25;
                }
                ++periodSamples;
            }
        }
        if (!periodSamples || !havePrev) return;
        const uint32_t step = s.syncRefresh - prev.syncRefresh;
        if (!step || step > 30) return;
        const double off = (static_cast<double>(s.syncQpc - prev.syncQpc) - step * period) / tpm;
        noiseMs += (std::fabs(off) - noiseMs) * 0.05;
        // The bounds forget by the time that passed.
        const double seconds = step * period / tpm / 1000.0;
        if (crossed && maxLead - PeriodMs() > minLead) {
            const double by = kForgetMsPerSecond * seconds;
            const double gap = (maxLead - PeriodMs()) - minLead;
            const double each = by * 2.0 > gap ? gap / 2.0 : by;
            minLead += each;
            maxLead -= each;
        }
        // In doubt over more than can be avoided, for half a minute: learn again.
        double lo, hi;
        if (crossed && Doubt(&lo, &hi) && hi - lo > Widest()) {
            wideMs += seconds * 1000.0;
            if (wideMs > 30000.0) {
                ForgetLatch();
                ++counters.relearned;
            }
        } else {
            wideMs = 0.0;
        }
    }

    void UpdateOutcome(const Stats& s, int64_t now)
    {
        if (haveShown && s.presentCount == shownId) {
            // The same frame is still up. Which refreshes it has been seen
            // up for matters below; one that has only just happened may not
            // be in the statistics yet, so it is not counted.
            const bool settled = now - s.syncQpc >= static_cast<int64_t>(1.0 * tpm);
            const uint32_t seen = settled ? s.syncRefresh : s.syncRefresh - 1;
            if (static_cast<int32_t>(seen - stillUpAt) > 0) stillUpAt = seen;
            return;
        }
        const uint32_t id = s.presentCount;
        const bool follows = haveShown && id - shownId >= 1 && id - shownId <= 16;
        // Presents between the last frame seen and this one. The statistics
        // only ever name the last frame displayed, so one that was up between
        // two looks is passed over just as one never shown is. It was never
        // shown for certain only if the frame before it was seen still up on
        // every refresh until this one's.
        const uint32_t between = follows ? id - shownId - 1 : 0;
        const bool replaced = between &&
            static_cast<int32_t>(stillUpAt - (s.presentRefresh - 1)) >= 0;
        counters.shown += 1 + (replaced ? 0 : between);
        if (replaced) counters.dropped += between;
        else counters.unseen += between;
        if (follows && (!between || replaced)) {
            const uint32_t stayed = s.presentRefresh - shownRefresh;
            ++counters.refreshes[stayed < 5 ? stayed : 5];
        }
        // Against the frame one pattern earlier.
        int frames, refreshes;
        Pattern(&frames, &refreshes);
        if (frames) {
            const Shown& earlier = shownRing[(id - static_cast<uint32_t>(frames)) % kShown];
            if (earlier.valid && earlier.id == id - static_cast<uint32_t>(frames)) {
                ++counters.patterned;
                if (s.presentRefresh - earlier.refresh != static_cast<uint32_t>(refreshes))
                    ++counters.uneven;
            }
        }
        shownRing[id % kShown] = {id, s.presentRefresh, true};
        // A replaced present would have appeared on this refresh too: it
        // missed the one before just the same, and at about 60 Hz that is the
        // only sign of a miss there is (the frame after always arrives in
        // time to replace it).
        if (replaced)
            for (uint32_t missed = shownId + 1; missed != id; ++missed) Evidence(missed, s);
        Evidence(id, s);
        shownId = id;
        shownRefresh = stillUpAt = s.presentRefresh;
        haveShown = true;
    }

    // What present `id`, shown (or due) on the refresh in `s`, says about the latch.
    void Evidence(uint32_t id, const Stats& s)
    {
        const Submit& submit = submits[id % kSubmits];
        if (!submit.valid || submit.id != id || !ClockValid()) return;
        const double shownAt = static_cast<double>(s.syncQpc) +
            static_cast<double>(static_cast<int32_t>(s.presentRefresh - s.syncRefresh)) * period;
        const double lead = (shownAt - static_cast<double>(submit.qpc)) / tpm;
        const double periodMs = PeriodMs();
        if (lead < -1.0 || lead > 8.0 * periodMs + 50.0) {
            ++counters.odd;
            return;
        }
        if (!haveLead) {
            minLead = maxLead = lead;
            haveLead = true;
            return;
        }
        const double stall = 0.45 * periodMs < kStallMs ? 0.45 * periodMs : kStallMs;
        if (lead > minLead + periodMs + stall) {
            ++counters.stalls;
            // Mostly stalls means the least lead is wrong, not the frames.
            stallScore += 1.0;
            if (stallScore > 30.0) {
                ForgetLatch();
                ++counters.relearned;
            }
            return;
        }
        if (stallScore > 0.0) stallScore -= 0.05;
        // A bound moves freely up to the other one, and a step past it.
        const double most = maxLead - periodMs;
        if (lead < minLead) {
            const double floor = (most < minLead ? most : minLead) - kStepMs;
            minLead = lead > floor ? lead : floor;
        }
        if (lead - periodMs > most) {
            const double ceiling = (most > minLead ? most : minLead) + kStepMs;
            maxLead = (lead - periodMs < ceiling ? lead - periodMs : ceiling) + periodMs;
        }
        if (maxLead - periodMs >= minLead) crossed = true;
    }

    double tpm;

    static constexpr uint32_t kSubmits = 64;
    struct Submit { uint32_t id; int64_t qpc; bool valid; };
    Submit submits[kSubmits] = {};

    // The refresh clock.
    Stats prev = {}, base = {};
    bool havePrev = false, haveBase = false;
    double period = 0.0; // ticks
    int periodSamples = 0;
    double noiseMs = 0.0;

    // Frames displayed.
    static constexpr uint32_t kShown = 16;
    struct Shown { uint32_t id, refresh; bool valid; };
    Shown shownRing[kShown] = {};
    bool haveShown = false;
    uint32_t shownId = 0, shownRefresh = 0;
    uint32_t stillUpAt = 0; // the last refresh that frame was seen still up on

    // The latch.
    bool haveLead = false;
    double minLead = 0.0, maxLead = 0.0;
    double wideMs = 0.0, stallScore = 0.0;
    bool crossed = false; // both outcomes have been seen at one lead
    bool widenedFor[6] = {}; // per frame of the pattern: the stretch starts early (kHysteresisMs)
    uint32_t guarded = 0;    // presents asked about
};

} // namespace DisplaySyncLogic
