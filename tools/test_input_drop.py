#!/usr/bin/env python3
"""The input drop check's press tracking (UMVC3Hook/code/input_drop_logic.h)."""
import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]

HARNESS = r"""
#include "input_drop_logic.h"
#include <cassert>
using namespace InputDropLogic;

int main()
{
    Miss out[kInputs];
    const uint32_t A = 1u << 12;
    {   // Held across a read: shown, nothing missed, not counted as kept.
        Tracker t;
        assert(t.Read(0, 0, 0, out, kInputs) == 0);
        t.Raw(5, A);
        assert(t.Read(16, A, A, out, kInputs) == 0);
        assert(t.Count().presses == 1 && t.Count().kept == 0 && t.Count().missed == 0);
    }
    {   // A tap between two reads that the latch shows: kept.
        Tracker t;
        t.Read(0, 0, 0, out, kInputs);
        t.Raw(5, A);
        t.Raw(9, 0);
        assert(t.Read(16, 0, A, out, kInputs) == 0 && t.Count().kept == 1);
    }
    {   // A tap no read shows: a miss at the second read after it, with its times.
        Tracker t;
        t.Read(0, 0, 0, out, kInputs);
        t.Raw(5, A);
        t.Raw(9, 0);
        assert(t.Read(16, 0, 0, out, kInputs) == 0);
        assert(t.Read(33, 0, 0, out, kInputs) == 1);
        assert(out[0].input == A && out[0].kind == MissKind::NeverShown);
        assert(out[0].heldMs == 4 && out[0].beforeReadMs == 11 && out[0].readGapMs == 16);
        assert(t.Count().missed == 1 && t.Read(50, 0, 0, out, kInputs) == 0);
    }
    {   // Sampled just after the latch closed its window: shown one read later, no miss.
        Tracker t;
        t.Read(0, 0, 0, out, kInputs);
        t.Raw(15.9, A);
        t.Raw(16.0, 0);
        assert(t.Read(16.1, 0, 0, out, kInputs) == 0);
        assert(t.Read(33, 0, A, out, kInputs) == 0 && t.Count().missed == 0 && t.Count().kept == 1);
    }
    {   // Held, let go and pressed again inside one read interval, and let go: the second press.
        Tracker t;
        t.Read(0, A, A, out, kInputs);
        t.Raw(4, 0);
        t.Raw(8, A);
        t.Raw(12, 0);
        assert(t.Read(16, 0, 0, out, kInputs) == 0);
        assert(t.Read(33, 0, 0, out, kInputs) == 1 && out[0].kind == MissKind::SecondPress);
        assert(t.Count().secondPresses == 1);
    }
    {   // The same, still held at the read: shown by the next one.
        Tracker t;
        t.Read(0, A, A, out, kInputs);
        t.Raw(4, 0);
        t.Raw(8, A);
        assert(t.Read(16, A, 0, out, kInputs) == 0);
        assert(t.Read(33, A, A, out, kInputs) == 0 && t.Count().missed == 0);
    }
    {   // Held through two reads that never show it.
        Tracker t;
        t.Read(0, 0, 0, out, kInputs);
        t.Raw(5, A);
        assert(t.Read(16, A, 0, out, kInputs) == 0);
        assert(t.Read(33, A, 0, out, kInputs) == 1 && out[0].kind == MissKind::HeldUnshown);
        assert(out[0].heldMs == -1);
    }
    {   // A trigger and a button together; a break in the reads owes nothing.
        Tracker t;
        t.Read(0, 0, 0, out, kInputs);
        t.Raw(5, A | kLeftTrigger);
        t.Raw(9, 0);
        t.Forget(0);
        assert(t.Read(400, 0, 0, out, kInputs) == 0 && t.Read(416, 0, 0, out, kInputs) == 0);
        assert(t.Count().presses == 2 && t.Count().missed == 0);
    }
    {   // Event-queue devices: one window's presses against what the game was shown.
        EventPresses<uint32_t> e;
        e.Begin();                                  // nothing happened
        auto r = e.Finish(0, 0, 0);
        assert(r.presses == 0 && r.lost == 0 && r.firstLost == -1);
        e.Begin(); e.Down(A);                       // pressed and held: shown
        r = e.Finish(0, A, A);
        assert(r.presses == 1 && r.lost == 0);
        e.Begin(); e.Down(A);                       // a tap the latch kept (ends up, shown down)
        r = e.Finish(0, A, 0);
        assert(r.presses == 1 && r.lost == 0);
        e.Begin(); e.Down(A); e.Down(A);            // two taps in one window: one step
        r = e.Finish(0, A, 0);
        assert(r.presses == 2 && r.lost == 1 && r.firstLost == 12);
        e.Begin(); e.Down(A);                       // shown down before, tapped again: shown up
        r = e.Finish(A, 0, 0);
        assert(r.presses == 1 && r.lost == 1);
        e.Begin(); e.Down(A);                       // the same but still held: carried...
        r = e.Finish(A, 0, A);
        assert(r.presses == 1 && r.lost == 0);
        e.Begin();                                  // ...and shown by the next read
        r = e.Finish(0, A, A);
        assert(r.presses == 0 && r.lost == 0);
        e.Begin(); e.Down(A);                       // carried, then let go and pressed again
        r = e.Finish(A, 0, A);
        e.Begin(); e.Down(A);
        r = e.Finish(0, A, A);
        assert(r.presses == 1 && r.lost == 1);
        e.Reset(); e.Begin(); e.Down(A);            // let go and pressed again, kept as one hold: merged, not lost
        r = e.Finish(A, A, A);
        assert(r.presses == 1 && r.lost == 0);
        struct Wide { uint32_t w[8];                // the keyboard's mask shape
            Wide operator|(const Wide& b) const { Wide r; for (int i = 0; i < 8; ++i) r.w[i] = w[i] | b.w[i]; return r; }
            Wide operator&(const Wide& b) const { Wide r; for (int i = 0; i < 8; ++i) r.w[i] = w[i] & b.w[i]; return r; }
            Wide operator~() const { Wide r; for (int i = 0; i < 8; ++i) r.w[i] = ~w[i]; return r; }
            Wide& operator|=(const Wide& b) { return *this = *this | b; } };
        Wide key{}; key.w[2] = 1u << 3;             // key code 67
        EventPresses<Wide> k;
        k.Begin(); k.Down(key); k.Down(key);
        auto kr = k.Finish(Wide{}, key, Wide{});
        assert(kr.presses == 2 && kr.lost == 1 && kr.firstLost == 67);
    }
    return 0;
}
"""


