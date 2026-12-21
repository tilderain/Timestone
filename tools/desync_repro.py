#!/usr/bin/env python3
"""Reproduce a netplay desync on this machine from the players' replays.

See doc/desync_repro.md. In short:

    tools/desync_repro.py fetch <links...>      # the Discord links, into the game folder
    tools/desync_repro.py info                  # what the files alone say
    tools/desync_repro.py auto <replay.tsr>     # clean run, as-played run, compared
    tools/desync_repro.py bisect <replay.tsr>   # which rollback does it
    tools/desync_repro.py dump <replay.tsr> <frame>   # snapdumps of both runs, compared

A run is the game started with -replay=<file>: it plays the replay and writes
every frame's state next to it as <file>.<name>.trace.
"""
import argparse
import collections
import concurrent.futures
import os
import re
import shlex
import struct
import subprocess
import sys
import time
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_GAME = ROOT.parent / "ULTIMATE MARVEL VS. CAPCOM 3"
REPRO = "rollback_logs/repro"  # in the game folder: replays, traces and snapdumps

CHARACTERS = [
    "None", "Ryu", "Chun-Li", "Akuma", "Chris", "Wesker", "Viewtiful Joe", "Dante", "Trish",
    "Frank West", "Spencer", "Arthur", "Amaterasu", "Zero", "Tron", "Morrigan", "Hsien-Ko",
    "Felicia", "C. Viper", "Haggar", "Jill", "Strider", "Vergil", "Phoenix Wright", "Firebrand",
    "Nemesis", "Spider-Man", "Captain America", "Wolverine", "Magneto", "Hulk", "She-Hulk",
    "Taskmaster", "Iron Man", "Thor", "Dr. Doom", "Phoenix", "Shuma-Gorath", "MODOK", "Dormammu",
    "Deadpool", "Storm", "Super-Skrull", "Sentinel", "X-23", "Nova", "Rocket Raccoon",
    "Ghost Rider", "Iron Fist", "Dr. Strange", "Hawkeye", "Galactus",
]
PARTS = ["position", "life", "action", "rng"]


# --- The replay file (replay.h) ------------------------------------------------------
class Reader:
    def __init__(self, data, packed):
        self.data, self.at, self.packed = data, 0, packed

    def byte(self):
        value = self.data[self.at]
        self.at += 1
        return value

    def num(self):
        if not self.packed:
            value = struct.unpack_from("<I", self.data, self.at)[0]
            self.at += 4
            return value
        value = shift = 0
        while True:
            byte = self.byte()
            value |= (byte & 0x7F) << shift
            shift += 7
            if not byte & 0x80:
                return value & 0xFFFFFFFF

    def more(self):
        return self.at < len(self.data)


Check = collections.namedtuple("Check", "frame checksum parts rng")
Rollback = collections.namedtuple("Rollback", "index start live wrong")  # wrong: (frame, used, actual)


class Replay:
    def __init__(self, path):
        self.path = Path(path)
        data = self.path.read_bytes()
        if data[:4] != b"TSRP":
            raise ValueError(f"{path} is not a replay")
        head = "<4sHHI24s16sQiiiII"
        (_, _, header_size, self.flags, build, _, _, self.frames, self.desync_frame, self.crash_frame,
         self.game_id, self.seed) = struct.unpack_from(head, data, 0)
        at = struct.calcsize(head)
        self.build = build.split(b"\0")[0].decode()
        self.side = data[at + 4]
        self.delay, self.rollback = data[at + 5], data[at + 6]
        at += 10
        self.chars = struct.unpack_from("<6i", data, at)
        self.assists = struct.unpack_from("<6i", data, at + 48)
        at += 72 + 10 + 8 + 2
        self.names = [data[at + i * 48:at + i * 48 + 48].split(b"\0")[0].decode("utf8", "replace")
                      for i in range(2)]
        self.match_id = struct.unpack_from("<Q", data, at + 96)[0]
        packed = bool(self.flags & 1)
        self.inputs, self.checks, self.desync_parts, self.desync_pairs = [], [], [], []
        events = []
        at = header_size
        while len(data) - at >= 5:
            kind, length = data[at], struct.unpack_from("<I", data, at + 1)[0]
            if length > len(data) - at - 5:
                break
            r = Reader(data[at + 5:at + 5 + length], packed)
            if kind == 1:
                r.num()
                count, read = r.num(), 0
                while read < count:
                    run, p1, p2 = r.num(), r.num(), r.num()
                    self.inputs.extend([(p1, p2)] * run)
                    read += run
            elif kind in (2, 8):
                while r.more():
                    frame, checksum = r.num(), r.num()
                    parts = tuple(r.num() for _ in range(4))
                    rng = tuple(r.num() for _ in range(6))
                    (self.checks if kind == 2 else self.desync_parts).append(
                        Check(frame, checksum, parts, rng))
            elif kind == 3:
                while r.more():
                    wrong, frame, used = r.byte(), r.num(), r.num()
                    events.append((wrong, frame, used, r.num() if wrong else 0))
            elif kind == 4:
                r.num()
                for _ in range(r.num()):
                    self.desync_pairs.append((r.num(), r.num(), r.num(), r.num()))
            at += 5 + length
        if not self.frames:
            self.frames = len(self.inputs)
        # As replay.cpp's BuildTestEvents: a rollback and the inputs it corrected.
        self.rollbacks = []
        for wrong, frame, used, actual in events:
            if not wrong:
                self.rollbacks.append(Rollback(len(self.rollbacks), frame, frame + used, []))
            elif self.rollbacks and self.rollbacks[-1].start <= frame < self.rollbacks[-1].live:
                self.rollbacks[-1].wrong.append((frame, used, actual))

    def team(self, index):
        return "/".join(self.character(index * 3 + slot) for slot in range(3))

    def character(self, member):
        number = self.chars[member]
        return CHARACTERS[number] if 0 <= number < len(CHARACTERS) else f"#{number}"

    def title(self):
        return (f"{self.match_id:016x}-g{self.game_id} {self.team(0)} vs {self.team(1)}, "
                f"build {self.build}, P{self.side + 1}'s file, desync at {self.desync_frame}, "
                f"{self.frames} frames, {len(self.rollbacks)} rollbacks"
                + (" | THE PLAYERS' CHARACTER FILES DIFFERED: this desync is expected"
                   if self.flags & 0x20 else ""))

    def last_rollback_before(self, frame):
        best = None
        for rollback in self.rollbacks:
            if rollback.live <= frame + 1:
                best = rollback
        return best


