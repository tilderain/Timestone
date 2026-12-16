#pragma once

// Whether every press on a controller was shown to the game. No Windows in
// here: tools/test_input_drop.py runs it. See input_drop_check.h.
//
// A press is owed to the game from the sample it is first seen down in. It is
// paid by the first pad read that shows that button down. One that two reads
// have gone by without showing is a miss. Two reads, not one: a sample taken
// between the latch closing its window and this being told of the read
// belongs to the next window, and is shown by the next read.

#include <cstdint>

namespace InputDropLogic {

constexpr int kInputs = 18; // the 16 button bits, then the left and right trigger
constexpr uint32_t kLeftTrigger = 1u << 16, kRightTrigger = 1u << 17;

// The local mask may be resolved more than once in a tick. Compare every
// resolution, not just the last, to the record finalized at frame end.
struct TimelineRead {
    int32_t frame = -1;
    uint32_t any = 0, all = ~0u;
    void Observe(int32_t tick, uint32_t mask)
    {
        if (frame != tick) *this = TimelineRead{tick};
        any |= mask;
        all &= mask;
    }
    bool Matches(uint32_t expected) const { return any == expected && all == expected; }
};

// First advertised value wins, including when a delay decrease reuses a slot.
struct ScheduleAudit {
    struct Entry { int32_t frame = -1; uint32_t mask = 0; } entries[256];
    void Queue(int32_t target, uint32_t value)
    {
        Entry& e = entries[static_cast<uint32_t>(target) % 256];
        if (e.frame != target) e = {target, value};
    }
    const Entry* Find(int32_t frame) const
    {
        const Entry& e = entries[static_cast<uint32_t>(frame) % 256];
        return e.frame == frame ? &e : nullptr;
    }
};

enum class MissKind : uint8_t {
    NeverShown,   // up before, pressed, and no read showed it down
    SecondPress,  // shown held from before, let go and pressed again inside one read interval
    HeldUnshown,  // still held after two reads that did not show it
};

struct Miss {
    uint32_t input;      // one bit
    MissKind kind;
    double heldMs;       // -1 while still held
    double beforeReadMs; // from the press to the first read after it
    double readGapMs;    // between that read and the one before it
};

struct Counters {
    uint32_t presses, kept, missed, secondPresses;
    uint32_t edges, compressed, merged, abandoned;
    uint32_t releaseGaps[3]; // <=8, (8,16], >16 ms before a collapsed press
    // Taps only the latch showed, by how long they were held: <4, [4,8), >=8 ms.
    uint32_t keptHold[3];
    // ...and those that began within kBounceMs of the same input being let
    // go: a switch bouncing on release looks like this, and so does the game
    // being shown a press nobody made.
    uint32_t keptAfterRelease;
    // Releases: a button the game had been shown down, seen going up. Paid by
    // the first read that shows it up; one pressed again before that is not
    // counted here (the latch's merged holds are).
    uint32_t releases, releasesLate; // late: not by the first read after it
    uint32_t releaseWait[3];         // release to that read: <=8, (8,17], >17 ms
    double releaseWaitMs, releaseWaitMost;
    // Reads that showed an input down which was up at that very read and had
    // been shown down by the read before: a release the read held back.
    uint32_t heldPastRelease;
};
constexpr double kBounceMs = 30.0;

// Consecutive action-button samples, not inferred commands. Several buttons
// first seen together are one chord; there is no observed order within it.
struct ButtonSpacing {
    struct Group { double ms; uint32_t mask; };
    static constexpr uint32_t kXInputActions = 0xF300 | kLeftTrigger | kRightTrigger;
    uint32_t actions = kXInputActions; // a DirectInput pad: every button
    Group groups[8] = {}, previous{};
    unsigned count = 0, reads = 0, chords = 0, excluded = 0;
    unsigned spacing[4] = {}; // same read, next read, two apart, three or more
    struct Example { uint32_t first, second; double ms; unsigned apart; } example{};

