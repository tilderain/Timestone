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
#include <initializer_list>
using namespace InputDropLogic;

int main()
{
    Miss out[kInputs];
    const uint32_t A = 1u << 12;
    const uint32_t B = 1u << 13;
    {   // Preserve pre-cleanup evidence while counting actual delivered edges.
        Tracker t;
        t.Read(0, 0, 0, out, kInputs);
        t.Raw(3, 4); t.Raw(7, 0);
        t.Read(16, 8, 8, out, kInputs, 4);
        assert(t.HorizontalConflict() && !(t.HorizontalConflict() & 0xF000));
        assert(t.Count().edges == 1 && !t.Pending());
        assert(t.Read(32, 8, 8, out, kInputs) == 0 && !t.HorizontalConflict());
    }
    {   // Dash-block reversal: both horizontal bits latched without overlap.
        for (uint32_t last : {4u, 8u, 6u, 10u}) {
            Tracker t;
            t.Read(0, 0, 0, out, kInputs);
            t.Raw(3, (last & 4) ? 8 : 4); t.Raw(7, 0);
            t.Read(16, last, last | 12, out, kInputs);
            assert(t.HorizontalConflict() && !(t.HorizontalConflict() & 0xF000));
            t.Read(32, last, last, out, kInputs);
            assert(!t.HorizontalConflict());
            t.Raw(35, 14); // sampled L+R with down
            t.Read(48, last, last | 12, out, kInputs);
            assert(t.HorizontalConflict() & (1u << 14));
        }
    }
    {   // A DirectInput pad: any button counts, and presses with one event time are one chord.
        ButtonSpacing s;
        s.actions = ~0u;
        s.Press(100, 1u << 3);
        s.Read(1u << 3, 0);
        s.Press(110, 1u << 20); s.Press(110, 1u << 21);
        s.Read(1u << 20 | 1u << 21, 0);
        assert(s.spacing[1] == 1 && s.chords == 1 && s.excluded == 0 && !s.example.first);
    }
    {   // Releases: when the game was shown the button up.
        Tracker t;
        t.Read(0, 0, 0, out, kInputs);
        t.Raw(4, A);
        t.Read(16, A, A, out, kInputs);
        t.Raw(26, 0);                           // let go 6 ms before the read
        t.Read(32, 0, 0, out, kInputs);
        assert(t.Count().releases == 1 && t.Count().releaseWait[0] == 1 && !t.Count().releasesLate);
        assert(t.Count().releaseWaitMs == 6 && !t.Count().heldPastRelease);
        t.Raw(36, A);
        t.Read(48, A, A, out, kInputs);
        t.Raw(50, 0);
        t.Read(64, 0, A, out, kInputs);         // a read that holds the release back
        assert(t.HeldPastRelease() == A && t.Count().heldPastRelease == 1 && t.Count().releases == 1);
        t.Read(80, 0, 0, out, kInputs);
        assert(t.Count().releases == 2 && t.Count().releasesLate == 1 && t.Count().releaseWait[2] == 1);
        assert(t.Count().releaseWaitMost == 30 && !t.HeldPastRelease());
        // Let go and pressed again before a read: the latch's merged hold, not a release.
        t.Raw(84, A);
        t.Read(96, A, A, out, kInputs);
        t.Raw(100, 0); t.Raw(104, A);
        t.Read(112, A, A, out, kInputs);
        assert(t.Count().releases == 2 && t.Count().heldPastRelease == 1);
        // A tap only the latch showed is not a release held back.
        t.Raw(114, 0);
        t.Read(128, 0, 0, out, kInputs);
        t.Raw(130, B); t.Raw(133, 0);
        t.Read(144, 0, B, out, kInputs);
        t.Read(160, 0, 0, out, kInputs);
        assert(t.Count().releases == 3 && t.Count().heldPastRelease == 1);
    }
    {   // Identical samples 10ms apart, different game read timing.
        for (int n = 0; n <= 2; ++n) {
            Tracker t;
            t.Read(0, 0, 0, out, kInputs);
            t.Raw(10, A);
            if (n >= 1) t.Read(12, A, A, out, kInputs);
            if (n == 2) t.Read(16, A, A, out, kInputs);
            t.Raw(20, A | B);
            t.Read(24, A | B, A | B, out, kInputs);
            const auto& s = t.Spacing();
            assert(s.spacing[n] == 1 && s.chords == 0 && s.excluded == 0);
            if (n == 1) assert(!s.example.first);
            else assert(s.example.first == A && s.example.second == B && s.example.ms == 10);
        }
    }
    {
        Tracker t;
        t.Read(0, 0, 0, out, kInputs);
        t.Raw(4, A | B); t.Raw(8, A | B | 2);
        t.Read(16, A | B | 2, A | B | 2, out, kInputs);
        assert(t.Spacing().chords == 1 && !t.Spacing().spacing[0]);
        t.Raw(18, 0); t.Raw(20, A);
        t.Read(32, A, A, out, kInputs);
        assert(t.Spacing().excluded == 1 && !t.Spacing().spacing[1]);
        t.Raw(35, B); t.Forget(0); t.Read(40, A, A, out, kInputs);
        assert(!t.Spacing().spacing[0] && !t.Spacing().spacing[1]);
    }
    {
        ScheduleAudit audit;
        audit.Queue(102, A); audit.Queue(102, 0);
        assert(audit.Find(102)->mask == A && !audit.Find(103));
        audit.Queue(358, 0);
        assert(!audit.Find(102) && audit.Find(358)->mask == 0);
    }
    {   // XInput down -> down-right -> right, then disjoint down and right.
        Tracker t;
        t.Read(0, 2, 2, out, kInputs);
        t.Raw(5, 10); t.Read(16, 8, 8, out, kInputs);
        assert(t.MissingDirs() == (1u << 10) && !t.NewDirs());
        t.Read(33, 0, 0, out, kInputs);
        t.Raw(35, 2); t.Raw(39, 0); t.Read(50, 8, 10, out, kInputs);
        assert(!t.MissingDirs() && t.NewDirs() == (1u << 10));
        t.Read(66, 10, 10, out, kInputs); t.Read(83, 8, 8, out, kInputs);
        assert(!t.MissingDirs() && !t.NewDirs());
    }
    {   // Two complete taps inside a stall, only one visible edge.
        Tracker t;
        t.Read(0, 0, 0, out, kInputs);
        t.Raw(4, A); t.Raw(16, 0); t.Raw(34, A); t.Raw(46, 0);
        t.Read(50, 0, A, out, kInputs);
        assert(t.Count().presses == 2 && t.Count().edges == 1);
        assert(t.Count().compressed == 1 && t.Count().merged == 0);
        assert(t.CollapsedLast() == A && t.LongestReleaseMs() == 18);
        t.Read(67, 0, 0, out, kInputs);
        assert(!t.CollapsedLast() && !t.Pending());
    }
    {   // Held across both reads: an actual release gap, not a fresh edge.
        Tracker t;
        t.Read(0, A, A, out, kInputs);
        t.Raw(5, 0); t.Raw(45, A);
        t.Read(50, A, A, out, kInputs);
        assert(t.Count().edges == 1 && t.Count().merged == 1);
        assert(t.Count().releaseGaps[2] == 1 && t.LongestReleaseMs() == 40);
        t.Raw(51, 0); t.Raw(59, A); t.Raw(60, 0);
        t.Read(76, A, A, out, kInputs);
        assert(t.Count().releaseGaps[0] == 1 && t.Count().releaseGaps[1] == 1);
        assert(t.Count().compressed == 1 && t.Count().merged == 2);
    }
    {   // A later press must not erase a tap missed at the previous read.
        Tracker t;
        t.Read(0, 0, 0, out, kInputs);
        t.Raw(2, A); t.Raw(8, 0); t.Read(16, 0, 0, out, kInputs);
        t.Read(33, A, A, out, kInputs);
        assert(t.Count().missed == 1 && t.Count().edges == 1 && !t.Pending());
    }
    {
        TimelineRead reads;
        reads.Observe(20, A); reads.Observe(20, 0); reads.Observe(20, A);
        assert(!reads.Matches(A) && !reads.Matches(0));
        reads.Observe(21, A); reads.Observe(21, A);
        assert(reads.frame == 21 && reads.Matches(A));
    }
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
        assert(t.Count().keptHold[1] == 1 && t.Count().keptAfterRelease == 0);
    }
    {   // Held, let go, and a 2 ms blip 5 ms later that the latch shows: a bounce on release.
        Tracker t;
        t.Read(0, A, A, out, kInputs);
        t.Raw(4, 0);
        t.Read(16, 0, 0, out, kInputs);
        t.Raw(20, 0); t.Raw(21, A); t.Raw(23, 0);
        assert(t.Read(33, 0, A, out, kInputs) == 0);
        assert(t.Count().kept == 1 && t.Count().keptHold[0] == 1 && t.Count().keptAfterRelease == 1);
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
        assert(t.Count().abandoned == 2);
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
        e.Begin(); e.Down(A); e.Down(A); e.Down(A);
        r = e.Finish(0, A, 0);
        assert(r.presses == 3 && r.lost == 2);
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
        self.assertIn("InputDropCheck_Reset();", controller)
        self.assertIn("InputDropCheck_Resolved(context->frame,", controller)

    def test_one_switch_turns_all_of_it_off(self):
        header = (ROOT / "UMVC3Hook" / "code" / "input_drop_check.h").read_text()
        source = (ROOT / "UMVC3Hook" / "code" / "input_drop_check.cpp").read_text()
        self.assertIn("constexpr bool kInputDropCheck = true;", header)
        self.assertEqual(source.count("if (!kInputDropCheck"),
                         source.count("\nvoid InputDropCheck_") + source.count("\nbool InputDropCheck_"))
        self.assertIn("InputDropCheck_Unread(g_netFrameCount,",
                      (ROOT / "UMVC3Hook" / "code" / "controller.cpp").read_text())


if __name__ == "__main__":
    unittest.main()