def describe_rollback(rollback):
    wrong = ", ".join(f"f{f} {used:X}->{actual:X}" for f, used, actual in rollback.wrong)
    return (f"rollback #{rollback.index}: restored frame {rollback.start}, replayed "
            f"{rollback.live - rollback.start} (game on frame {rollback.live}; {wrong or 'no input changed'})")


# --- What the files alone say ----------------------------------------------------------
def signed(a, b):
    return (a - b + 2**31) % 2**32 - 2**31


def signature(a, b, frame):
    """The first frame both peers' parts differ on, read for what kind of thing differs."""
    pa = {c.frame: c for c in a.desync_parts}
    pb = {c.frame: c for c in b.desync_parts}
    for f in sorted(set(pa) & set(pb)):
        if pa[f][1:] != pb[f][1:]:
            frame = f
            break
    else:
        return None, "the two files' parts never differ"
    x, y = pa[frame], pb[frame]
    delta = [signed(x.parts[i], y.parts[i]) for i in range(4)]
    members = [i for i in range(6) if x.rng[i] != y.rng[i]]
    names = [f"{a.character(i)} (P{i // 3 + 1})" for i in members]
    text = ", ".join(f"{PARTS[i]} {delta[i]:+d}" for i in range(3) if delta[i])
    if delta[3] and not members:
        text += ", rng sum differs but no team member's does"
    if members:
        text += ", rng of " + ", ".join(names)
    if abs(delta[1]) >= 1000 and delta[2] and not members:
        kind = "a character counted on one side only (a helper awake on one, dormant on the other?)"
    elif delta[0] and not delta[1] and not delta[2]:
        kind = "position only" + (" with RNG" if members else "")
    else:
        kind = "position and action" if delta[0] and delta[2] and not delta[1] else "mixed"
    return frame, f"{kind}: {text}"


def command_info(args):
    files = collect(args.files, args.game)
    groups = collections.defaultdict(list)
    for path in files:
        try:
            replay = Replay(path)
        except (ValueError, struct.error, IndexError) as error:
            print(f"{path}: {error}")
            continue
        groups[(replay.match_id, replay.game_id) if replay.match_id else path].append(replay)
    for replays in groups.values():
        first = replays[0]
        print(f"{first.match_id:016x}-g{first.game_id}  {first.team(0)} vs {first.team(1)}  "
              f"build {first.build}  desync at {first.desync_frame} of {first.frames}")
        for replay in replays:
            last = replay.last_rollback_before(replay.desync_frame)
            print(f"    P{replay.side + 1}: {replay.path.name}: {len(replay.rollbacks)} rollbacks"
                  + (f", the last before the desync at frame {last.live}" if last else ""))
        if any(replay.flags & 0x20 for replay in replays):
            print("    THE PLAYERS' CHARACTER FILES DIFFERED: this desync is expected")
        if len(replays) == 2:
            a, b = replays
            n = min(len(a.inputs), len(b.inputs))
            bad = [i for i in range(n) if a.inputs[i] != b.inputs[i]]
            if bad:
                print(f"    THE TWO FILES' INPUTS DIFFER from frame {bad[0]} ({len(bad)} frames)")
            frame, text = signature(a, b, a.desync_frame)
            print(f"    first difference at {frame}: {text}")
    return 0