    void Press(double ms, uint32_t first)
    {
        // Only the first press of each button can have a new edge. Presses
        // with one time are one chord (a DirectInput pad's come one by one).
        first &= actions;
        if (!first) return;
        if (count && groups[count - 1].ms == ms) groups[count - 1].mask |= first;
        else if (count < 8) groups[count++] = {ms, first};
    }

    void Read(uint32_t edges, uint32_t ambiguous)
    {
        example = {};
        if (previous.mask) ++reads;
        for (unsigned i = 0; i < count; ++i) {
            const Group next = groups[i];
            if ((next.mask & edges) != next.mask || (next.mask & ambiguous)) {
                ++excluded;
                previous = {};
                continue;
            }
            if (next.mask & (next.mask - 1)) ++chords;
            const double delta = next.ms - previous.ms;
            if (previous.mask && !(previous.mask & next.mask) && delta > 0 && delta <= 50) {
                ++spacing[reads < 3 ? reads : 3];
                if ((reads == 0 && delta >= 8) || (reads >= 2 && delta < 16))
                    example = {previous.mask, next.mask, delta, reads};
            }
            previous = next;
            reads = 0;
        }
        count = 0;
    }
};

class Tracker {
public:
    // A sample of the controller as it is, from the poller or a pad read.
    void Raw(double ms, uint32_t down)
    {
        directions_ |= 1u << (down & 15);
        const uint32_t pressed = down & ~down_, released = ~down & down_;
        spacing_.Press(ms, pressed & ~window_);
        for (int i = 0; i < kInputs; ++i) {
            const uint32_t bit = 1u << i;
            if (pressed & bit) {
                ++counters_.presses;
                if (window_ & bit) {
                    ++counters_.compressed;
                    NoteCollapse(bit, ms - released_[i]);
                } else if ((shown_ & bit) && (releasedMask_ & bit)) {
                    firstReleaseGap_[i] = ms - released_[i];
                    repressed_ |= bit;
                }
                window_ |= bit;
                releaseOwed_ &= ~bit; // down again before a read showed it up
                // A new press cannot pay for an older tap that already
                // went through an empty read. Keep the newer press pending.
                if ((owed_ & bit) && age_[i]) {
                    ++counters_.missed;
                    if (heldBefore_[i]) ++counters_.secondPresses;
                    owed_ &= ~bit;
                }
                if (!(owed_ & bit)) { // an unpaid press keeps its own start
                    owed_ |= bit;
                    start_[i] = ms;
                    end_[i] = -1.0;
                    age_[i] = 0;
                    sinceRelease_[i] = (everReleased_ & bit) ? ms - released_[i] : 1e12;
                }
            }
            if (released & bit) {
                releasedMask_ |= bit;
                everReleased_ |= bit;
                released_[i] = ms;
                if ((owed_ & bit) && end_[i] < 0.0) end_[i] = ms;
                if ((shown_ & bit) && !(releaseOwed_ & bit)) {
                    releaseOwed_ |= bit;
                    releaseStart_[i] = ms;
                    releaseAge_[i] = 0;
                }
            }
        }
        down_ = down;
    }

