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
        return shown = Report<uint16_t>(shown, w.anyDown, now);
    }
};

int main() {
    // Identity and packing.
    static_assert(Unpack(EmptyWindow).allDown == 0xFFFF && Unpack(EmptyWindow).minLeft == 0xFF);
    static_assert(Merge(EmptyWindow, 0x1234, 7, 9) == Sample(0x1234, 7, 9));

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
