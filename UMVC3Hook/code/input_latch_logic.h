#pragma once
#include <cstdint>

// Pure window arithmetic for input_latch.cpp, kept free of Windows types so
// tools/test_input_latch.py can compile it natively.
//
// A frame window is every state a digital input held between two game reads,
// the state at the previous read included. Given what the game was shown last
// frame (p), the window's OR (was it ever down) and the state at this read:
//
//   reported = (~p & OR) | (p & current)
//
// An input that was up is reported down if it went down at any point, so a
// tap between two reads is kept. One that was down is reported as it is now:
// let go and pressed again inside the window, it stays down. A release is not
// kept, because a switch that bounces (down 4 ms, up 6 ms, down) would then
// be shown as two presses whenever a read fell inside the bounce; a person
// cannot let go and press again inside one frame. Merged() counts those.
namespace InputLatchLogic {

// A read this long after the one before starts a new window: what happened
// while nothing was reading (a network stall, loading) is not replayed. A tap
// made in a long freeze is stale by the time it could be shown, and every tap
// of the freeze would land on one frame together (four attack buttons mashed
// through it are X-Factor). A shorter hitch keeps its window. One clock (the
// performance counter) decides this for every device and for the input check.
//
// Since 2026-12-16 a late read keeps nothing either (LateReadMs): a window of
// two frames or more shown on one frame put buttons tapped in turn down
// together, and a motion with two of them is a super nobody asked for. A
// late read now shows what is held at it, as the game alone does. The 200 ms
// applies again where a late read's window is shown a frame of it a read
// ("A late read", below).
constexpr double StaleWindowMs = 200.0;
constexpr double LateReadMs = 25.0;
constexpr bool ContinueWindow(double previousMs, double nowMs, double staleMs = StaleWindowMs)
{
    return nowMs >= previousMs && nowMs - previousMs < staleMs;
}

template<typename T>
constexpr T Report(T previous, T anyDown, T current)
{
    return static_cast<T>((~previous & anyDown) | (previous & current));
}

// A switch can bounce as it is let go: up, then down again for a few
// milliseconds. With a read between the two, the rule above takes the second
// contact for a tap and shows a press nobody made; the game alone would not
// (it is over before the next read). So a tap is not kept on an input the
// game was shown down two reads ago and up at the last one. `latched` is
// Report's answer; the result is the taps to take out of it. For buttons
// only: a direction tapped twice in a row is a dash.
template<typename T>
constexpr T ReleaseBlips(T before, T previous, T latched, T current)
{
    return static_cast<T>(before & ~previous & latched & ~current);
}

// Opposite directions. A tap the rule keeps must not stand against the
// opposite direction held at the read: what cleans up opposites afterwards
// (ApplySOCD, left and up first; the game itself for the keyboard) does not
// know which of the two is held, and a 4 ms blip of up would win over a held
// down. The held one is kept and the tap dropped. Both held at the read, or
// neither, are left as they are.
//
// XInput: the D-pad bits of wButtons (up 1, down 2, left 4, right 8).
constexpr uint16_t ResolveOpposites(uint16_t latched, uint16_t current)
{
    for (uint16_t axis = 0x03; axis <= 0x0C; axis = uint16_t(axis << 2)) {
        const uint16_t held = current & axis;
        if ((latched & axis) == axis && held) latched = uint16_t((latched & ~axis) | held);
    }
    return latched;
}

// DirectInput pads: which buttons are directions is the device map's to say,
// so `maskOf` gives the pad mask (D-pad up 0x10, right 0x20, down 0x40, left
// 0x80) a set of buttons decodes to. A kept tap is dropped if what it adds is
// the opposite of a direction the buttons down now give.
template<typename MaskOf>
uint32_t DropOpposedTaps(uint32_t latched, uint32_t current, MaskOf&& maskOf)
{
    const uint32_t taps = latched & ~current;
    if (!taps) return latched; // nearly every read
    const uint32_t held = maskOf(current) & 0xF0;
    const uint32_t opposite = (held << 2 | held >> 2) & 0xF0;
    if (!opposite) return latched;
    for (uint32_t bits = taps; bits; bits &= bits - 1) {
        const uint32_t bit = bits & (0u - bits);
        if (maskOf(current | bit) & ~held & opposite) latched &= ~bit;
    }
    return latched;
}

// DirectInput pads: the D-pad as the pad mask has it, whatever gives it (the
// hat, or axes the device map reads as one). `anyDown` is every direction the
// hat and axes gave inside the window, `previous` and `current` the masks of
// the last read and of this one. Returns the directions to add to this read:
// the ones Report would keep, less a tap against the opposite direction held
// now. The left stick (0xF0000) has its own rule (KeepStick).
constexpr uint32_t KeepDirections(uint32_t previous, uint32_t anyDown, uint32_t current)
{
    const uint32_t held = current & 0xF0;
    const uint32_t opposite = (held << 2 | held >> 2) & 0xF0;
    return anyDown & ~previous & ~current & ~opposite & 0xF0;
}

// The left stick: its
// directions (pad mask 0xF0000: up, right, down, left) that were down inside
// the window and in neither read, and which of those came with the opposite
// direction held in either of the last two reads or inside the window. That
// is what a stick let go and swinging past its centre looks like; the others
// are flicks from rest. `before` is the read before `previous`.
constexpr uint32_t StickBits = 0xF0000;
constexpr uint32_t OppositeStick(uint32_t directions)
{
    return ((directions & 0xC0000) >> 2) | ((directions & 0x30000) << 2);
}
struct StickTaps { uint32_t missed, afterOpposite; };
constexpr StickTaps MissedStick(uint32_t before, uint32_t previous, uint32_t anyDown, uint32_t current)
{
    const uint32_t missed = anyDown & ~previous & ~current & StickBits;
    return {missed, missed & OppositeStick(before | previous | anyDown)};
}

// The left stick's directions to show though neither read has them: a flick
// out and back between two reads, unless the opposite direction was held just
// before (the stick swinging past its centre as it is let go).
constexpr uint32_t KeepStick(uint32_t before, uint32_t previous, uint32_t anyDown, uint32_t current)
{
    const StickTaps taps = MissedStick(before, previous, anyDown, current);
    return taps.missed & ~taps.afterOpposite;
}

// The inputs Report keeps down though they were let go and pressed again
// inside the window (allDown: down at every moment of it).
template<typename T>
constexpr T Merged(T previous, T allDown, T current)
{
    return static_cast<T>(previous & current & ~allDown);
}

// XInput window, packed into one word so the poller can merge with a single
// compare-exchange: buttons OR (0..15), buttons AND (16..31), trigger maxima
// (32..39 left, 40..47 right), trigger minima (48..55 left, 56..63 right).
struct XWindow {
    uint16_t anyDown, allDown;
    uint8_t maxLeft, maxRight, minLeft, minRight;
};

constexpr uint64_t Pack(const XWindow& w)
{
    return uint64_t(w.anyDown) | uint64_t(w.allDown) << 16 |
           uint64_t(w.maxLeft) << 32 | uint64_t(w.maxRight) << 40 |
           uint64_t(w.minLeft) << 48 | uint64_t(w.minRight) << 56;
}

constexpr XWindow Unpack(uint64_t v)
{
    return {uint16_t(v), uint16_t(v >> 16), uint8_t(v >> 32), uint8_t(v >> 40),
            uint8_t(v >> 48), uint8_t(v >> 56)};
}

// The merge identity: a window with no samples.
constexpr uint64_t EmptyWindow = Pack({0, 0xFFFF, 0, 0, 0xFF, 0xFF});

constexpr uint64_t Sample(uint16_t buttons, uint8_t left, uint8_t right)
{
    return Pack({buttons, buttons, left, right, left, right});
}

constexpr uint64_t Merge(uint64_t window, uint16_t buttons, uint8_t left, uint8_t right)
{
    XWindow w = Unpack(window);
    w.anyDown |= buttons;
    w.allDown &= buttons;
    if (left > w.maxLeft) w.maxLeft = left;
    if (right > w.maxRight) w.maxRight = right;
    if (left < w.minLeft) w.minLeft = left;
    if (right < w.minRight) w.minRight = right;
    return Pack(w);
}

// A trigger is digital to the game above its slot threshold (strictly greater).
constexpr uint8_t ReportTrigger(uint8_t previous, uint8_t current, uint8_t maximum,
                                uint8_t threshold)
{
    if (previous <= threshold && maximum > threshold) return maximum;
    return current;
}
// ReleaseBlips for a trigger: `before` is what was shown two reads ago.
constexpr bool TriggerReleaseBlip(uint8_t before, uint8_t previous, uint8_t current, uint8_t maximum,
                                  uint8_t threshold)
{
    return before > threshold && previous <= threshold && current <= threshold && maximum > threshold;
}

// Event-buffered devices (DirectInput pads and keyboard): a window built from
// the state at the previous read, each buffered transition in order, and the
// state the game just read.
template<typename Mask>
struct EventWindow {
    Mask state, anyDown, allDown, touched;
    void Begin(Mask start) { state = anyDown = allDown = start; touched = Mask{}; }
    void Event(Mask bit, bool down)
    {
        state = down ? (state | bit) : (state & ~bit);
        touched |= bit;
        anyDown |= state;
        allDown &= state;
    }
    // Inputs without events this window are resynchronised to the read state;
    // the others end where their last event left them.
    Mask Finish(Mask current)
    {
        anyDown |= current;
        allDown &= current;
        return (state & touched) | (current & ~touched);
    }
};

// Keyboard keys by virtual-key code.
struct Keys {
    uint32_t w[8];
    friend Keys operator|(Keys a, const Keys& b) { for (int i = 0; i < 8; ++i) a.w[i] |= b.w[i]; return a; }
    friend Keys operator&(Keys a, const Keys& b) { for (int i = 0; i < 8; ++i) a.w[i] &= b.w[i]; return a; }
    Keys operator~() const { Keys r; for (int i = 0; i < 8; ++i) r.w[i] = ~w[i]; return r; }
    Keys& operator|=(const Keys& b) { return *this = *this | b; }
    Keys& operator&=(const Keys& b) { return *this = *this & b; }
    static Keys Bit(unsigned key) { Keys r{}; r.w[(key >> 5) & 7] = 1u << (key & 31); return r; }
    bool Has(unsigned key) const { return w[(key >> 5) & 7] >> (key & 31) & 1; }
};

// The keyboard: the keys bound to up, down, left and right (0 for none).
struct DirectionKeys { uint8_t key[4]; };
inline Keys ResolveOpposites(Keys latched, const Keys& current, const DirectionKeys& directions)
{
    for (int axis = 0; axis < 4; axis += 2) {
        const uint8_t a = directions.key[axis], b = directions.key[axis + 1];
        if (!a || !b || a == b || !latched.Has(a) || !latched.Has(b)) continue;
        if (current.Has(a) == current.Has(b)) continue;
        const unsigned tap = current.Has(a) ? b : a;
        latched.w[tap >> 5] &= ~(1u << (tap & 31));
    }
    return latched;
}

// ---------------------------------------------------------------------------
// A late read. When the game freezes (it waits for the opponent's input, or a
// rollback runs long) nothing reads the devices, and the read that follows
// covers several frames' worth of time. Shown as one window, everything in
// it lands on one frame: buttons pressed one after the other arrive together
// (a motion and two buttons pressed in turn are a super), a direction passed
// through is gone. The game then plays a few short frames to catch up, whose
// windows are nearly empty.
//
// Instead the late window is cut at the frame boundaries it ran over, and the
// pieces are shown one a read, oldest first: this read, then the reads that
// follow, ahead of what is pressed meanwhile. What was pressed in turn stays
// in turn. The cost is that input is shown late by as many reads as there are
// pieces waiting, so the wait is kept short:
//   - a piece in which nothing changed joins the one before it (a held state
//     through a freeze is one piece, and nothing waits);
//   - a catch-up read (one soon after the read before) adds its little window
//     to the last piece waiting instead of a new one, so each of those reads
//     shortens the wait by one;
//   - no more than kSlicesWaiting wait, and none for longer than
//     kSliceReadsWaiting reads: past either, the oldest are joined.
// ---------------------------------------------------------------------------
constexpr double FrameMs = 1000.0 / 60.0;
constexpr double SliceGapMs = 25.0;     // a read this long after the last is a late one
constexpr double CatchUpGapMs = 12.0;   // a read this soon after the last is a catch-up one
constexpr int kSlicesBuilt = 8;         // pieces a late window is cut into at most
constexpr int kSlicesWaiting = 4;
constexpr int kSliceReadsWaiting = 12;

// One piece: every state its inputs held in it, and where they stood at its end.
template<typename Mask>
struct Slice {
    Mask anyDown, allDown, end;
};

template<typename Mask>
inline bool SameMask(const Mask& a, const Mask& b)
{
    return __builtin_memcmp(&a, &b, sizeof(Mask)) == 0;
}

template<typename Mask>
inline bool Unchanged(const Slice<Mask>& slice, const Mask& before)
{
    return SameMask(slice.anyDown, before) && SameMask(slice.allDown, before) && SameMask(slice.end, before);
}

template<typename Mask>
inline void Join(Slice<Mask>& first, const Slice<Mask>& second)
{
    first.anyDown |= second.anyDown;
    first.allDown &= second.allDown;
    first.end = second.end;
}

// A device's state after one of its changes, by the clock of the reads.
template<typename Mask>
struct Change {
    double ms;
    Mask state;
};

// Cuts the window (t0, t1] into pieces of about a frame. `start` is the
// device's state at t0, `changes` its changes inside the window in order,
// `current` what the read at t1 found (the last piece ends on it). Returns
// how many pieces were written to `out` (at least one, at most kSlicesBuilt);
// consecutive pieces in which nothing changed are one.
template<typename Mask>
int BuildSlices(const Mask& start, const Change<Mask>* changes, int count, double t0, double t1,
                const Mask& current, Slice<Mask>* out)
{
    int pieces = static_cast<int>((t1 - t0) / FrameMs + 0.5);
    if (pieces < 1) pieces = 1;
    if (pieces > kSlicesBuilt) pieces = kSlicesBuilt;
    const double length = (t1 - t0) / pieces;
    Mask state = start;
    int next = 0, written = 0;
    for (int i = 0; i < pieces; ++i) {
        Slice<Mask> slice{state, state, state};
        // The last piece takes whatever is left, whatever its time says: the
        // devices' clocks are coarser than the reads'.
        const bool last = i + 1 == pieces;
        const double until = t0 + (i + 1) * length;
        for (; next < count && (last || changes[next].ms <= until); ++next) {
            state = changes[next].state;
            slice.anyDown |= state;
            slice.allDown &= state;
        }
        if (i + 1 == pieces) {
            slice.anyDown |= current;
            slice.allDown &= current;
            state = current;
        }
        slice.end = state;
        const Mask& before = written ? out[written - 1].end : start;
        if (written && Unchanged(slice, before)) continue; // nothing in it: part of the one before
        out[written++] = slice;
    }
    return written;
}

template<typename Mask>
struct SliceQueue {
    Slice<Mask> waiting[kSlicesWaiting + kSlicesBuilt];
    int count = 0, reads = 0;

