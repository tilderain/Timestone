# Replays (Timestone's own)

**Status: recording, the REPLAYS screen and playback (pause, speeds, seeking
back and forward, takeover, the rollback test) built 2026-11-30. Compiled; the
file format and the playback controller are tested natively against a stand-in
game. Nothing here has run in the game.**

Not to be confused with the game's `sReplay` ([replay.md](replay.md)). Code:
`replay.cpp` / `replay.h`, the list screen in `lobby_ui_replays.cpp`. Tests:
`tools/test_replay.py`.

## What a replay is

The log a spectator is fed (see "Spectating" in
[native_lobby_ui.md](native_lobby_ui.md)): boot configuration, round seed,
opening characters, one final input pair per frame from the start-up barrier
on, the player's checksum every 60 frames. Playing one back means simulating
the game again from that, as a spectator does.

The log (`ReplayGame`, the two newest games) now lives in `replay.cpp`;
`spectate.cpp` uses it through `Replay_Games()`. There is one input buffer, not
two: the disk is one more reader of the log with its own cursor, like a
spectator link. `Spectate_RecGameStart` reserves five minutes of inputs so the
vector does not move during a match of ordinary length.

Every netplay match is logged now, not only room matches:
`FrameStepper_InitNetplay` calls `Spectate_RecBegin` for a session that is not
a spectator's. Only room members are ever fed from it.

## Files

`TimestoneReplays/` next to the plugin, one file per game:

    2026-11-30_21-04-17_NameA_vs_NameB_P1.tsr
    ..._P2_DESYNC.tsr     ..._P1_CRASH.tsr     ..._P1_DESYNC_CRASH.tsr

`P1`/`P2` is the side of the player who recorded it. While a game is being
written the file is `*.tsr.part`.

- `ReplayFileHeader`, 384 bytes, never packed: flags, plugin build and commit,
  start time, frame count, end reason, winner, desync and crash frames, seed,
  opening characters, delay and rollback of the recorder, set score before the
  game, `ReplayConfig`, both names. A browser needs nothing else.
- Chunks: type byte, 32-bit payload size, payload. Unknown types are skipped.
  `INPUTS`, `CHECKS`, `ROLLBACK`, `DESYNC`, `TAIL`, `CRASH`, `END`
  (`replay.h`).
- `REPLAY_FLAG_PACKED` (on: `kPacked` in `replay.cpp`): chunk numbers are
  varints and inputs are run-length coded per chunk. Off, every number is 32
  bits and every frame is written. The test's 5000 synthetic frames pack to
  under a third of the unpacked size.

Kept: the newest 500 ordinary replays and the newest 100 labelled ones
(`kKeepPlain`, `kKeepLabelled`), pruned on the writer thread at start-up and
after each file is closed.

## Recording

Game thread, per frame: `RecordSpectateFrames` appends the pair to the log
and calls `Replay_RecPump`. Once 60 final frames have gathered they are packed
into a chunk (with new checksums and rollback events) and queued. A writer
thread does all disk I/O. At the end of a game (`Spectate_RecRestart`,
`Spectate_RecSelectBegin`, `Spectate_RecEnd`) the rest is queued with an `END`
chunk, the header is rewritten and the file renamed.

- **Winner**: `sAction+0x114` at the result step (`hkStepResult8`).
- **Names and set score**: `Replay_SetMatchInfo`, from `BeginLaunch` and when
  the lobby counts a game. Outside a room: "Player 1" / "Player 2".
- **Desync**: `Rollback_NotifyDesyncTriggered` calls `Replay_RecDesync`: flag,
  frame, and both checksums of the 180 frames up to it
  (`Controller_GetChecksumPair`). Recording goes on.
- **Rollbacks** (for the planned faithful/bisect debugging): each
  `Rollback_ReSimulate` is logged as (restored frame, frames replayed), and
  each replayed frame whose remote input had been predicted wrongly as
  (frame, predicted, actual). These are this peer's own, so the two players'
  files of one game differ here.
