"""Presents are kept clear of the display's pick-up point (display_sync_logic.h).

A simulated display shows each present on the first refresh whose latch comes
after it; the latch wanders from refresh to refresh. The game presents on its
own 60 fps clock, which drifts against the display's. Counted: frames that are
off the pattern 60 fps makes on that display.
"""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "display_sync_logic.h"
using namespace DisplaySyncLogic;

constexpr double kTpm = 10000.0; // ticks per ms
static uint64_t rngState;
static double Uniform(double half) // [-half, half]
{
    rngState = rngState * 6364136223846793005ULL + 1442695040888963407ULL;
    return ((rngState >> 11) * (1.0 / 9007199254740992.0) * 2.0 - 1.0) * half;
}

struct Display {
    double hz;
    double latchMs;     // how long before a refresh a present has to be made
    double jitterMs;    // and by how much that wanders, either way
    int frames, refreshes; // the pattern 60 fps makes on it
    double startJitterMs = 0.15; // how unevenly the game's frames start
    double clockNoiseMs = 0.03;  // how far off the reported refresh times are
    int missEvery = 0;  // the compositor misses every n-th refresh altogether
};
struct Result {
    int uneven = 0;      // all of the run
    int unevenLater = 0; // after the first minute
    Counters counters;
    bool band = false;
};

static Result Run(const Display& d, bool guard, int seconds)
{
    rngState = 12345;
    const double T = 1000.0 / d.hz * kTpm, frame = kGameFrameMs * kTpm;
    const int total = seconds * 60;
    std::vector<double> latch, noise;
    auto Latch = [&](size_t n) {
        while (latch.size() <= n) {
            const double wander = Uniform(d.jitterMs);
            const bool missed = d.missEvery && latch.size() % d.missEvery == size_t(d.missEvery - 1);
            latch.push_back(missed ? -1e18 : latch.size() * T - (d.latchMs + wander) * kTpm);
        }
        return latch[n];
    };
    Tracker tracker(kTpm);
    std::vector<size_t> shownOn(total);
    Result result;
    size_t n = 0;
    for (int k = 0; k < total; ++k) {
        const double start = 1000.0 * kTpm + k * frame + Uniform(d.startJitterMs) * kTpm;
        int64_t at = (int64_t)(start + 4.0 * kTpm);
        if (guard) {
            const int64_t held = tracker.Guard(at, (int64_t)(start + 12.0 * kTpm));
            if (held < at || held > (int64_t)(start + 12.0 * kTpm)) {
                printf("held outside its limits\n");
                exit(1);
            }
            at = held;
        }
        while (Latch(n) < (double)at) ++n;
        shownOn[k] = n;
        tracker.Submitted((uint32_t)(k + 1), at);
        // The statistics a little after the present: the last frame displayed.
        const double now = at + 0.3 * kTpm;
        for (int j = k; j >= 0 && j > k - 8; --j) {
            if (shownOn[j] * T > now) continue;                  // not yet
            if (j < k && shownOn[j + 1] == shownOn[j]) continue; // replaced before the refresh
            Stats s;
            s.presentCount = (uint32_t)(j + 1);
            s.presentRefresh = (uint32_t)shownOn[j];
            s.syncRefresh = (uint32_t)(now / T);
            while (noise.size() <= s.syncRefresh) noise.push_back(Uniform(d.clockNoiseMs));
            s.syncQpc = (int64_t)(s.syncRefresh * T + noise[s.syncRefresh] * kTpm);
            tracker.Read(s, (int64_t)now);
            break;
        }
        if (k >= d.frames && (int)(shownOn[k] - shownOn[k - d.frames]) != d.refreshes) {
            ++result.uneven;
            if (k >= 60 * 60) ++result.unevenLater;
        }
    }
    result.counters = tracker.counters;
    double lo, hi;
    result.band = tracker.Band(&lo, &hi);
    int frames, refreshes;
    tracker.Pattern(&frames, &refreshes);
    if (frames != d.frames || refreshes != d.refreshes) {
        printf("%.3f Hz: pattern %d in %d, expected %d in %d\n", d.hz, frames, refreshes,
               d.frames, d.refreshes);
        exit(1);
    }
    return result;
}