def collect(arguments, game):
    """Replay files from the arguments: files, folders, or everything fetched."""
    paths = []
    for argument in arguments or [str(Path(game) / REPRO)]:
        path = Path(argument)
        paths.extend(sorted(path.glob("*.tsr")) if path.is_dir() else [path])
    return paths


# --- Fetching ----------------------------------------------------------------------------
def command_fetch(args):
    out = Path(args.game) / REPRO
    out.mkdir(parents=True, exist_ok=True)
    text = " ".join(args.links)
    if args.file:
        text += " " + Path(args.file).read_text()
    links = re.findall(r"https?://[^\s<>`]+\.tsr(?:\.gz)?\?sig=[0-9a-f]+", text)
    if not links:
        print("no replay links found")
        return 1
    for link in links:
        request = urllib.request.Request(link, headers={"User-Agent": "desync_repro"})
        try:
            data = urllib.request.urlopen(request, timeout=60).read()
        except OSError as error:
            print(f"{link}: {error}")
            continue
        if data[:2] == b"\x1f\x8b":
            import gzip
            data = gzip.decompress(data)
        temporary = out / "download.tmp"
        temporary.write_bytes(data)
        try:
            replay = Replay(temporary)
        except (ValueError, struct.error, IndexError) as error:
            print(f"{link}: {error}")
            temporary.unlink()
            continue
        name = f"{replay.match_id:016x}-g{replay.game_id}_P{replay.side + 1}.tsr"
        temporary.replace(out / name)
        print(f"{out / name}: {replay.title()}")
    return 0


# --- A run's trace -----------------------------------------------------------------------
class Trace:
    """Frame -> the state after it, as the tokens of its last line (a rollback
    writes a frame again). `shown` has the first: what was on screen."""

    def __init__(self, path):
        self.path = Path(path)
        self.final, self.shown, self.rollbacks, self.ended = {}, {}, [], False
        self.header = {}
        self.end = {}
        self.timings = []  # (frames replayed, microseconds) per rollback
        for line in self.path.read_text(errors="replace").splitlines():
            fields = line.split()
            if not fields:
                continue
            if fields[0] == "F" and len(fields) >= 4:
                frame = int(fields[1])
                state = fields[3:]
                self.final[frame] = state
                self.shown.setdefault(frame, state)
            elif fields[0] == "R" and len(fields) == 3:
                self.rollbacks.append((int(fields[1]), int(fields[2])))
            elif fields[0] == "T" and len(fields) == 2 and self.rollbacks:
                self.timings.append((self.rollbacks[-1][1] - self.rollbacks[-1][0], int(fields[1])))
            elif fields[0] == "H":
                self.header = dict(f.split("=", 1) for f in fields[1:] if "=" in f)
            elif fields[0] == "E":
                self.ended = True
                self.end = dict(f.split("=", 1) for f in fields[1:] if "=" in f)

    def checksum(self, frame):
        state = self.final.get(frame)
        if not state:
            return None
        values = dict(token.split("=", 1) for token in state[:2])
        return int(values["cs"], 16), tuple(int(v, 16) for v in values["p"].split(","))


def as_float(bits):
    return struct.unpack("<f", struct.pack("<I", int(bits, 16)))[0]


def tokens(state):
    """Key -> value; shots have no key of their own, so they are numbered per list."""
    out, shots = {}, collections.Counter()
    for token in state:
        key, _, value = token.partition("=")
        if key.startswith("s"):
            shots[key] += 1
            key = f"{key}#{shots[key]}"
        out[key] = value
    return out


def explain(key, a, b, replay):
    """One differing token in words."""
    if key.startswith("c"):
        team, place = key[1:].split(".")
        names = ["member", "parent", "flags", "x", "y", "z", "life", "action", "rng"]
        if a is None or b is None:
            have = a or b
            return (f"P{int(team) + 1} list place {place}: only in {'A' if a else 'B'} ({have})")
        va, vb = a.split(","), b.split(",")
        member = int(va[0])
        who = f"P{int(team) + 1} place {place}"
        if replay and 0 <= member < 3:
            who += f" {replay.character(int(team) * 3 + member)}"
        if va[1] == "1":
            who += " (helper)"
        diffs = []
        for name, x, y in zip(names, va, vb):
            if x == y:
                continue
            if name in ("x", "y", "z", "life"):
                diffs.append(f"{name} {as_float(x):.4f} / {as_float(y):.4f}")
            else:
                diffs.append(f"{name} {x} / {y}")
        return f"{who}: " + ", ".join(diffs)
    if key.startswith("s"):
        def shot(value):
            if value is None:
                return "none"
            vtable, x, y, z = value.split(",")
            return f"vtable +0x{vtable} at ({as_float(x):.2f}, {as_float(y):.2f}, {as_float(z):.2f})"
        return f"shot list {key[1:]}: {shot(a)} / {shot(b)}"
    if key == "m":
        fa, fb = a.split(","), b.split(",")
        return "meter: " + ", ".join(f"P{i + 1} {as_float(fa[i]):.1f} / {as_float(fb[i]):.1f}"
                                     for i in range(2) if fa[i] != fb[i])
    labels = {"g": "global RNG", "e": "effect RNG", "cs": "checksum", "p": "checksum parts",
              "v": "projection scale x,y"}
    return f"{labels.get(key, key)}: {a} / {b}"


