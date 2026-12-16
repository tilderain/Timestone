#!/usr/bin/env python3
"""The desync reproduction tool's reading of replays and traces (no game is run)."""
import contextlib
import io
import struct
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import desync_repro as tool


def bits(value):
    return f"{struct.unpack('<I', struct.pack('<f', value))[0]:08X}"


def replay_bytes(frames=300, side=0, desync=200):
    """An unpacked replay: Doom on point for P2, one rollback that corrected two frames."""
    header = struct.pack("<4sHHI24s16sQiiiII", b"TSRP", 1, 384, 4, b"0.6.102", b"abc", 0, frames,
                         desync, -1, 7, 0)
    header += bytes([0, 0, 1, 0xFF, side, 2, 8, 2, 0, 0])
    header += struct.pack("<6i", 18, 13, 35, 35, 5, 21) + bytes(48) + bytes(20)
    header += b"One".ljust(48, b"\0") + b"Two".ljust(48, b"\0") + struct.pack("<Q", 0xABCDEF)
    header = header.ljust(384, b"\0")

    def chunk(kind, payload):
        return bytes([kind]) + struct.pack("<I", len(payload)) + payload

    inputs = struct.pack("<II", 0, frames) + b"".join(
        struct.pack("<III", 1, f, 0x100 + f) for f in range(frames))
    rollbacks = b"".join([
        b"\0" + struct.pack("<II", 100, 3),
        b"\1" + struct.pack("<III", 100, 0xAA, 0x100 + 100),
        b"\1" + struct.pack("<III", 101, 0xAA, 0x100 + 101),
        b"\0" + struct.pack("<II", 150, 1),
    ])
    checks = b"".join(struct.pack("<12I", f, 1000 + f, f, 0, 0, 0, *range(6)) for f in (60, 120, 180))
    return header + chunk(1, inputs) + chunk(3, rollbacks) + chunk(2, checks)


def trace_text(frames, doom_x_from=None, shot_from=None):
    lines = ["H name=x frames=%d" % frames]
    for f in range(frames):
        x = 10.0 + f if doom_x_from is None or f < doom_x_from else 55.5
        line = (f"F {f} L cs={1000 + f:08X} p={f:08X},00000000,00000000,00000000 g=1 m=0,0 "
                f"c0.0=0,0,0,{bits(1.0)},0,0,{bits(9000.0)},1,5 "
                f"c1.0=0,0,0,{bits(x)},0,0,{bits(9000.0)},1,5")
        if shot_from is not None and f >= shot_from:
            line += f" s3=A1B2C0,{bits(2.0)},0,0"
        lines.append(line)
    lines.append("E frames=%d" % frames)
    return "\n".join(lines) + "\n"


class DesyncReproTest(unittest.TestCase):
    def setUp(self):
        self.folder = tempfile.TemporaryDirectory()
        self.path = Path(self.folder.name)
        (self.path / "a.tsr").write_bytes(replay_bytes())
        self.replay = tool.Replay(self.path / "a.tsr")

    def tearDown(self):
        self.folder.cleanup()

    def trace(self, name, **options):
        (self.path / name).write_text(trace_text(300, **options))
        return tool.Trace(self.path / name)

    def test_replay_is_read(self):
        replay = self.replay
        self.assertEqual((replay.frames, replay.desync_frame, replay.side, replay.game_id), (300, 200, 0, 7))
        self.assertEqual(replay.team(1), "Dr. Doom/Wesker/Strider")
        self.assertEqual(replay.match_id, 0xABCDEF)
        self.assertEqual(len(replay.inputs), 300)
        self.assertEqual(replay.inputs[5], (5, 0x105))
        self.assertEqual([(r.start, r.live, len(r.wrong)) for r in replay.rollbacks], [(100, 103, 2), (150, 151, 0)])
        self.assertEqual(replay.last_rollback_before(120).index, 0)
        self.assertEqual(replay.last_rollback_before(160).index, 1)
        self.assertEqual([c.frame for c in replay.checks], [60, 120, 180])

    def test_identical_traces_have_no_difference(self):
        frame, diffs, compared = tool.first_difference(self.trace("a"), self.trace("b"))
        self.assertIsNone(frame)
        self.assertEqual((diffs, compared), ([], 300))

    def test_first_difference_names_the_character(self):
        frame, diffs, _ = tool.first_difference(self.trace("a"), self.trace("b", doom_x_from=140))
        self.assertEqual(frame, 140)
        self.assertEqual([d[0] for d in diffs], ["c1.0"])
        text = tool.explain(*diffs[0], self.replay)
        self.assertIn("P2 place 0 Dr. Doom", text)
        self.assertIn("x 150.0000 / 55.5000", text)

    def test_a_shot_only_one_run_has(self):
        frame, diffs, _ = tool.first_difference(self.trace("a"), self.trace("b", shot_from=77))
        self.assertEqual(frame, 77)
        self.assertEqual(diffs[0][0], "s3#1")
        self.assertIn("none / vtable +0xA1B2C0 at (2.00", tool.explain(*diffs[0], self.replay))

    def test_a_rollback_rewrites_its_frames(self):
        text = trace_text(300).replace("E frames", "R 100 103\n" + "F 101 R cs=DEADBEEF p=1,2,3,4 g=1\nE frames")
        (self.path / "r").write_text(text)
        trace = tool.Trace(self.path / "r")
        self.assertEqual(trace.rollbacks, [(100, 103)])
        self.assertEqual(trace.checksum(101)[0], 0xDEADBEEF)
        self.assertTrue(trace.shown[101][0].startswith("cs=0000044D"))
        self.assertTrue(trace.ended)

    def test_checksums_against_the_recording(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertIsNone(tool.against_recording("clean", self.trace("a"), self.replay,
                                                      self.replay.checks, "P1"))
            bad = [tool.Check(120, 5, (130, 0, 0, 0), (0,) * 6)]
            self.assertEqual(tool.against_recording("clean", self.trace("a"), self.replay,
                                                    self.replay.checks[:1] + bad, "P1"), 120)
        self.assertIn("all 3 checksums match", out.getvalue())
        self.assertIn("position -10", out.getvalue())

    def test_signature_of_two_recordings(self):
        other = tool.Replay(self.path / "a.tsr")
        self.replay.desync_parts = [tool.Check(199, 1, (5, 5, 5, 5), (1,) * 6),
                                    tool.Check(200, 1, (905, 10005, 217, 9), (1,) * 6)]
        other.desync_parts = [tool.Check(199, 1, (5, 5, 5, 5), (1,) * 6),
                              tool.Check(200, 1, (5, 5, 5, 5), (1,) * 6)]
        frame, text = tool.signature(self.replay, other, 200)
        self.assertEqual(frame, 200)
        self.assertIn("counted on one side only", text)
        other.desync_parts[1] = tool.Check(200, 1, (900, 10005, 217, 9), (1, 1, 2, 1, 1, 1))
        self.assertIn("position only with RNG: position +5, rng of Dr. Doom (P1)",
                      tool.signature(self.replay, other, 200)[1])


if __name__ == "__main__":
    unittest.main()