    bool Empty() const { return count == 0; }
    void Clear() { count = reads = 0; }

    // The pieces of the window just read, oldest first, go behind the ones
    // waiting; the oldest of all is taken out and returned: what to show at
    // this read. `catchUp`: this read came soon after the one before.
    Slice<Mask> Take(const Slice<Mask>* pieces, int pieceCount, bool catchUp)
    {
        for (int i = 0; i < pieceCount; ++i) {
            const Slice<Mask>& piece = pieces[i];
            if (count && ((pieceCount == 1 && catchUp) || Unchanged(piece, waiting[count - 1].end))) {
                Join(waiting[count - 1], piece);
                continue;
            }
            if (count == kSlicesWaiting + kSlicesBuilt) JoinOldest();
            waiting[count++] = piece;
        }
        if (count > 1 && ++reads > kSliceReadsWaiting) {
            while (count > 1) JoinOldest();
        }
        const Slice<Mask> shown = waiting[0];
        for (int i = 1; i < count; ++i) waiting[i - 1] = waiting[i];
        if (--count == 0) reads = 0;
        // What is left waiting is kSlicesWaiting reads of delay at most.
        while (count > kSlicesWaiting) JoinOldest();
        return shown;
    }

private:
    void JoinOldest()
    {
        Join(waiting[0], waiting[1]);
        for (int i = 2; i < count; ++i) waiting[i - 1] = waiting[i];
        --count;
    }
};

} // namespace InputLatchLogic
