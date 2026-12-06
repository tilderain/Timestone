"""How much rollback the netplay frame schedule of 2026-12-04 (33cdbab) saves.

Two simulated games play each other over a modelled connection on a virtual
clock (tools/simulate_input_timing.cpp). The frame schedule, time sync, the
start moment and the automatic delay are the production code, taken from the
source here; the rest is a model, described at the top of the simulator.

    python3 -m unittest tools.test_input_timing_simulation      # the checks
    python3 tools/test_input_timing_simulation.py --report      # the tables
"""

import concurrent.futures
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CODE = ROOT / "UMVC3Hook/code"

# The commit's four changes; all off is the game as it was before it. The
# second look at the frame's start (Controller_ResolveInputAtFrameStart) came
# the day after: AFTER is the commit alone, LOOK is with it. NOW is the game:
# the second look corrects earlier frames too, after the frame's start
# (Rollback_CorrectAtFrameStart). PLAIN is NOW without the wait before the
# decision, the order of a GGPO-style loop, which the game does not use.
CHANGES = ("decision_wait", "send_at_pad_read", "start_together", "bridge_wake")
BEFORE = {**dict.fromkeys(CHANGES, 0), "late_resolve": 0, "late_correct": 0}
AFTER = {**dict.fromkeys(CHANGES, 1), "late_resolve": 0, "late_correct": 0}
LOOK = {**AFTER, "late_resolve": 1}
NOW = {**LOOK, "late_correct": 1}
PLAIN = {**NOW, "decision_wait": 0}
SEEDS = 6


def block(source, marker):
    start = source.index(marker)
    opening = source.index("{", start)
    depth = 1
    end = opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


def extract(directory):
    """The production code the simulator is built around."""
    netplay = (CODE / "netplay.h").read_text()
    launch = (CODE / "LaunchMenu.cpp").read_text()
    controller = (CODE / "controller.cpp").read_text()
    shared = [
        re.search(r"^constexpr size_t NET_HISTORY_SIZE = \d+;$", netplay, re.M).group(0),
        "#pragma pack(push, 1)", block(netplay, "struct InputPacket {") + ";", "#pragma pack(pop)",
        *re.findall(r"^constexpr uint32_t INPUT_\w+\s*=.*$", netplay, re.M),
        re.search(r"^constexpr int32_t\s+kNetplayRollbackFrames = \d+;$",
                  (CODE / "controller.h").read_text(), re.M).group(0),
        block(launch, "struct AutomaticNetplaySettings {") + ";",
        block(launch, "static AutomaticNetplaySettings GetAutomaticNetplaySettings("),
    ]
    time_sync = controller[controller.index("static constexpr float TIMESYNC_SMOOTHING"):
                           controller.index("// Log the contents of a received input packet")]
    schedule = (CODE / "frame_schedule.cpp").read_text()
    peer = [
        time_sync.replace('extern "C" ', ""),
        block((CODE / "framestepper.cpp").read_text(), "static bool StartMomentReached()"),
        re.sub(r"^#include .*$", "", schedule, flags=re.M),
    ]
    (directory / "production_shared.inc").write_text("\n".join(shared) + "\n")
    (directory / "production_peer.inc").write_text("\n".join(peer) + "\n")


def build(directory):
    extract(directory)
    executable = directory / "simulate_input_timing"
    subprocess.run(["g++", "-std=c++20", "-O2", "-Wall", "-Wextra", "-Wno-unused-function",
                    "-Wno-unused-variable", f"-I{directory}",
                    str(ROOT / "tools/simulate_input_timing.cpp"), "-o", str(executable)], check=True)
    return executable


ADDED = ("frames", "rollbacks", "resimulated", "waits", "wait_ms", "late", "late_ms", "lead_ms",
         "margin_ms", "peers", "offset_ms", "offset_frames", "interval_error_ms", "intervals",
         "late_corrections", "late_correct_ms")


class Result:
    """Several games of one setting, added together."""

    def __init__(self, games):
        self.delay = games[0]["delay"]
        self.start_offset_ms = sum(game["start_offset_ms"] for game in games) / len(games)
        for part in ("first_5s", "after_5s", "all"):
            total = {key: sum(game[part][key] for game in games) for key in ADDED}
            total["deepest"] = max(game[part]["deepest"] for game in games)
            total["late_correct_max_ms"] = max(game[part]["late_correct_max_ms"] for game in games)
            setattr(self, part, Part(total))


