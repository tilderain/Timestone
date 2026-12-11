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

template<typename T>
constexpr T Report(T previous, T anyDown, T current)
{
    return static_cast<T>((~previous & anyDown) | (previous & current));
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
};

} // namespace InputLatchLogic
