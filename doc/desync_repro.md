# Reproducing a desync from the players' replays

**Status: built 2026-12-15, in use since 2026-12-16. The as-played controller
and the tool's reading of replays and traces are tested natively
(`tools/test_replay.py`, `tools/test_desync_repro.py`). Run in the game on four
matches of the players' reports; what it found is at the end.**

A desync's replay (`*_DESYNC.tsr`, uploaded to the Discord channel) holds the
final inputs of both players, and the recording player's own rollbacks: each
frame restored, how many frames were replayed, and every input that had been
guessed wrongly with the guess ([replays.md](replays.md), "Recording"). That is
enough to run that player's game again as their machine ran it.

## The two runs

Both are the replay played through the spectator's path, every frame a live
tick, every frame's snapshot in the ring as in a match.

- **clean**: final inputs only, no rollback ever. The game a peer that never
  guessed wrong would have had.
- **as played** (`ReplayMode::AsPlayed`): each frame is first played live with
  the opponent's input the recorder had guessed, and each recorded rollback is
  run for real (`Rollback_ReSimulate`) with the game on the frame it happened
  on, after the inputs it corrected are put in. `-replay-rollbacks=A-B` keeps
  only those rollbacks; the frames of the others are right the first time.

If a restore or the re-simulation is what broke the recorder's game, the two
runs differ, on this machine, every time. If they never differ for either
player's file, the desync did not come from a rollback (state the two machines
did not share, or a tick that is not deterministic), and the clean run's
checksums against each player's recorded ones say which of them left it.

The rollback test (X on the REPLAYS screen) differs: it simulates the guessed
frames headless from a clean state and compares only the checksum right after.

## The trace

A run started from the command line writes `<replay>.<name>.trace`: one line
per simulated frame (`F frame L|R ...`, `R` for a frame replayed by a
rollback, so the last line of a frame is its final state), a line per rollback
(`R restored live`). `Controller_TraceState` writes the state with no address
in it: every character of both team lists (helpers and dormant ones too) with
position and life as floats, flags, action and RNG hash, both meters, the
global RNG, and every shot in `sShot`'s lists with its vtable and position.
The players' checksum only sums truncated positions, life, action ids and RNG
of characters, so a difference usually shows here long before it does there.

## Command line

    umvc3.exe -replay=<file> [-replay-mode=asplayed|clean|test|watch|catchup]
              [-replay-rollbacks=A-B] [-replay-name=<trace name>]
              [-replay-end=<frame>] [-replay-dump=<frame>] [-replay-exit]

The file is opened from the top menu once it stands idle (a notice or the
update offer holds it back until answered). `-replay-dump` forces snapdump
capture whatever `Timestone.ini` says and writes
`rollback_logs/repro/<replay>.<name>.f<frame>.usdp` with the 255 frames up to
that one. Without `-replay-exit` the replay is simply watched, with the bar.

## The tool

`tools/desync_repro.py` (files go to `rollback_logs/repro/` in the game folder;
the game is started through Steam, `steam -applaunch 357190`, unless
`--launch "<command>"` says otherwise, e.g. `--launch "wine umvc3.exe"`; a run
is over when its trace is, so a launcher that returns at once is fine):

    fetch <links>|-f <pasted text>   download; named <match>-g<n>_P<side>.tsr
    info                             no game run: both peers' recorded parts compared
    auto <P1.tsr> [<P2.tsr>]         clean + as played per file, compared (traces,
                                     and snapdumps of the 255 frames up to the
                                     desync; with --early, again at the first
                                     difference when that is earlier), and
                                     both against the recorded checksums
    bisect <file.tsr>                the first rollback the game differs with
    dump <file.tsr> <frame> [--rollbacks A-B]
                                     snapdumps of both runs, through
                                     compare_desync_dumps.py
    run / compare                    one run; two traces
    catchup [<files>]                each replay watched as a late spectator
                                     catches up on it (`-replay-mode=catchup`:
                                     a drawn frame, then eight re-simulated
                                     from its snapshot, to the end); says which
                                     crashed, stopped early, or logged a
                                     `GeneratorTail:` line or a differing check

A run takes the game's own time (a frame is a drawn frame): the match's length
plus the boot. Traces are reused unless `--rerun`.

Start with a game that had few rollbacks: `info` lists them per player.

## What it found (2026-12-16)

Four rollback faults, each fixed and checked with clean against as played on
`e4f95847c044e981-g22`, `5a95fda0bac42f9f-g9`, `a59fd3701b366546-g7` and
`c4275eaa79a339d4-g2` (366 rollbacks, no frame differing):

- sGameEffect's tracked array (+0x120) was not rewound: an effect a script had
  ended and replaced on an abandoned frame came back and stayed for good.
- An effect the snapshot cannot hold (`OwnedEffectGraph`) was not rewound but
  was replayed, and aged a frame for each frame replayed. A shot that ends
  with its callback effect (`uShot::mpCallbackEffect0`) ended that much early.
  Such effects are now left out of the replay.
- The effect stream (sEffect +0x3C) was one stream with a memory. Not rewound,
  it was off after any rollback; rewound, it was off whenever an effect left
  out of the replay had drawn from it. It has no memory now: each effect's
  update draws from a seed of the frame and the effect's own fields
  (`rollback_rng.cpp`).

Not a rollback fault, and not fixed: in both Frank West matches a helper
(`uZombie`) went back to stopped one frame earlier on the machine of the player
who did not own it. Its rollbacks, run as played, change nothing.

The trace also has `e=` (the effect stream's state at the end of the frame,
which may differ for one frame after a rollback and is reported apart) and a
`T <microseconds>` line after each rollback run.

## Not verified

- Everything in the game: the command-line open from the lobby, the trace, a
  recorded rollback run on a replay's live game, the forced snapdump.
- That a spectator's live tick leaves behind what a player's does. If the
  as-played run never differs where the players' did, this is the first doubt.
- A rollback is run in every step the recorder rolls back in (sAction step 2
  on: the players can move before the fight is called). One outside those is
  not run; its frames are played right the first time, it is counted as
  skipped in the trace's last line, and the tool says so.
- Bisecting assumes the game keeps differing once a rollback has broken it.