class Part:
    def __init__(self, total):
        frames = max(total["frames"], 1)
        self.frames = total["frames"]
        self.rollbacks = total["rollbacks"]
        self.deepest = total["deepest"]
        self.waits = total["waits"]
        self.wait_ms = total["wait_ms"]
        self.resimulated = total["resimulated"]
        self.resim_percent = 100.0 * total["resimulated"] / frames  # as the game's summary line
        self.rollbacks_per_1000 = 1000.0 * total["rollbacks"] / frames
        self.depth = total["resimulated"] / max(total["rollbacks"], 1)
        self.late_per_1000 = 1000.0 * total["late"] / frames
        self.late_ms = total["late_ms"] / max(total["late"], 1)
        self.lead_ms = total["lead_ms"] / frames          # input decided this long before the frame
        self.margin_ms = total["margin_ms"] / total["peers"]
        self.offset_ms = total["offset_ms"] / max(total["offset_frames"], 1)
        self.interval_error_ms = total["interval_error_ms"] / max(total["intervals"], 1)
        # Corrections made after the frame's start (late_correct): how often,
        # and how long each put the frame's simulation off.
        self.late_corrections_per_1000 = 1000.0 * total["late_corrections"] / frames
        self.late_correct_ms = total["late_correct_ms"] / max(total["late_corrections"], 1)
        self.late_correct_max_ms = total["late_correct_max_ms"]


class Simulator:
    def __init__(self):
        self.directory = tempfile.TemporaryDirectory(prefix="input-timing-")
        self.executable = build(Path(self.directory.name))
        self.pool = concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 4)
        self.cache = {}

    def close(self):
        self.pool.shutdown()
        self.directory.cleanup()

    def game(self, settings):
        arguments = [f"{name}={value}" for name, value in settings]
        output = subprocess.run([str(self.executable), *arguments], check=True,
                                capture_output=True, text=True).stdout
        return json.loads(output)

    def start(self, seeds=SEEDS, **settings):
        """Queues the games of one setting; `run` with the same settings collects them."""
        key = (seeds, tuple(sorted(settings.items())))
        if key not in self.cache:
            self.cache[key] = [self.pool.submit(self.game, key[1] + (("seed", seed),))
                               for seed in range(1, seeds + 1)]
        return key

    def run(self, seeds=SEEDS, **settings):
        return Result([game.result() for game in self.cache[self.start(seeds, **settings)]])

    def pair(self, **settings):
        self.start(**BEFORE, **settings)
        self.start(**AFTER, **settings)
        return self.run(**BEFORE, **settings), self.run(**AFTER, **settings)


LATENCIES = (2, 5, 8, 12, 16, 20, 25, 30, 35, 40, 50, 60, 80, 100, 130)