# The effect stream's state at the end of a frame. It is seeded anew every
# tick (rollback_rng.cpp), so a difference here says only that the two ticks
# drew a different number of values outside any effect's update; it cannot
# reach the next frame. Counted apart, not as the game differing.
STREAM_ONLY = {"e", "v"}  # ...and "v": the projection's scales, the window's shape, not the game's


def first_difference(a, b):
    """The first frame two traces' final states differ on, and how; None when they never do."""
    common = sorted(set(a.final) & set(b.final))
    for frame in common:
        if a.final[frame] == b.final[frame]:
            continue
        ta, tb = tokens(a.final[frame]), tokens(b.final[frame])
        keys = [k for k in dict.fromkeys(list(ta) + list(tb)) if ta.get(k) != tb.get(k)]
        if set(keys) <= STREAM_ONLY:
            continue
        return frame, [(k, ta.get(k), tb.get(k)) for k in keys], len(common)
    return None, [], len(common)


def stream_only_frames(a, b):
    """Frames on which nothing but the effect stream's end state differs."""
    out = []
    for frame in sorted(set(a.final) & set(b.final)):
        if a.final[frame] != b.final[frame]:
            ta, tb = tokens(a.final[frame]), tokens(b.final[frame])
            if {k for k in set(ta) | set(tb) if ta.get(k) != tb.get(k)} <= STREAM_ONLY:
                out.append(frame)
    return out


def print_difference(label_a, a, label_b, b, replay):
    frame, diffs, compared = first_difference(a, b)
    stream = stream_only_frames(a, b)
    if stream:
        print(f"  (on {len(stream)} frames, first {stream[0]}, only the effect stream's end state or the "
              f"window's shape differs: neither is the game's state)")
    if frame is None:
        print(f"  {label_a} and {label_b}: the same on all {compared} frames both have")
        return None
    print(f"  {label_a} (A) and {label_b} (B) differ first after frame {frame}:")
    # The checksum's own tokens only repeat what the others say.
    real = [d for d in diffs if d[0] not in ("cs", "p")]
    for key, x, y in real[:12]:
        print(f"      {explain(key, x, y, replay)}")
    if len(real) > 12:
        print(f"      ... and {len(real) - 12} more")
    if not any(d[0] in ("cs", "p") for d in diffs):
        later = next((f for f in sorted(set(a.final) & set(b.final))
                      if f > frame and a.checksum(f) != b.checksum(f)), None)
        print(f"      (the players' checksum does not see this"
              + (f" until frame {later})" if later is not None else " on any frame traced)"))
    return frame


def against_opponent_totals(label, trace, replay):
    """With one player's file only: the opponent's whole checksum of the frames
    up to the desync is in it too (no parts). Says whether a run is the
    opponent's game."""
    pairs = [(frame, remote) for frame, valid, _, remote in replay.desync_pairs if valid & 2]
    if not pairs:
        return
    bad = [frame for frame, remote in pairs if trace.checksum(frame) and trace.checksum(frame)[0] != remote]
    seen = sum(1 for frame, _ in pairs if trace.checksum(frame))
    if not bad:
        print(f"  {label} vs the opponent's checksums in this file: all {seen} match")
    else:
        print(f"  {label} vs the opponent's checksums in this file: {seen - len(bad)} match, "
              f"{len(bad)} differ, first at frame {bad[0]}")


def against_recording(label, trace, replay, checks, what):
    """A run's checksums against those in a replay file. Frame numbering of the
    two could be one apart, so the fit that agrees best is the one reported."""
    best = None
    for shift in (0, 1, -1):
        good = bad = 0
        first_bad = None
        for check in checks:
            mine = trace.checksum(check.frame + shift)
            if mine is None:
                continue
            if mine[0] == check.checksum:
                good += 1
            else:
                bad += 1
                if first_bad is None:
                    first_bad = (check, mine)
        if best is None or good > best[1]:
            best = (shift, good, bad, first_bad)
    shift, good, bad, first_bad = best
    if good + bad == 0:
        print(f"  {label} vs {what}: no frame in common")
        return None
    note = f" (trace frame = recorded frame {shift:+d})" if shift else ""
    if not bad:
        print(f"  {label} vs {what}: all {good} checksums match{note}")
        return None
    check, mine = first_bad
    parts = ", ".join(f"{PARTS[i]} {signed(mine[1][i], check.parts[i]):+d}"
                      for i in range(4) if mine[1][i] != check.parts[i])
    print(f"  {label} vs {what}: {good} match, {bad} differ, first at frame {check.frame}{note}: {parts}")
    return check.frame