class InputDropTests(unittest.TestCase):
    def test_tracker(self):
        with tempfile.TemporaryDirectory() as directory:
            source = pathlib.Path(directory) / "test.cpp"
            binary = pathlib.Path(directory) / "test"
            source.write_text(HARNESS)
            subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-fsanitize=address,undefined",
                            "-I", str(ROOT / "UMVC3Hook" / "code"), str(source), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_wired_in(self):
        latch = (ROOT / "UMVC3Hook" / "code" / "input_latch.cpp").read_text()
        controller = (ROOT / "UMVC3Hook" / "code" / "controller.cpp").read_text()
        self.assertIn("InputDropCheck_Raw(user,", latch)
        self.assertIn("InputDropCheck_Read(user,", latch)
        self.assertIn("InputDropCheck_Events(InputDropDevice::Keyboard, InputDropWindow::Latched,", latch)
        self.assertIn("InputDropCheck_Events(InputDropDevice::DirectInput, InputDropWindow::Latched,", latch)
        self.assertEqual(latch.count("InputDropCheck_Merged("), 3)
        self.assertIn("InputDropCheck_Frame(g_netFrameCount,", controller)
        self.assertIn("InputDropCheck_LogGameSummary();", controller)

    def test_one_switch_turns_all_of_it_off(self):
        header = (ROOT / "UMVC3Hook" / "code" / "input_drop_check.h").read_text()
        source = (ROOT / "UMVC3Hook" / "code" / "input_drop_check.cpp").read_text()
        self.assertIn("constexpr bool kInputDropCheck = true;", header)
        self.assertEqual(source.count("if (!kInputDropCheck"), 6)


if __name__ == "__main__":
    unittest.main()