@unittest.skipUnless(shutil.which("g++"), "native g++ required")
class InputTimingSimulationTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.simulator = Simulator()
        for latency in LATENCIES:  # all of it at once
            for changes in (BEFORE, AFTER):
                cls.simulator.start(**changes, latency=latency)

    @classmethod
    def tearDownClass(cls):
        cls.simulator.close()

    def test_input_is_decided_shortly_before_the_frame(self):
        before, after = self.simulator.pair(latency=20)
        # Before: a whole pacing wait ahead of the frame. After: the margin.
        self.assertGreater(before.after_5s.lead_ms, 10.0)
        self.assertLess(after.after_5s.lead_ms, 4.0)
        self.assertLess(after.after_5s.margin_ms, 4.0)

    def test_less_is_resimulated_over_the_range_of_connections(self):
        before = after = 0
        for latency in LATENCIES:
            was, now = self.simulator.pair(latency=latency)
            before += was.after_5s.resimulated
            after += now.after_5s.resimulated
            # Nowhere worse, give or take the difference between two sets of games.
            self.assertLessEqual(now.after_5s.resim_percent, was.after_5s.resim_percent + 1.0,
                                 f"{latency} ms one way")
        self.assertLess(after, before * 0.8)

    def test_second_look_takes_input_that_came_in_the_margin(self):
        hooks = (CODE / "rollback_hooks.cpp").read_text()
        move = block(hooks, "static void __fastcall hkMainMove(uint64_t main)")
        self.assertLess(move.index("FrameSchedule_WaitForDeadline(main)"),
                        move.index("Controller_ResolveInputAtFrameStart()"))
        for latency in LATENCIES:
            self.simulator.start(**LOOK, latency=latency)
        commit = now = 0
        for latency in LATENCIES:
            was = self.simulator.run(**AFTER, latency=latency).after_5s
            result = self.simulator.run(**LOOK, latency=latency).after_5s
            commit += was.resimulated
            now += result.resimulated
            self.assertLessEqual(result.resim_percent, was.resim_percent + 0.5, f"{latency} ms one way")
            self.assertLess(result.late_per_1000, was.late_per_1000 + 2.0, f"{latency} ms one way")
        self.assertLess(now, commit * 0.95)
        # 12 ms one way at one frame of delay: inside the margin.
        self.assertLess(self.simulator.run(**LOOK, latency=12).after_5s.resim_percent, 1.0)

    def test_second_look_corrects_earlier_frames_too(self):
        controller = (CODE / "controller.cpp").read_text()
        look = block(controller, 'extern "C" void Controller_ResolveInputAtFrameStart()')
        self.assertLess(look.index("RequestCorrection(conflict)"),
                        look.index("Rollback_CorrectAtFrameStart()"))
        # The frame's own input is settled after the correction has taken the
        # frame's snapshot again.
        self.assertLess(look.index("Rollback_CorrectAtFrameStart()"),
                        look.index("Rollback_UpdateSnapshotInputs("))
        hooks = (CODE / "rollback_hooks.cpp").read_text()
        correct = block(hooks, "bool Rollback_CorrectAtFrameStart()")
        for earlier, later in (("Rollback_ReSimulate(start, end)", "Rollback_SaveSnapshot(curFrame)"),
                               ("Rollback_SaveSnapshot(curFrame)", "ClearDeadUnitPointers()")):
            self.assertLess(correct.index(earlier), correct.index(later))
        latencies = (12, 20, 40, 80, 130)
        for latency in latencies:
            for changes in (LOOK, NOW, PLAIN):
                self.simulator.start(**changes, latency=latency)
        was = now = 0
        for latency in latencies:
            look_only = self.simulator.run(**LOOK, latency=latency).after_5s
            result = self.simulator.run(**NOW, latency=latency).after_5s
            was += look_only.resimulated
            now += result.resimulated
            self.assertEqual(look_only.late_corrections_per_1000, 0.0)
            # No more is played again than without it.
            self.assertLessEqual(result.resim_percent, look_only.resim_percent + 1.0, f"{latency} ms")
            # What is corrected after the start puts that frame off by a few ms.
            self.assertLess(result.late_correct_max_ms, 8.0, f"{latency} ms")
        self.assertLess(now, was * 0.95)

    def test_frames_still_start_on_time(self):
        for latency in LATENCIES:
            was, now = self.simulator.pair(latency=latency)
            # A correction that outlasts the margin starts its frame late.
            self.assertLess(now.after_5s.late_per_1000, was.after_5s.late_per_1000 + 15.0,
                            f"{latency} ms one way")
            self.assertLess(now.after_5s.interval_error_ms, 0.25, f"{latency} ms one way")

    def test_both_games_start_together(self):
        for latency in (20, 60, 100):
            was, now = self.simulator.pair(latency=latency)
            self.assertGreater(was.start_offset_ms, latency * 0.8)
            self.assertLess(now.start_offset_ms, 6.0)
            self.assertLess(now.first_5s.offset_ms, was.first_5s.offset_ms)


# ---------------------------------------------------------------------------
# The tables.
# ---------------------------------------------------------------------------
def table(title, header, rows):
    print(f"\n{title}")
    widths = [max(len(str(row[i])) for row in [header, *rows]) for i in range(len(header))]
    for row in [header, *rows]:
        print("  " + "  ".join(str(cell).rjust(width) for cell, width in zip(row, widths)).rstrip())