    // A pad read: the controller as it is, and what the game was shown.
    // Returns how many misses were written to `out`.
    int Read(double ms, uint32_t down, uint32_t shown, Miss* out, int limit,
             uint32_t discardedOpposite = 0)
    {
        Raw(ms, down);
        // A diagonal is a simultaneous pair, not just two individually seen bits.
        constexpr unsigned diagonals = (1u << 5) | (1u << 6) | (1u << 9) | (1u << 10);
        const unsigned currentDir = 1u << (shown & 15);
        missingDirs_ = directions_ & diagonals & ~currentDir & ~(1u << (shown_ & 15));
        newDirs_ = currentDir & diagonals & ~directions_;
        // Dash-block reports: a quick reversal can latch both directions and
        // lose right to ApplySOCD's left priority without any button going missing.
        // Bits 12..15 represent samples with L+R, regardless of vertical input.
        horizontalConflict_ = ((shown | discardedOpposite) & 0xC) == 0xC ? directions_ : 0;
        // Account for the intentionally superseded tap as a conflict, not a missing press.
        owed_ &= ~discardedOpposite;
        directions_ = 1u << (down & 15);
        counters_.edges += __builtin_popcount(shown & ~shown_);
        const uint32_t merged = window_ & shown & shown_;
        counters_.merged += __builtin_popcount(merged);
        for (uint32_t bits = merged & repressed_; bits; bits &= bits - 1) {
            const int i = __builtin_ctz(bits);
            NoteCollapse(1u << i, firstReleaseGap_[i]);
        }
        collapsedLast_ = collapsed_ | merged;
        spacing_.Read(shown & ~shown_, collapsedLast_);
        longestLast_ = longest_;
        ClearWindow();
        // Both sides of this are the read's own: no sample order comes into it.
        heldPastLast_ = shown & shown_ & ~down;
        counters_.heldPastRelease += __builtin_popcount(heldPastLast_);
        for (uint32_t bits = releaseOwed_; bits; bits &= bits - 1) {
            const int i = __builtin_ctz(bits);
            if (shown & (1u << i)) { ++releaseAge_[i]; continue; }
            releaseOwed_ &= ~(1u << i);
            const double wait = ms - releaseStart_[i];
            ++counters_.releases;
            if (releaseAge_[i]) ++counters_.releasesLate;
            ++counters_.releaseWait[wait <= 8 ? 0 : wait <= 17 ? 1 : 2];
            counters_.releaseWaitMs += wait;
            if (wait > counters_.releaseWaitMost) counters_.releaseWaitMost = wait;
        }
        int count = 0;
        const double gap = lastRead_ >= 0.0 ? ms - lastRead_ : 0.0;
        for (int i = 0; i < kInputs; ++i) {
            const uint32_t bit = 1u << i;
            if (!(owed_ & bit)) continue;
            if (shown & bit) {
                if (!(down & bit)) { // shown though let go: the latch kept it
                    ++counters_.kept;
                    const double held = end_[i] - start_[i];
                    ++counters_.keptHold[held < 4 ? 0 : held < 8 ? 1 : 2];
                    if (sinceRelease_[i] <= kBounceMs) ++counters_.keptAfterRelease;
                }
                owed_ &= ~bit;
                continue;
            }
            if (age_[i] == 0) {
                firstRead_[i] = ms;
                firstGap_[i] = gap;
                heldBefore_[i] = (shown_ & bit) != 0;
            }
            if (++age_[i] < 2) continue;
            owed_ &= ~bit;
            ++counters_.missed;
            MissKind kind = MissKind::NeverShown;
            if (end_[i] < 0.0) kind = MissKind::HeldUnshown;
            else if (heldBefore_[i]) { kind = MissKind::SecondPress; ++counters_.secondPresses; }
            if (count < limit)
                out[count++] = {bit, kind, end_[i] < 0.0 ? -1.0 : end_[i] - start_[i],
                                firstRead_[i] - start_[i], firstGap_[i]};
        }
        shown_ = shown;
        lastRead_ = ms;
        return count;
    }

    // Nothing is owed across a break in the reads (loading, focus lost).
    void Forget(uint32_t down)
    {
        counters_.abandoned += __builtin_popcount(owed_);
        spacing_.previous = {};
        spacing_.count = 0;
        ClearWindow();
        owed_ = 0;
        releaseOwed_ = 0;
        down_ = down;
        shown_ = down;
        directions_ = 1u << (down & 15);
        lastRead_ = -1.0;
    }