# --- Running the game ----------------------------------------------------------------------
def staged(replay_path, game):
    """The replay inside the game folder (the game is given a path relative to it)."""
    folder = Path(game) / REPRO
    folder.mkdir(parents=True, exist_ok=True)
    source = Path(replay_path).resolve()
    if not source.exists() and (folder / Path(replay_path).name).exists():
        source = (folder / Path(replay_path).name).resolve()  # a fetched one, by its name
    target = folder / source.name.replace(" ", "_")
    if source != target.resolve():
        target.write_bytes(source.read_bytes())
    return target


def run(args, replay_path, name, mode="asplayed", rollbacks=None, dump=None, end=None):
    """Plays the replay in the game and returns its trace. An existing trace
    of this build is reused unless --rerun."""
    target = staged(replay_path, args.game)
    trace_path = Path(f"{target}.{name}.trace")
    dump_path = dump_file(target, name, dump) if dump is not None else None
    if trace_path.exists() and not args.rerun and (dump_path is None or dump_path.exists()):
        trace = Trace(trace_path)
        if trace.ended and (end is None or trace.header.get("frames") == str(end)):
            print(f"  [{name}] reusing {trace_path.name} (--rerun to play it again)")
            return trace
    relative = f"{REPRO}/{target.name}".replace("/", "\\")
    command = [*shlex.split(args.launch), f"-replay={relative}", f"-replay-mode={mode}",
               f"-replay-name={name}"]
    if not args.keep_open:
        command.append("-replay-exit")
    if args.native_frustum:
        command.append("-replay-native-frustum")
    if rollbacks is not None:
        command.append(f"-replay-rollbacks={rollbacks[0]}-{rollbacks[1]}")
    if dump is not None:
        command.append(f"-replay-dump={dump}")
    if end is not None:
        command.append(f"-replay-end={end}")
    for stale in (trace_path, dump_path):
        if stale and stale.exists():
            stale.unlink()
    frames = end or Replay(target).frames
    limit = args.timeout or frames / 60 * 1.5 + 240
    print(f"  [{name}] {' '.join(command)}   (about {frames // 60 + 40} s)", flush=True)
    # The launcher may hand the game to something else and return at once
    # (Steam does), so the run is over when the trace is, not the launcher.
    output_path = Path(f"{target}.{name}.launch.log")
    started = time.monotonic()
    with open(output_path, "wb") as output:
        try:
            process = subprocess.Popen(command, cwd=args.game, stdout=output, stderr=subprocess.STDOUT)
        except OSError as error:
            print(f"  [{name}] could not start {command[0]}: {error} (--launch)")
            return None
        exited_at = None
        while True:
            time.sleep(1)
            elapsed = time.monotonic() - started
            if process.poll() is not None and exited_at is None:
                exited_at = elapsed
            if trace_path.exists() and trace_ended(trace_path):
                break
            # A launcher that is gone with no trace begun: the game is not coming.
            if exited_at is not None and not trace_path.exists() and elapsed - exited_at > 90:
                break
            if exited_at is not None and trace_path.exists() and \
                    time.time() - trace_path.stat().st_mtime > 60:
                break  # the game went away mid-replay
            if elapsed > limit:
                print(f"  [{name}] not finished within {limit:.0f} s; the game may be standing on "
                      "a notice in the lobby (answer it once and run again)")
                break
        if process.poll() is None and trace_path.exists() and trace_ended(trace_path):
            try:
                process.wait(timeout=20)
            except subprocess.TimeoutExpired:
                pass
    time.sleep(3)  # the game closes itself right after the trace's last line
    if not trace_path.exists():
        tail = output_path.read_text(errors="replace").strip().splitlines()[-8:]
        code = process.poll()
        print(f"  [{name}] no trace was written. The launcher "
              + (f"exited with {code} after {exited_at:.0f} s" if code is not None else "is still running")
              + f"; its output is in {output_path.name}" + (":" if tail else " (empty)."))
        for line in tail:
            print(f"      {line[:200]}")
        print(f"  [{name}] if the game did start, look for 'Replay:' in Timestone_replay_{name}.log; if it did "
              "not, give the way you start it with --launch (see --help)")
        return None
    trace = Trace(trace_path)
    if not trace.ended:
        print(f"  [{name}] the trace stops at frame {max(trace.final, default=-1)} (crash, or closed early)")
    if trace.timings:
        times = sorted(us for _, us in trace.timings)
        frames = sum(n for n, _ in trace.timings)
        print(f"  [{name}] {len(times)} rollbacks, {frames} frames replayed: {sum(times) / 1000 / frames:.2f} ms a "
              f"replayed frame; a rollback took {times[len(times) // 2] / 1000:.2f} ms at the median, "
              f"{times[int(len(times) * 0.95)] / 1000:.2f} ms at the 95th percentile, {times[-1] / 1000:.2f} ms at most")
    if int(trace.end.get("rollbacks_skipped", 0)):
        print(f"  [{name}] {trace.end['rollbacks_skipped']} of the recorder's rollbacks could not be run "
              "(outside the steps a replay re-simulates in); their frames were played right the first time")
    return trace


