"""Sub-frame input latching keeps every press and release between two reads."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include <cassert>
#include <cstdint>
#include <initializer_list>
#include <cstring>
#include "input_latch_logic.h"
using namespace InputLatchLogic;

// One XInput frame: the poller's samples, then the game's read.
struct XPad {
    uint64_t window = EmptyWindow;
    uint16_t shown = 0;
    bool first = true;
    uint16_t Read(std::initializer_list<uint16_t> between, uint16_t now) {
        for (uint16_t b : between) window = Merge(window, b, 0, 0);
        uint64_t sampled = window;
        window = Sample(now, 0, 0);
        if (first) { first = false; return shown = now; }
        XWindow w = Unpack(Merge(sampled, now, 0, 0));
        return shown = ResolveOpposites(Report<uint16_t>(shown, w.anyDown, now), now);
    }
};

int main() {
    // Identity and packing.
    static_assert(Unpack(EmptyWindow).allDown == 0xFFFF && Unpack(EmptyWindow).minLeft == 0xFF);
    static_assert(Merge(EmptyWindow, 0x1234, 7, 9) == Sample(0x1234, 7, 9));

    // Near-cutoff hitches observed in the bucket. Coarse wall-clock ticks
    // could round either interval up to 200 ms, losing the entire window.
    // On the precise clock both keep their window; 200 ms without a read does not.
    static_assert(ContinueWindow(1000, 1194.9) && ContinueWindow(1000, 1199.8));
    static_assert(!ContinueWindow(1000, 1200) && !ContinueWindow(1000, 1600) && !ContinueWindow(1000, 900));
    {
        XPad dash;
        dash.Read({}, 0);
        assert(dash.Read({4, 0}, 8) == 8);
        assert(dash.Read({}, 8) == 8);
        dash.Read({}, 0);
        assert(dash.Read({8, 0}, 6) == 6);
        dash.Read({}, 0);
        assert(dash.Read({4, 0x1000, 0}, 10) == 0x100A);
        assert(dash.Read({}, 12) == 12); // both genuinely held
        dash.Read({}, 0);
        assert(dash.Read({4, 0, 8}, 0) == 12); // neutral endpoint unchanged
        dash.Read({}, 0);
        assert(dash.Read({1, 0}, 2) == 2); // an up blip against held down: down
        dash.Read({}, 0);
        assert(dash.Read({2, 0}, 1) == 1);
        dash.Read({}, 0);
        assert(dash.Read({1, 0, 4, 0}, 10) == 10); // both axes at once
        dash.Read({}, 0);
        assert(dash.Read({1, 0}, 8) == 9);  // not opposites: the tap is kept
    }
    {   // DirectInput: buttons 0..3 are up, right, down, left; 4 is an attack.
        const auto maskOf = [](uint32_t b) {
            return (b & 1 ? 0x10u : 0) | (b & 2 ? 0x20u : 0) | (b & 4 ? 0x40u : 0) | (b & 8 ? 0x80u : 0) |
                   (b & 16 ? 0x1000u : 0);
        };
        assert(DropOpposedTaps(8 | 2, 2, maskOf) == 2);            // left tap, right held
        assert(DropOpposedTaps(1 | 4, 4, maskOf) == 4);            // up tap, down held
        assert(DropOpposedTaps(8 | 16 | 2, 2, maskOf) == (16 | 2)); // the attack tapped with it stays
        assert(DropOpposedTaps(8 | 2, 0, maskOf) == (8 | 2));      // neither held: untouched
        assert(DropOpposedTaps(8 | 2, 8 | 2, maskOf) == (8 | 2));  // both held: untouched
        assert(DropOpposedTaps(1 | 2, 2, maskOf) == (1 | 2));      // up tap, right held: a diagonal
    }
    {   // DirectInput hat and axes: D-pad up 0x10, right 0x20, down 0x40, left 0x80.
        assert(KeepDirections(0, 0x10, 0) == 0x10);          // an up tap between two reads
        assert(KeepDirections(0x10, 0x10, 0) == 0);          // shown before: it is let go
        assert(KeepDirections(0, 0x10, 0x10) == 0);          // still held: the read has it
        assert(KeepDirections(0, 0x80, 0x20) == 0);          // left tap, right held: dropped
        assert(KeepDirections(0, 0x10, 0x40) == 0);          // up tap, down held: dropped
        assert(KeepDirections(0, 0x10, 0x20) == 0x10);       // up tap, right held: a diagonal
        assert(KeepDirections(0, 0x20 | 0x80, 0) == 0xA0);   // both tapped, neither held
        assert(KeepDirections(0x20, 0x20 | 0x40, 0x20) == 0x40); // down tapped while right stays
        assert(KeepDirections(0, 0x10000 | 0x20000, 0) == 0); // the left stick is not latched
        assert(KeepDirections(0, 0x1000 | 0x10, 0) == 0x10);  // nor anything but the D-pad
    }
    {   // The left stick, counted only: up 0x10000, right 0x20000, down 0x40000, left 0x80000.
        const auto taps = [](uint32_t before, uint32_t previous, uint32_t any, uint32_t current) {
            const StickTaps t = MissedStick(before, previous, any, current);
            return t.missed | uint64_t(t.afterOpposite) << 32;
        };
        assert(taps(0, 0, 0x10000, 0) == 0x10000);                 // a flick from rest
        assert(taps(0, 0, 0x10000, 0x10000) == 0);                 // still held: the read has it
        assert(taps(0, 0x10000, 0x10000, 0) == 0);                 // shown before
        assert(taps(0, 0x20000, 0x20000 | 0x80000, 0) == (0x80000 | uint64_t(0x80000) << 32)); // right let go, left
        assert(taps(0x20000, 0, 0x80000, 0) == (0x80000 | uint64_t(0x80000) << 32)); // ...a window later
        assert(taps(0x20000, 0, 0x10000, 0) == 0x10000);           // up after right is no swing
        assert(taps(0, 0, 0x80, 0) == 0);                          // only the stick
    }
    {   // A bounce as a button is let go: shown down, shown up, then a tap inside the next window.
        static_assert(ReleaseBlips<uint16_t>(0x1000, 0, 0x1000, 0) == 0x1000);
        static_assert(ReleaseBlips<uint16_t>(0, 0, 0x1000, 0) == 0);           // a tap from rest is kept
        static_assert(ReleaseBlips<uint16_t>(0x1000, 0, 0x1000, 0x1000) == 0); // pressed and held: a press
        static_assert(ReleaseBlips<uint16_t>(0x1000, 0x1000, 0, 0) == 0);      // only just let go
        static_assert(ReleaseBlips<uint16_t>(0x1000, 0, 0x3000, 0) == 0x1000); // the other button's tap stays
        static_assert(TriggerReleaseBlip(255, 0, 0, 200, 30) && !TriggerReleaseBlip(0, 0, 0, 200, 30));
        static_assert(!TriggerReleaseBlip(255, 0, 200, 200, 30) && !TriggerReleaseBlip(255, 255, 0, 255, 30));
        const Keys j = Keys::Bit('J');
        const Keys out = ReleaseBlips(j, Keys{}, j, Keys{});
        assert(out.Has('J'));
    }
    {   // The left stick: a flick out and back is kept, a swing past the centre is not.
        static_assert(KeepStick(0, 0, 0x10000, 0) == 0x10000);        // up from rest
        static_assert(KeepStick(0, 0x40000, 0x10000, 0) == 0);        // down was held at the last read
        static_assert(KeepStick(0x40000, 0, 0x10000, 0) == 0);        // ...or at the one before
        static_assert(KeepStick(0, 0, 0x10000 | 0x40000, 0) == 0);    // both inside the window
        static_assert(KeepStick(0, 0, 0x20000, 0x20000) == 0);        // held at the read: nothing to add
        static_assert(KeepStick(0, 0x20000, 0x10000, 0x20000) == 0x10000); // up flicked with right held
        static_assert(KeepStick(0, 0, 0x10, 0) == 0);                 // the D-pad has its own rule
    }
    {   // Keyboard: W S A D.
        const DirectionKeys wasd{{'W', 'S', 'A', 'D'}};
        const Keys a = Keys::Bit('A'), d = Keys::Bit('D'), w = Keys::Bit('W'), s = Keys::Bit('S'), j = Keys::Bit('J');
        const auto same = [](const Keys& x, const Keys& y) { return !memcmp(x.w, y.w, sizeof(x.w)); };
        assert(same(ResolveOpposites(a | d | j, d, wasd), d | j));  // left tap, right held
        assert(same(ResolveOpposites(w | s, s, wasd), s));          // up tap, down held
        assert(same(ResolveOpposites(a | d, a | d, wasd), a | d));  // both held
        assert(same(ResolveOpposites(a | d, Keys{}, wasd), a | d)); // neither held
        assert(same(ResolveOpposites(a | d, d, DirectionKeys{}), a | d)); // bindings not known yet
    }

    XPad pad;
    assert(pad.Read({}, 0) == 0);
    // A tap that starts and ends between two reads is shown for one frame.
    assert(pad.Read({0x1000, 0x1000, 0}, 0) == 0x1000);
    assert(pad.Read({}, 0) == 0);
    // A held button is untouched.
    assert(pad.Read({0x2000}, 0x2000) == 0x2000);
    assert(pad.Read({0x2000}, 0x2000) == 0x2000);
    // Released and pressed again between reads: stays down (switch bounce).
    assert(pad.Read({0x2000, 0, 0x2000}, 0x2000) == 0x2000);
    assert(pad.Read({}, 0x2000) == 0x2000);
    static_assert(Merged<uint16_t>(0x2000, 0, 0x2000) == 0x2000 && Merged<uint16_t>(0x2000, 0x2000, 0x2000) == 0);
    {   // A bounce (down, up, down) with a read at any point of it is one press.
        XPad a; a.Read({}, 0);
        assert(a.Read({0x1000}, 0x1000) == 0x1000);         // read in the first contact
        assert(a.Read({0, 0x1000}, 0x1000) == 0x1000);
        XPad b; b.Read({}, 0);
        assert(b.Read({0x1000, 0}, 0) == 0x1000);           // read in the gap
        assert(b.Read({0x1000}, 0x1000) == 0x1000);
    }
    // A release that is still released is shown immediately.
    assert(pad.Read({0}, 0) == 0);
    // Two taps in different buttons inside one window arrive together.
    assert(pad.Read({0x0100, 0, 0x0200, 0}, 0) == 0x0300);
    assert(pad.Read({}, 0) == 0);
    // Without any pulse the read state is reported unchanged.
    assert(pad.Read({0x4000}, 0x4000) == 0x4000);
    assert(pad.Read({0x4000, 0x4000}, 0) == 0);

    // Triggers are digital above the slot threshold.
    assert(ReportTrigger(0, 0, 200, 30) == 200);     // pulled and let go
    assert(ReportTrigger(255, 255, 255, 30) == 255); // let go and pulled: still pulled
    assert(ReportTrigger(255, 10, 255, 30) == 10);   // let go
    assert(ReportTrigger(0, 20, 25, 30) == 20);      // never crossed
    assert(ReportTrigger(40, 50, 60, 30) == 50);

    // Event-buffered device (DirectInput): a tap between reads.
    uint32_t shown = 0, end = 0;
    {
        EventWindow<uint32_t> w; w.Begin(end);
        w.Event(1, true); w.Event(1, false);
        end = w.Finish(0);
        shown = Report<uint32_t>(shown, w.anyDown, 0);
        assert(shown == 1 && end == 0);
    }
    {
        EventWindow<uint32_t> w; w.Begin(end);
        end = w.Finish(0);
        shown = Report<uint32_t>(shown, w.anyDown, 0);
        assert(shown == 0);
    }
    // A press that lands after GetDeviceState but before the drain: shown now,
    // and the next window starts from it (no false release frame).
    {
        EventWindow<uint32_t> w; w.Begin(end);
        w.Event(2, true);
        end = w.Finish(0);
        shown = Report<uint32_t>(shown, w.anyDown, 0);
        assert(shown == 2 && end == 2);
    }
    {
        EventWindow<uint32_t> w; w.Begin(end);
        end = w.Finish(2);
        shown = Report<uint32_t>(shown, w.anyDown, 2);
        assert(shown == 2 && end == 2);
    }
    // Keyboard keys by virtual-key code.
    {
        Keys previous{}, start{};
        EventWindow<Keys> w; w.Begin(start);
        w.Event(Keys::Bit('L'), true); w.Event(Keys::Bit('L'), false);
        Keys current{};
        Keys ended = w.Finish(current);
        Keys out = Report(previous, w.anyDown, current);
        assert(out.w['L' >> 5] == Keys::Bit('L').w['L' >> 5]);
        assert(ended.w['L' >> 5] == 0);
    }
}
'''


class InputLatchTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("g++"), "native g++ required")
    def test_window_arithmetic(self):
        with tempfile.TemporaryDirectory(prefix="input-latch-") as temporary:
            cpp = Path(temporary) / "test.cpp"
            executable = Path(temporary) / "test"
            cpp.write_text(HARNESS)
            subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror",
                            "-I", str(ROOT / "UMVC3Hook/code"),
                            str(cpp), "-o", str(executable)], check=True)
            subprocess.run([str(executable)], check=True)

    def test_hooks_are_wired(self):
        code = ROOT / "UMVC3Hook/code"
        controller = (code / "controller.cpp").read_text()
        self.assertIn("InputLatch_XInput(slotBase, &latched);", controller)
        hooks = (code / "rollback_hooks.cpp").read_text()
        self.assertIn("InputLatch_Init();", hooks)
        # sKeyboard::updateState is owned by the latch, which keeps its timing.
        self.assertNotIn("0x1406aa1b0", hooks)
        latch = (code / "input_latch.cpp").read_text()
        self.assertIn("LagMetric::KeyboardState", latch)
        for stop in (code / "rollback.cpp", ROOT / "UMVC3Hook/dllmain.cpp"):
            self.assertIn("InputLatch_Stop();", stop.read_text())


if __name__ == "__main__":
    unittest.main()
