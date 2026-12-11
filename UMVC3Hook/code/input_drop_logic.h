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
};

class Tracker {
public:
    // A sample of the controller as it is, from the poller or a pad read.
    void Raw(double ms, uint32_t down)
    {
        const uint32_t pressed = down & ~down_, released = ~down & down_;
        for (int i = 0; i < kInputs; ++i) {
            const uint32_t bit = 1u << i;
            if (pressed & bit) {
                ++counters_.presses;
                if (!(owed_ & bit)) { // an unpaid press keeps its own start
                    owed_ |= bit;
                    start_[i] = ms;
                    end_[i] = -1.0;
                    age_[i] = 0;
                }
            }
            if ((released & bit) && (owed_ & bit) && end_[i] < 0.0) end_[i] = ms;
        }
        down_ = down;
    }

    // A pad read: the controller as it is, and what the game was shown.
    // Returns how many misses were written to `out`.
    int Read(double ms, uint32_t down, uint32_t shown, Miss* out, int limit)
    {
        Raw(ms, down);
        int count = 0;
        const double gap = lastRead_ >= 0.0 ? ms - lastRead_ : 0.0;
        for (int i = 0; i < kInputs; ++i) {
            const uint32_t bit = 1u << i;
            if (!(owed_ & bit)) continue;
            if (shown & bit) {
                if (!(down & bit)) ++counters_.kept; // shown though let go: the latch kept it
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
        owed_ = 0;
        down_ = down;
        shown_ = down;
        lastRead_ = -1.0;
    }

    const Counters& Count() const { return counters_; }
    double LastReadMs() const { return lastRead_; }

private:
    uint32_t down_ = 0, shown_ = 0, owed_ = 0;
    double start_[kInputs] = {}, end_[kInputs] = {}, firstRead_[kInputs] = {}, firstGap_[kInputs] = {};
    int age_[kInputs] = {};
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

    void Begin() { once = twice = Mask{}; }
    void Down(const Mask& bit) { twice |= once & bit; once |= bit; }

    struct Result { uint32_t presses, lost; int firstLost; }; // firstLost: bit index, -1 if none

    // previousShown, shown: what the read before and this read gave the game.
    // end: where the events left each input.
    Result Finish(const Mask& previousShown, const Mask& shown, const Mask& end)
    {
        Result result = {0, 0, -1};
        const Mask next = end & ~shown;
        if (!Any(once | carried)) { // nothing pressed: the usual window
            carried = next;
            return result;
        }
        const Mask unseen = (once | carried) & ~(shown | next);
        const Mask doubled = twice | (once & carried);
        result.presses = Bits(once) + Bits(twice);
        result.lost = Bits(unseen) + Bits(doubled);
        result.firstLost = First(unseen | doubled);
        carried = next;
        return result;
    }

    // The window was not latched (a break in the reads, events missing).
    void Reset() { once = twice = carried = Mask{}; }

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