def trace_ended(path):
    with open(path, "rb") as file:
        file.seek(max(0, path.stat().st_size - 400))
        return b"\nE " in file.read()


def dump_file(replay_path, name, frame):
    return Path(f"{replay_path}.{name}.f{frame}.usdp")


def compare_dumps(replay, names, frame, clean_of=None):
    """The two runs' snapdumps through compare_desync_dumps.py: the first
    frame, region and field of the snapshot that differ. The clean run may be
    the other player's file's (`clean_of`): it is the same game."""
    dumps = [dump_file((clean_of or replay).path, names[0], frame),
             dump_file(replay.path, names[1], frame)]
    missing = [d.name for d in dumps if not d.exists()]
    if missing:
        print("  snapdump not written: " + ", ".join(missing))
        return 2
    print(f"Snapshots of frames {max(0, frame - 254)}..{frame}, {names[0]} (A) against {names[1]} (B):",
          flush=True)
    return subprocess.call([sys.executable, str(ROOT / "tools/compare_desync_dumps.py"),
                            str(dumps[0]), str(dumps[1]), "--same-seat", "--output",
                            str(replay.path) + f".{names[1]}.f{frame}.report.json"])


def command_run(args):
    if args.against:
        # A run already made, against both players' checksums in the file.
        replay = Replay(staged(args.replay, args.game))
        trace = Trace(f"{replay.path}.{args.against}.trace")
        against_recording(args.against, trace, replay, replay.checks + replay.desync_parts,
                          f"P{replay.side + 1}'s recording")
        against_opponent_totals(args.against, trace, replay)
        return 0
    name = args.name or (args.mode if args.rollbacks is None else f"rb{args.rollbacks[0]}-{args.rollbacks[1]}")
    trace = run(args, args.replay, name, args.mode, args.rollbacks, args.dump, args.end)
    return 0 if trace else 1


def report(args, replay, others, clean_of=None):
    """`clean_of`: the other player's file of the same game, whose clean run
    serves for this one too (the final inputs are the same)."""
    print(replay.title())
    # Both runs also keep a snapdump of the 255 frames up to the desync.
    dump = replay.desync_frame + 1 if 0 <= replay.desync_frame < replay.frames - 1 else None
    names = ("clean", f"asplayed_P{replay.side + 1}")
    clean = run(args, (clean_of or replay).path, names[0], "clean", dump=dump)
    played = run(args, replay.path, names[1], "asplayed", dump=dump)
    if not clean or not played:
        return
    print("Against the checksums in the files (every 60 frames, then each frame up to the desync):")
    for trace, label in ((clean, "clean"), (played, "as played")):
        against_recording(label, trace, replay, replay.checks + replay.desync_parts,
                          f"P{replay.side + 1}'s recording")
        for other in others:
            against_recording(label, trace, other, other.desync_parts, f"P{other.side + 1}'s recording")
        if not others:
            against_opponent_totals(label, trace, replay)
    print("Clean run against the run as played:")
    frame = print_difference("clean", clean, "as played", played, replay)
    if frame is not None:
        rollback = replay.last_rollback_before(frame)
        if rollback:
            print(f"  the last rollback before that: {describe_rollback(rollback)}")
        print(f"  REPRODUCED. Which rollback: tools/desync_repro.py bisect {replay.path.name}")
    else:
        print("  Not reproduced by this player's rollbacks: its game as played is the clean game.")
    # The snapshots hold far more than the trace, so they are compared even
    # where the traces agree.
    if dump is not None:
        compare_dumps(replay, names, dump, clean_of)
    if frame is not None and (dump is None or not dump - 254 <= frame <= dump) and not args.early:
        print(f"  (the first difference is before those frames; --early plays both runs again "
              f"with a snapdump at {frame + 2})")
    if args.early and frame is not None and (dump is None or not dump - 254 <= frame <= dump):
        # The first difference is outside that window: both runs again, up to it.
        early = frame + 2
        end = min(replay.frames, early + 30)
        again = ("clean_early", names[1] + "_early")
        print(f"The first difference is before those frames; both runs again with a snapdump at {early}:")
        if run(args, (clean_of or replay).path, again[0], "clean", dump=early, end=end) and \
                run(args, replay.path, again[1], "asplayed", dump=early, end=end):
            compare_dumps(replay, again, early, clean_of)