def report():
    simulator = Simulator()
    try:
        def sweep(title, part="after_5s", latencies=LATENCIES, **settings):
            for latency in latencies:
                for changes in (BEFORE, AFTER):
                    simulator.start(**changes, latency=latency, **settings)
            rows = []
            for latency in latencies:
                was, now = simulator.pair(latency=latency, **settings)
                a, b = getattr(was, part), getattr(now, part)
                rows.append((latency, was.delay,
                             f"{a.resim_percent:.1f}", f"{b.resim_percent:.1f}",
                             f"{a.rollbacks_per_1000:.0f}", f"{b.rollbacks_per_1000:.0f}",
                             f"{a.depth:.2f}", f"{b.depth:.2f}",
                             f"{a.lead_ms:.1f}", f"{b.lead_ms:.1f}", f"{b.margin_ms:.1f}",
                             f"{a.late_per_1000:.1f}", f"{b.late_per_1000:.1f}", f"{b.late_ms:.1f}",
                             f"{a.wait_ms / max(a.frames, 1) * 1000:.0f}",
                             f"{b.wait_ms / max(b.frames, 1) * 1000:.0f}"))
            table(title,
                  ("one way ms", "delay", "resim% was", "now", "rollbacks/1000f was", "now",
                   "depth was", "now", "decided ms before was", "now", "margin",
                   "late/1000f was", "now", "by ms", "wait ms/1000f was", "now"), rows)

        sweep("Direct connection, 1 ms jitter, automatic delay; after the first 5 s")
        sweep("The same through the Steam bridge", steam=1)
        sweep("5 ms jitter and 1% loss", jitter=5, loss=1)
        sweep("A 30 ms hitch on each side every 5 s", hitch_every=5)
        sweep("A one-sided route: 6 ms more one way than the other",
              latencies=(12, 20, 30, 50, 80), asymmetry=6)
        sweep("Corrections that cost twice as much (a slow PC)",
              cost_restore=0.8, cost_resim_frame=1.7, cost_decision=1.8)

        # Each change alone.
        latencies = (5, 12, 20, 35, 60, 100)
        variants = [("before", BEFORE)]
        variants += [(name + " only", {**BEFORE, name: 1}) for name in CHANGES]
        variants += [("all four", AFTER), ("and the second look", LOOK),
                     ("and its corrections", NOW)]
        for steam in (0, 1):
            for _, changes in variants:
                for latency in latencies:
                    simulator.start(**changes, latency=latency, steam=steam)
            rows = [(name, *(f"{simulator.run(**changes, latency=latency, steam=steam).after_5s.resim_percent:.1f}"
                             for latency in latencies)) for name, changes in variants]
            table(f"Each change alone, resim% after the first 5 s, {'Steam' if steam else 'direct'}",
                  ("", *(f"{latency} ms" for latency in latencies)), rows)

        # Corrections at the frame's start.
        latencies = (5, 12, 20, 30, 40, 60, 80, 100, 130)
        variants = (("second look, own input only", LOOK), ("and corrections (the game)", NOW),
                    ("the same, no wait before the decision", PLAIN))
        for slow, costs in ((False, {}), (True, dict(cost_restore=0.8, cost_resim_frame=1.7,
                                                      cost_decision=1.8))):
            for _, changes in variants:
                for latency in latencies:
                    simulator.start(**changes, latency=latency, **costs)
            rows = []
            for name, changes in variants:
                for latency in latencies:
                    result = simulator.run(**changes, latency=latency, **costs).after_5s
                    rows.append((name, latency, f"{result.resim_percent:.1f}",
                                 f"{result.rollbacks_per_1000:.0f}", f"{result.depth:.2f}",
                                 f"{result.late_corrections_per_1000:.0f}",
                                 f"{result.late_correct_ms:.1f}", f"{result.late_correct_max_ms:.1f}",
                                 f"{result.margin_ms:.1f}"))
                rows.append(("",) * 9)
            table("The second look corrects earlier frames too"
                  + (", corrections that cost twice as much" if slow else ""),
                  ("", "one way ms", "resim%", "rollbacks/1000f", "depth",
                   "after the start/1000f", "each ms", "longest ms", "margin"), rows[:-1])

        # The start.
        latencies = (10, 20, 40, 60, 100)
        variants = (("before", BEFORE), ("start_together only", {**BEFORE, "start_together": 1}),
                    ("all four", AFTER))
        for _, changes in variants:
            for latency in latencies:
                simulator.start(**changes, latency=latency)
        rows = []
        for name, changes in variants:
            for latency in latencies:
                result = simulator.run(**changes, latency=latency)
                rows.append((name, latency, f"{result.start_offset_ms:.1f}",
                             f"{result.first_5s.offset_ms:.1f}", f"{result.after_5s.offset_ms:.1f}",
                             f"{result.first_5s.resim_percent:.1f}", result.first_5s.deepest))
            rows.append(("",) * 7)
        table("The start of a game",
              ("", "one way ms", "start apart ms", "apart in first 5 s", "after", "resim% first 5 s",
               "deepest"), rows[:-1])
    finally:
        simulator.close()


if __name__ == "__main__":
    if "--report" in sys.argv:
        report()
    else:
        unittest.main()