static int failures = 0;
// `most`: uneven frames allowed after the first minute, with the hold on.
static void Check(const char* name, const Display& d, int most, bool expectBand = true)
{
    const int seconds = 1200;
    const Result off = Run(d, false, seconds), on = Run(d, true, seconds);
    const bool ok = on.unevenLater <= most && on.band == expectBand &&
        on.counters.heldMostMs <= kWidestMs + kHysteresisMs + 0.01 && on.counters.odd == 0;
    printf("%-22s uneven: %5d without, %5d with (%4d after a minute, %4d allowed) | held %5u, "
           "avg %.2f ms, most %.2f ms | %s\n", name, off.uneven, on.uneven, on.unevenLater, most,
           on.counters.held, on.counters.held ? on.counters.heldMs / on.counters.held : 0.0,
           on.counters.heldMostMs, ok ? "ok" : "FAILED");
    if (!ok) ++failures;
}

int main()
{
    // The fewest uneven frames there can be is one each time the two clocks
    // drift a whole refresh apart: |hz * frames / refreshes - 60| a second
    // for each of the pattern's frames. The allowance is that and a little.
    Check("59.94 Hz", {59.94, 0.8, 0.3, 1, 1}, 80);
    Check("59.94 Hz composed", {59.94, 14.0, 0.5, 1, 1}, 80);
    Check("59.94 Hz, 1 ms wander", {59.94, 14.0, 1.0, 1, 1}, 90);
    Check("60.002 Hz", {60.002, 0.8, 0.3, 1, 1}, 10);
    Check("59.998 Hz", {59.998, 0.8, 0.3, 1, 1}, 10);
    Check("60.02 Hz", {60.02, 0.8, 0.3, 1, 1}, 30);
    Check("60.002 Hz, 1 ms wander", {60.002, 14.0, 1.0, 1, 1}, 15);
    Check("120.01 Hz", {120.01, 0.8, 0.3, 1, 2}, 16);
    Check("239.76 Hz", {239.76, 0.5, 0.2, 1, 4}, 290);
    Check("144 Hz", {144.0, 0.8, 0.3, 5, 12}, 0);
    Check("143.86 Hz", {143.86, 0.8, 0.3, 5, 12}, 850);
    Check("144.01 Hz composed", {144.01, 5.0, 0.4, 5, 12}, 70);
    Check("165 Hz", {165.0, 0.8, 0.3, 4, 11}, 2);
    Check("75.02 Hz", {75.02, 0.8, 0.3, 4, 5}, 100);
    // Frames that start unevenly, and refresh times that are a little off.
    Check("59.94 Hz, uneven starts", {59.94, 0.8, 0.3, 1, 1, 0.4, 0.2}, 110);
    // The compositor misses a refresh every ten seconds: two uneven frames
    // each, whatever is done (240 of them after the first minute).
    Check("59.94 Hz, missed refreshes", {59.94, 0.8, 0.3, 1, 1, 0.15, 0.03, 601}, 228 + 110);
    // Refresh times too far off to place a present by: nothing is held.
    {
        const Display d = {60.002, 0.8, 0.3, 1, 1, 0.15, 0.8};
        const Result on = Run(d, true, 600);
        if (on.counters.held || on.band) {
            printf("held %u presents by a clock that cannot be trusted\n", on.counters.held);
            ++failures;
        }
    }
    return failures ? 1 : 0;
}
'''


class DisplaySyncTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("g++"), "native g++ required")
    def test_presents_stay_clear_of_the_latch(self):
        with tempfile.TemporaryDirectory(prefix="display-sync-") as temporary:
            cpp = Path(temporary) / "test.cpp"
            executable = Path(temporary) / "test"
            cpp.write_text(HARNESS)
            subprocess.run(["g++", "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror",
                            "-I", str(ROOT / "UMVC3Hook/code"),
                            str(cpp), "-o", str(executable)], check=True)
            result = subprocess.run([str(executable)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_wired_into_the_present_path(self):
        code = ROOT / "UMVC3Hook/code"
        pacing = (code / "frame_pacing.cpp").read_text()
        self.assertIn("g_display.Guard(at, limit)", pacing)
        self.assertIn("!IsLaunchVsyncEnabled() && g_displayValid", pacing)
        # Without this flag the statistics are undefined.
        self.assertIn("behavior | kEnablePresentStats", (code / "d3d9ex.cpp").read_text())
        self.assertIn("FramePacing_LogGameSummary();", (code / "controller.cpp").read_text())


if __name__ == "__main__":
    unittest.main()