def same_game(a, b):
    frames = min(len(a.inputs), len(b.inputs))
    return (frames > max(a.desync_frame, b.desync_frame) + 1 and a.inputs[:frames] == b.inputs[:frames]
            and a.chars == b.chars and a.seed == b.seed)


def command_catchup(args):
    """Each replay watched as a late spectator catches up on it (a drawn frame,
    then eight re-simulated from its snapshot), and what the game's log said."""
    failed = 0
    for path in collect(args.replays, args.game):
        replay = Replay(path)
        print(replay.title())
        trace = run(args, path, "catchup", "catchup")
        log = Path(args.game) / "Timestone_replay_catchup.log"
        lines = log.read_text(errors="replace").splitlines() if log.exists() else []
        found = [line for line in lines if line.startswith(("GeneratorTail:", "Spectate: check")) and
                 ("GeneratorTail" in line or "DIFFERS" in line)]
        for line in found[:12]:
            print(f"      {line[:300]}")
        if trace is None or not trace.ended or found:
            failed += 1
            kept = Path(f"{replay.path}.catchup.log")
            if lines:
                kept.write_text("\n".join(lines) + "\n")
                print(f"  kept the game's log as {kept.name}")
        else:
            print("  played to its end, nothing reported")
    print(f"{failed} replay(s) crashed, stopped early or reported something")
    return 1 if failed else 0


def command_auto(args):
    replays = [Replay(staged(path, args.game)) for path in args.replays]
    if args.jobs > 1:
        # Every run the reports below will ask for, several games at a time;
        # the reports then find the traces already there.
        wanted = []
        for index, replay in enumerate(replays):
            dump = replay.desync_frame + 1 if 0 <= replay.desync_frame < replay.frames - 1 else None
            shared = any(r.match_id == replay.match_id and r.game_id == replay.game_id and
                         r.desync_frame == replay.desync_frame and same_game(r, replay)
                         for r in replays[:index])
            if not shared:
                wanted.append((replay.path, "clean", "clean", dump))
            wanted.append((replay.path, f"asplayed_P{replay.side + 1}", "asplayed", dump))

        def one(job):
            number, (path, name, mode, dump) = job
            time.sleep(number % args.jobs * 8)  # not all booting in the same second
            return run(args, path, name, mode, dump=dump)

        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            list(pool.map(one, enumerate(wanted)))
        args.rerun = False  # what was just played is not played again below
        print()
    for index, replay in enumerate(replays):
        # One clean run per game: the two players' files have the same final
        # inputs (as far as both go) and the same desync frame.
        same = next((r for r in replays[:index]
                     if r.match_id == replay.match_id and r.game_id == replay.game_id and
                     r.desync_frame == replay.desync_frame and same_game(r, replay)), None)
        others = [r for r in replays if r is not replay and r.match_id == replay.match_id and
                  r.game_id == replay.game_id]
        report(args, replay, others, same)
        print()
    return 0


def command_compare(args):
    replay = Replay(args.replay) if args.replay else None
    a, b = Trace(args.a), Trace(args.b)
    print_difference(Path(args.a).name, a, Path(args.b).name, b, replay)
    return 0


def command_bisect(args):
    replay = Replay(staged(args.replay, args.game))
    print(replay.title())
    clean = run(args, replay.path, "clean", "clean")
    full = run(args, replay.path, f"asplayed_P{replay.side + 1}", "asplayed")
    if not clean or not full:
        return 1
    frame, _, _ = first_difference(clean, full)
    if frame is None:
        print("  the run as played is the clean run: nothing to bisect")
        return 1
    # Nothing after the first difference can have caused it.
    candidates = [r for r in replay.rollbacks if r.live <= frame + 1]
    end = min(replay.frames, frame + 120)
    print(f"  differs first after frame {frame}; {len(candidates)} rollbacks happened by then")
    # The smallest k for which rollbacks 0..k alone already differ.
    low, high = 0, len(candidates) - 1
    while low < high:
        middle = (low + high) // 2
        trace = run(args, replay.path, f"rb0-{candidates[middle].index}", "asplayed",
                    (0, candidates[middle].index), end=end)
        if not trace:
            return 1
        differs, _, _ = first_difference(clean, trace)
        print(f"  rollbacks 0..{candidates[middle].index}: " +
              (f"differs after frame {differs}" if differs is not None else "same as clean"))
        if differs is not None:
            high = middle
        else:
            low = middle + 1
    guilty = candidates[low]
    print(f"  The first rollback the game differs with: {describe_rollback(guilty)}")
    alone = run(args, replay.path, f"rb{guilty.index}-{guilty.index}", "asplayed",
                (guilty.index, guilty.index), end=end)
    if alone:
        print("That rollback alone, against the clean run:")
        differs = print_difference("clean", clean, f"rollback #{guilty.index} alone", alone, replay)
        if differs is not None:
            # Right after the rollback, not where it first shows: the frames
            # before it are then the same in both runs, and those after it
            # hold what the restore left wrong.
            print(f"  Next: tools/desync_repro.py dump {replay.path.name} {guilty.live + 20} "
                  f"--rollbacks {guilty.index}-{guilty.index}")
    return 0