    const Counters& Count() const { return counters_; }
    const ButtonSpacing& Spacing() const { return spacing_; }
    uint32_t CollapsedLast() const { return collapsedLast_; }
    double LongestReleaseMs() const { return longestLast_; }
    uint32_t Pending() const { return __builtin_popcount(owed_); }
    uint32_t HeldPastRelease() const { return heldPastLast_; }
    unsigned MissingDirs() const { return missingDirs_; }
    unsigned NewDirs() const { return newDirs_; }
    unsigned HorizontalConflict() const { return horizontalConflict_; }
    double LastReadMs() const { return lastRead_; }

private:
    ButtonSpacing spacing_;
    unsigned directions_ = 0, missingDirs_ = 0, newDirs_ = 0, horizontalConflict_ = 0;
    void NoteCollapse(uint32_t bit, double gap)
    {
        collapsed_ |= bit;
        if (gap < 0) return; // overlapping poller and game samples
        ++counters_.releaseGaps[gap <= 8 ? 0 : gap <= 16 ? 1 : 2];
        if (gap > longest_) longest_ = gap;
    }
    void ClearWindow()
    {
        window_ = repressed_ = releasedMask_ = collapsed_ = 0;
        longest_ = 0;
    }
    uint32_t window_ = 0, repressed_ = 0, releasedMask_ = 0, collapsed_ = 0, collapsedLast_ = 0;
    double released_[kInputs] = {}, firstReleaseGap_[kInputs] = {}, longest_ = 0, longestLast_ = 0;
    uint32_t down_ = 0, shown_ = 0, owed_ = 0;
    double start_[kInputs] = {}, end_[kInputs] = {}, firstRead_[kInputs] = {}, firstGap_[kInputs] = {};
    double sinceRelease_[kInputs] = {};
    uint32_t everReleased_ = 0;
    int age_[kInputs] = {};
    uint32_t releaseOwed_ = 0, heldPastLast_ = 0;
    double releaseStart_[kInputs] = {};
    int releaseAge_[kInputs] = {};
    bool heldBefore_[kInputs] = {};
    double lastRead_ = -1.0;
    Counters counters_ = {};
};

// Devices with an event queue (the keyboard, DirectInput pads): the latch
// reads every transition in order, so presses are counted from the events of
// one window instead of from samples. `Mask` is uint32_t or the latch's Keys
// (any plain run of 32-bit words with | & ~).
//
// A press is lost when the game cannot be shown it as an up-to-down step:
// two presses of one input inside one window (one step at most), or a press
// that begins and ends inside a window whose read has to show the input going
// up (it was shown down the read before). A press still held when the window
// closes without having been shown is carried, and shown by the next read.
// A press of an input shown down before and after is not lost but merged into
// that hold by the latch's rule, which counts those itself.
template<typename Mask>
struct EventPresses {
    Mask once{}, twice{}, carried{};

    uint32_t presses = 0;
    void Begin() { once = twice = Mask{}; presses = 0; }
    void Down(const Mask& bit) { ++presses; twice |= once & bit; once |= bit; }

    struct Result { uint32_t presses, lost; int firstLost; }; // firstLost: bit index, -1 if none

    // previousShown, shown: what the read before and this read gave the game.
    // end: where the events left each input.
    Result Finish(const Mask& /*previousShown*/, const Mask& shown, const Mask& end)
    {
        Result result = {0, 0, -1};
        const Mask next = end & ~shown;
        if (!Any(once | carried)) { // nothing pressed: the usual window
            carried = next;
            return result;
        }
        const Mask unseen = (once | carried) & ~(shown | next);
        const Mask doubled = twice | (once & carried);
        result.presses = presses;
        result.lost = Bits(unseen) + (presses - Bits(once)) + Bits(once & carried);
        result.firstLost = First(unseen | doubled);
        carried = next;
        return result;
    }

    // The window was not latched (a break in the reads, events missing).
    void Reset() { Begin(); carried = Mask{}; }

private:
    static constexpr int kWords = sizeof(Mask) / sizeof(uint32_t);
    static const uint32_t* Words(const Mask& mask) { return reinterpret_cast<const uint32_t*>(&mask); }
    static bool Any(const Mask& mask)
    {
        uint32_t all = 0;
        for (int i = 0; i < kWords; ++i) all |= Words(mask)[i];
        return all != 0;
    }
    static uint32_t Bits(const Mask& mask)
    {
        uint32_t count = 0;
        for (int i = 0; i < kWords; ++i) count += __builtin_popcount(Words(mask)[i]);
        return count;
    }
    static int First(const Mask& mask)
    {
        for (int i = 0; i < kWords; ++i)
            if (Words(mask)[i]) return i * 32 + __builtin_ctz(Words(mask)[i]);
        return -1;
    }
};

} // namespace InputDropLogic