- **A frame that left the input rings before it was logged** used to be
  logged as neutral silently. It still is, but the file is flagged
  `REPLAY_FLAG_INCOMPLETE` and a line is logged.

## Crashes and exits

- `HandleException` calls `Replay_OnCrash` after the crash report is written,
  inside `Exception_RunGuarded`. It takes the writer's locks (250 ms at most),
  writes what was queued and what the log holds past it, a `TAIL` chunk (the
  frames simulated but not final, with the inputs they were simulated with), a
  `CRASH` chunk (code, address, frame, whether a re-simulation was running and
  on which frame), `END`, and renames the file with `_CRASH`. It allocates
  nothing.
- `PrepareForGameExit` calls `Replay_Shutdown` first: the same path without
  the crash parts, so quitting mid-game leaves an "abandoned" replay.
- A `.part` file found at start-up (a crash the handler never saw, or a
  killed process) is cut back to its last whole chunk and kept as a crash's
  with end reason `REPLAY_END_LOST`. One that another running instance is
  still writing cannot be opened exclusively and is left alone.

## The REPLAYS screen

Top menu, between TEAM SETUP and SETTINGS (`lobby_ui_replays.cpp`, drawn with
the lobby's canvas; `tools/lobby_preview` renders it as `replays.png`). One row
per file, newest first: when, length, both names with their three faces, the
winner, the stage, and DESYNC / CRASH / OTHER VERSION. Left and right filter
(all, desyncs, crashes). Confirm watches, X runs the rollback test, Y deletes.
The screen knows replays only through `ReplaySource` (lobby_ui.h), which
`lobby_flow.cpp` fills from the library in `replay.cpp`; headers are read when
the screen opens. Only from the top menu, never from inside a room.

## Playback

A replay is watched as a match is. `Replay_Open` loads the file,
`UpdateReplayLaunch` (lobby flow) puts its game in the log and boots it through
the spectator's path (`Spectate_StartLocal`: no room, no feed, ready at once).
From there every tick `Spectate_Next` asks `Replay_PlayNext` what to do, and
`SpectatorFrameStart` calls `Replay_PlayBeforeFrame` before a frame is played.
A crash's `TAIL` frames are played too, after the final ones.

- **Pause** is the game's own pause with nothing put up
  (`GameUI_SetBattlePaused`), so the battle keeps being drawn. Paused, left
  and right move one frame.
- **Speed**: 1x, 2x, 4x, 8x, as frames simulated ahead of each drawn one, the
  spectator's catch-up (`Rollback_ReSimulate` in the fight, undrawn live ticks
  before it).
- **Forward** five seconds: the same, eight frames a tick, to the frame.
- **Back** five seconds: the newest kept snapshot at or before the frame is
  restored (`Rollback_ReSimulate(key, key + 1)`), then forward from it. With
  none (the frame is before the fight, or snapshots are off) the game is
  restarted, as a spectator follows a rematch, and played forward from frame 0.
- **The bar** (`Replay_DrawOverlay`, ImGui, overlay thread): position, length,
  state, marks at the desync and crash frames, the pad's buttons.
- **The pad**: A pause, left/right back/forward, RB speed, LB 1x
  (`Replay_PlayControls`, read with the lobby's `Native_ReadInput` each game
  tick). Start opens the pause menu, which has Take Over Player 1 / 2, Restart
  Replay and Exit Replay; its requests are done by the game thread
  (`Replay_RequestMenuAction`).

### Kept snapshots

`rollback.h` has 16 slots past the snapshot ring (`ROLLBACK_PINNED`). A frame
pinned with `Rollback_PinFrame` is saved to and restored from its own slot and
stays until `Rollback_UnpinFrame`. Every open-coded `frame % ROLLBACK_WINDOW`
became `Rollback_SlotIndex(frame)`, which is that same modulo unless the frame
is pinned; nothing is pinned outside a replay, so a match's snapshots land
where they always did. The lease bits of `rollback_unit.cpp` are 32, which is
why there are 16 and not more.