def command_dump(args):
    replay = Replay(staged(args.replay, args.game))
    rollbacks = args.rollbacks
    names = ("clean_dump", "asplayed_dump" if rollbacks is None else f"rb{rollbacks[0]}-{rollbacks[1]}_dump")
    end = min(replay.frames, args.frame + 30)
    for name, mode, selected in ((names[0], "clean", None), (names[1], "asplayed", rollbacks)):
        if not run(args, replay.path, name, mode, selected, dump=args.frame, end=end):
            return 1
    return compare_dumps(replay, names, args.frame)


def rollback_range(text):
    first, _, last = text.partition("-")
    return int(first), int(last or first)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--game", default=str(DEFAULT_GAME), help="the game folder")
    parser.add_argument("--launch", default="umvc3.exe" if os.name == "nt" else "steam -applaunch 357190",
                        help="the command that starts the game, run in the game folder; the "
                             "replay's arguments are added to it. Default: through Steam "
                             "('steam -applaunch 357190'). Plain Wine: --launch 'wine umvc3.exe'")
    parser.add_argument("--rerun", action="store_true", help="play again even where a trace exists")
    parser.add_argument("--keep-open", action="store_true", help="the game stays open at the end")
    parser.add_argument("--timeout", type=float, default=0, help="seconds a run may take")
    parser.add_argument("--native-frustum", action="store_true",
                        help="gameplay follows the window's shape, as before the 16:9 rule: to play a "
                             "replay as a player with an oddly shaped window had it")
    parser.add_argument("-j", "--jobs", type=int, default=1,
                        help="auto: this many copies of the game at a time (default 1)")
    commands = parser.add_subparsers(dest="command", required=True)

    sub = commands.add_parser("fetch", help="download replays from their links")
    sub.add_argument("links", nargs="*")
    sub.add_argument("-f", "--file", help="a text file with links in it (a pasted Discord channel)")
    sub.set_defaults(run=command_fetch)

    sub = commands.add_parser("info", help="what the files alone say; no game is run")
    sub.add_argument("files", nargs="*", help="replays or folders (default: everything fetched)")
    sub.set_defaults(run=command_info)

    sub = commands.add_parser("catchup", help="each replay as a late spectator catches up on it")
    sub.add_argument("replays", nargs="*", help="replays or folders (default: everything fetched)")
    sub.set_defaults(run=command_catchup)

    sub = commands.add_parser("run", help="one run of the game on a replay")
    sub.add_argument("replay")
    sub.add_argument("--mode", default="asplayed", choices=["asplayed", "clean", "test", "watch", "catchup"])
    sub.add_argument("--rollbacks", type=rollback_range, help="as played: only rollbacks FIRST-LAST")
    sub.add_argument("--dump", type=int, help="write a snapdump of the frames up to this one")
    sub.add_argument("--end", type=int, help="play no further than this frame")
    sub.add_argument("--name", help="of the trace (default: the mode)")
    sub.add_argument("--against", metavar="NAME",
                     help="no run: compare the trace of that name with the checksums in the file")
    sub.set_defaults(run=command_run)

    sub = commands.add_parser("auto", help="clean and as-played runs of each replay, compared")
    sub.add_argument("replays", nargs="+", help="one player's file, or both of one game")
    sub.add_argument("--early", action="store_true",
                     help="where the first difference is before the snapdump's 255 frames, play "
                          "both runs again with a snapdump there")
    sub.set_defaults(run=command_auto)

    sub = commands.add_parser("compare", help="two traces")
    sub.add_argument("a")
    sub.add_argument("b")
    sub.add_argument("--replay", help="names the characters")
    sub.set_defaults(run=command_compare)

    sub = commands.add_parser("bisect", help="find the rollback after which the game differs")
    sub.add_argument("replay")
    sub.set_defaults(run=command_bisect)

    sub = commands.add_parser("dump", help="snapdumps of the clean and as-played runs at a frame, compared")
    sub.add_argument("replay")
    sub.add_argument("frame", type=int)
    sub.add_argument("--rollbacks", type=rollback_range, help="as played: only rollbacks FIRST-LAST")
    sub.set_defaults(run=command_dump)

    args = parser.parse_args()
    if args.command not in ("info", "fetch", "compare") and not (Path(args.game) / "umvc3.exe").exists():
        parser.error(f"no umvc3.exe in {args.game} (--game)")
    return args.run(args)


if __name__ == "__main__":
    sys.exit(main())