The replay keeps the first frame of the fight, the frame a takeover began at,
and one per stretch of 256 frames. When those 14 are used up the stretches
double and each keeps its earlier snapshot: 512 apart past about a minute of
fight, 1024 past two. Going back therefore re-simulates up to that many frames
(at the roughly 2 ms a frame measured in August, up to one and two seconds).
More slots need the lease bits widened to 64.

A snapshot is trusted only as far as the recording goes: after going back, the
undrawn frames stop on the next recorded checksum, and if it differs the
snapshots are dropped for the rest of the viewing, the stretch is played again
from a restart, and a line is logged. A checksum that differs with no jump to
blame shows as "DOES NOT MATCH THE MATCH AS PLAYED".

### Takeover

From the pause menu. The team is played from every pad there is from the
frame the replay is on; the other team goes on as recorded and then stands
still. It works by writing what is pressed into the log's inputs
(`Replay_PlayRecordInput`, from `hkbuttonRemap`), so the frames can be gone
back over like any others; the team's recorded inputs from that frame on are
blanked first, and the players' checksums from there on are dropped. Retry
From Takeover goes back to the snapshot kept at that frame; Back To The Replay
puts the file's inputs and checksums back and stands on that frame. Snapshots
kept after a frame whose input changed are dropped. The frame the snapshot was
taken on is replayed from the log, so the pad starts one frame later.

### The rollback test

X on the list. For debugging a desync or a crash from the recording player's
side. The replay is played at 1x in the fight with every frame's snapshot in
the ring, as in the match. At each recorded rollback (restored frame S, live
frame N, with the inputs it corrected):

1. the checksum of the state is taken: the game got here on final inputs only;
2. the opponent's inputs of the corrected frames are set to what had been
   predicted and `Rollback_ReSimulate(S, N)` run: the frames as the player
   had simulated them;
3. the inputs are put back and `Rollback_ReSimulate(S, N)` run again: the
   correction;
4. the checksum is taken again and compared.

A difference is logged (`Replay: ROLLBACK TEST FAILED at frame ...`, with the
parts that differ) and counted on the bar: that restore did not undo its
frames, or the re-simulated frames do not match the live ones. A crash inside
a rollback happens here again if it is reproducible. Rollbacks that corrected
nothing, or began before the fight, are skipped. This is not the exact order
the player's machine ran things in (there the predicted frames were live
ticks); it tests each rollback against a clean state instead.

### As played

`ReplayMode::AsPlayed`, from the command line only (`-replay=<file>`): the
game as the recording player's machine ran it, guesses and rollbacks included,
with every frame's state traced to a file. For reproducing a desync:
[desync_repro.md](desync_repro.md).

## Not verified

Everything in the game. In particular:

- That files appear, and the crash and exit paths, on Windows and Proton.
- **Restoring a snapshot from far back.** Every restore until now went back
  at most 16 frames; a kept one may be minutes old. The checksum after it and
  the restart behind it are there because this may not hold.
- **What the kept snapshots hold on to.** Each keeps the shots and effects of
  its frame alive for the whole viewing (rollback_unit.md). Whether the game's
  heaps take 16 of them is not measured.
- Re-simulation's sound handling was written for a few frames: a jump may
  leave or cut sounds, and the music does not follow.
- The native pause without its notice, and whether paused ticks leave the
  game state alone (the waiting notice relies on the same).
- A spectator session booted from the top menu, outside a room.
- Takeover: that the taken team's pad is read where the hook expects
  (`ownerTeam == playerIndex`), and the result screen at the end of one.
- The crash path reads the recorder's state from whichever thread crashed.
- `tools/test_rollback_unit.py` does not compile against the current tree
  (with or without this work), so the slot change is covered by the build and
  by reading only.

## Next

- Run it. The first things to look at are in "Not verified".
- 64 lease bits, for snapshots closer together.
- Hitbox display and both players' inputs on screen (noted at the top of
  `replay.h`).
- Replays of matches watched as a spectator, and of offline matches.
