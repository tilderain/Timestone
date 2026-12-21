# Sub-Frame Input Latching

Implemented in `UMVC3Hook/code/input_latch.cpp` (window arithmetic in
`input_latch_logic.h`, tested by `tools/test_input_latch.py`). Installed with
the gameplay hooks; Normal Launch stays native.

## Problem

The game reads every device once per frame, in `sPad::Pad::readPad`
(`0x140514B90`) and `sKeyboard::updateState` (`0x1406AA1B0`). A button pressed
and released between two reads was never seen. Frames that arrive late
then early (resims, input waits) shorten the gap between reads but also leave
long ones, so this is not only a sub-16 ms problem.

## Rule

A frame window is every state an input held from the previous read up to this
one. With `p` the state the game was shown last frame:

```c
shown = (~p & anyDown) | (p & current);
```

An input that was up is shown down if it went down at any point in the
window, so a tap between two reads is kept. One that was down is shown as it
is at the read: let go and pressed again inside the window, it stays down,
as in the game without the latch. With no pulse in the window this is the
current state, so held inputs, and anything slower than a frame, are
unchanged. Two presses that land in the same window are still shown together.

Opposite directions: if the rule gives both of a pair (left and right, or up
and down) and the read has just one of them down, the held one is kept and
the tap dropped. What cleans up opposites afterwards (`ApplySOCD`, left and
up first; the game itself for the keyboard) does not know which is held, so a
2-8 ms blip of up would win over a held down, and a left tap over a held
right (180 times in the bucket of 2026-12-13, XInput alone). Both held at the
read, or neither, are left alone. Per device:

- XInput: the D-pad bits of the pad state.
- DirectInput pads: which buttons are directions is the device map's to say,
  so the game's own decode is asked (on a copy of the slot) what the buttons
  down now give and what each kept tap adds. Only on a read that has a kept
  tap. For the D-pad given by the hat or the axes, the mask of the read
  itself says what is held (`KeepDirections`).
- Keyboard: the keys bound to up, down, left and right, told to the latch by
  the controller on netplay frames (`InputLatch_SetDirectionKeys`); none
  before the first. A direction bound to Shift, Ctrl or Alt is not covered.

Input suggestions apply the same rule. The summary line `held direction kept
over an opposite tap` counts it per device.

Every device's window and the input check use one clock, the performance
counter. Since 2026-12-16 a read 25 ms or more after the last (`LateReadMs`)
keeps nothing of its window: what the paragraph below says of a second-long
freeze was true of a 50 ms one too, with buttons tapped in turn shown down
together and players reporting supers they had not asked for. A late read
shows what is held at it, as the game alone does; a tap made and let go
inside the freeze is lost, and two buttons pressed in turn and both still
held still arrive together. The summary's `resets>=25ms` counts them. What
follows is the cutoff as it was, and still is with `SliceLateReads=1`.

The cutoff for a stale window was 200 ms (`StaleWindowMs`). On the
coarse tick count it used to fire early: four presses in the bucket were lost
in stalls of 194.9 and 199.8 ms. A tap made and let go inside a longer freeze
is not shown. It was briefly 1 s (132 of 6,885 games in the bucket had a read
gap of 200 ms to 1 s), but such a tap is up to a second old when the game
resumes, and all the taps of one freeze land on the same frame: four attack
buttons mashed through it would be X-Factor.

Until 0.6.97 a release inside the window was kept too (`p & allDown`). A
tester's worn Xbox 360 pad showed why not: its buttons bounce (down 4 ms, up
6 ms, down; 40 times in 10 minutes of play, measured at 1 ms), and whenever a
read fell inside those 10 ms the game was shown press, release, press. That
is 60% of bounces at 60 reads a second, against none for the game alone. The
game summary's "let go and pressed again between two reads was kept as one
hold" counts what the rule now absorbs. Not covered: reads a few ms apart on
catch-up frames, which see a bounce as two presses with or without a latch.

A bounce at a release is taken out too (`ReleaseBlips`, 2026-12-16): a tap is
not kept on a button the game was shown down two reads ago and up at the
last. With a read between the release and the second contact, the rule above
showed a press nobody made, which the game alone would not (880 times in the
2,189 games of 0.6.103, 8,017 in 0.6.102's 13,033; 24 of 207 XInput installs
had one a game or more). Buttons, triggers and keys, not directions: a
direction tapped twice running is a dash. The summary counts them (`taps not
shown on any device`), and `within 30 ms of the same button being let go`
should now stay near zero.

Applied to: XInput buttons including the D-pad, XInput triggers (digital at
the slot threshold `slot+0x1D`), DirectInput buttons 0..31, the DirectInput
D-pad however the device gives it (POV hat, or axes its map reads as the
D-pad), keyboard keys, and the left stick's directions. The right stick is
still the value read at the frame.

The left stick is latched since 2026-12-16, on XInput and DirectInput pads: a
direction that went out and back between two reads is shown for that read
(`KeepStick`). A stick let go may swing past its centre, which would show as
a tap the other way, so a flick is not kept when the opposite direction was
held in either of the last two reads or inside the same window. In the
0.6.102 and 0.6.103 logs that was 18 to 40% of the flicks no read showed; the
rest, about 8,900 in 15,000 games, were from rest. XInput: the poller samples
the stick against the slot's threshold (`+0x1E`) and the axis is put past it
before the decode. DirectInput: added to the slot's mask after the decode,
with the D-pad's. Not known: how a stick resting near its threshold behaves.
The game summary's `left stick` line counts the directions reads showed, the
flicks kept and the ones not kept.

The DirectInput hat and axes have no button byte to set before the decode.
Their buffered changes are replayed through the game's own decode on a copy
of the slot (every hat change; up to 16 axis changes a window), which gives
every direction they held inside the window. After the real decode, a D-pad
direction that was in none of the two reads is added to the slot's mask as a
press: mask `+0x164`, pressed `+0x16C`, released `+0x170`, changed `+0x174`
and repeat `+0x178` are set as the decode would have set them. The next
decode finds it in the mask before and lets it go. In the 0.6.101 logs 188 of
9,998 direction presses on DirectInput pads (1.9%) were shown by no read;
59 of them on one DualShock 4's D-pad.

## Devices

**XInput** has no event queue. A poller thread calls `XInputGetState` from
`XINPUT1_3.dll` every 1 ms (high-resolution waitable timer, else
`timeBeginPeriod(1)`), only for users the game read in the last second, and it
sleeps on an event when none are in use. Connected pads cost about 2-3 µs per
call; empty users are never polled here (discovery stays in
`xinput_discovery.cpp`). Each user's window is one 64-bit word (buttons OR/AND,
trigger max/min) merged with a compare-exchange. The game thread, in the
existing `sPad::cnvX360Pad` hook (`0x1405111B0`), swaps it for a window seeded
with the state just read and adjusts the state before the native decode.

**DirectInput pads** (`sPad::cnvWinPad`, `0x1405108E0`) and **the keyboard**
use DirectInput's own event buffer: no thread. The game never sets
`DIPROP_BUFFERSIZE` (`sPad::initJoyPad` sets `c_dfDIJoystick2` and
`DISCL_BACKGROUND|DISCL_EXCLUSIVE` and nothing else), so the first
`GetDeviceData` returns `DIERR_NOTBUFFERED`. The device is then unacquired,
given a 128-event buffer, and reacquired once. Every frame after that,
`GetDeviceData` drains the transitions since the last read. Button *n* is
offset `0x30+n`; keyboard offsets are DIK codes mapped through the native
VK table at `sKeyboard+0x38`, and `p` is the native previous held set at
`sKeyboard+0x158`. The `updateState` hook also keeps the `keyboard_state`
timing that used to be a separate hook.

## A late read

When the game freezes for a few frames (it waits for the opponent's input, or
a rollback runs long) nothing reads the devices, and the next read's window
is several frames long. Until 2026-12-16 that window was shown whole, on one
frame: buttons pressed one after the other arrived together, and a direction
passed through was gone. A quarter circle and two buttons pressed in turn
across a freeze came out as one frame of down-forward with both buttons,
which with a little luck is a super nobody asked for. The game then plays
short frames to catch up, with nearly empty windows.

With `[Input] SliceLateReads=1` in `Timestone.ini` (off by default until it
has been played with: it shows input a few frames late; without it a
late read keeps nothing, see above), a read 25 ms or more after the last (`SliceGapMs`) whose window has
changes in it is cut at the frame boundaries it ran over (`BuildSlices`), and
the pieces are shown one a read, oldest first (`SliceQueue`): this read, then
the ones that follow, ahead of what is pressed meanwhile. What was pressed in
turn stays in turn. Input is late by as many reads as pieces wait, so:

- a piece in which nothing changed joins the one before it, so holding
  through a freeze makes one piece and nothing waits;
- a catch-up read (under 12 ms after the last) adds its window to the last
  piece waiting, so each one shortens the wait by a read;
- at most 4 pieces wait, and none for more than 12 reads: past either, the
  oldest are joined, which is the old behaviour for that part.

Where the times come from: the keyboard's and DirectInput buttons' events
carry DirectInput's stamp; for XInput the poller keeps each change of the
buttons and triggers with its time (64 a user). Not cut: the sticks, and a
DirectInput pad's hat and axes, which a late read still shows as before, so
on those devices a direction can run ahead of the buttons pressed with it.
The 200 ms cutoff below is unchanged. The game summary counts the late reads
with changes in them and the frames they ran over, whether the setting is on
or not. Built, not run in the game.

## Not replayed

A read 25 ms or more after the previous one (`LateReadMs`; 200 ms with
`SliceLateReads=1`) starts a fresh window: it shows what is held at it and
nothing of what came between. A buffer overflow, a lost device, or more than 256 queued
events skips latching for that frame. None of these hooks run in resim:
`sPad`/`sKeyboard` are polled once per real frame by
`sMvc3Pad__stepFocusGated`. Rollback only sees the decoded result, like any
other local input.

## Log

`Input latch: XInput poller at 1 ms (<timer>)` at startup, `... input buffer on`
per DirectInput device, and `Input latch: <device> change inside one frame kept`
for the first 8 recoveries and every 256th after that.

## Reading `Input check:` in Timestone.log

For a report, keep the log through the end of the match, the `.tsr`, and
the clip time, controller mode, bindings and intended command. Compare the
following checkpoints rather than treating a zero miss count as proof.

- **XInput:** sampled presses are transitions seen through the driver, not
  physical switch measurements. Shown edges count up-to-down changes at the
  latch output. Two taps between reads can yield one edge and one extra
  press. A release and re-press shown as one hold is a merge. The release
  bins describe measured gaps, not intent. Detail masks use XInput button
  bits plus LT/RT at bits 16/17. `frame` on a device line is the executing
  frame at observation, not necessarily the eventual delayed target.
- **Action pairs:** consecutive disjoint XInput face/shoulder/trigger press
  groups sampled up to 50 ms apart, by distance in pad reads. Zero means
  separate samples appeared together; a same-sample chord has no observed
  order. Groups missing a fresh edge or containing a collapsed press are
  excluded. Examples flag gaps >=8 ms landing together or <16 ms landing
  two or more reads apart. These are timing examples, not failed plinks:
  even steady 60 Hz reads can combine staggered buttons. Compare a clip and
  bindings against the replay before interpreting the player's intent.
- **Coverage:** a pending press has not yet reached the two-read deadline.
  Abandoned presses lost tracking during a gap or ring overflow. Neither
  is a confirmed loss. Read intervals pool all XInput users. Keyboard and
  DirectInput buttons use separate event counts. Do not add the all-device
  latch merge count to the XInput count; they overlap.
- **Releases (XInput):** a button the game had been shown down, sampled
  going up, is timed to the first read that shows it up. `not by the first
  read after` and the count of reads that showed an input down which was up
  at that read (and shown down the read before) should both be zero: the
  latch shows a held button as it is at the read. A release followed by a
  press before any read is a merged hold, not counted here. This is the pad's
  part only; the frame that plays the release is the input delay later.
  DirectInput pads and the keyboard are not timed.
- **D-pad:** intermediate diagonals were sampled between reads but shown at
  neither endpoint. Unsampled diagonals were shown without a matching sample.
  The masks use bit `1 << direction` (XInput down-right = 10, bit `0x400`).
  Neither proves a command should have succeeded. The poller and game read
  can overlap, so a sample near a boundary may fall in the adjacent window.
- **D-pad L+R (dash-block investigation):** Wedge reported getting hit while
  dash blocking. The old press counters couldn't catch a fast reversal where
  both directions reached the latch but `ApplySOCD` kept left. Check `right`
  first: the read ended on right or down/up-right, but the latch showed both
  horizontal directions without a sample containing both. This could suppress
  back when facing left. `left` is the mirrored case; `neutral` means neither
  horizontal direction remained held. `sampled overlap` counts reads where a
  sample did contain both. The counts refer to the pre-correction mask. The
  `held direction restored` line counts corrections including sampled overlap;
  don't add the two lines. The first eight non-overlap examples include the
  sampled direction bitset and raw/final D-pad nibbles. This is before slot
  merging and facing conversion; it cannot establish a failed block without
  the replay, facing and hit timing. It does not cover analog stick movement.
- **Scheduling:** compares the collected logical mask with the queued mask
  for frame + delay, then checks the first end-of-frame queue observation
  against the eventual record. Already advertised frames can win on a delay
  decrease. A delay increase can produce fill frames without a capture target.
- **Timeline:** compares local masks at resolution before facing conversion
  with the finalized frame record. Live counts frames; rollback counts reads.
  A frame without a read is unverified, not necessarily a drop. Startup and
  quiet intro frames are excluded. Details are capped; summaries are not.

These checks do not validate physical inputs absent from the driver, analog
motion, bindings, or the game's command and cancel rules.

## Sanitized text log

**Upload Log to Developers** in the Esc menu writes `Timestone.sanitized.log`
beside the log and sends that copy; **Open Timestone Log** opens the log
itself. The crash dialog asks before it sends the sanitized crash report.

`[Diagnostics] AutoUploadLogs` in `Timestone.ini` makes both automatic: with
it on, the sanitized log is sent when the game is closed and the sanitized
crash report when the game crashes, without asking each time. While the ini
holds no answer the lobby asks once each start (SEND LOGS or NO THANKS;
backing out leaves it unanswered); AUTO UPLOAD LOGS on the lobby's settings
screen changes it later.

Nothing leaves the machine unasked, and the log and the report themselves
are never sent.
Uploads go gzip-compressed to `logs.hero.rehab` (`tools/log_worker`) with the
mod's version and a random install ID kept in `Timestone.ini`
(`[Diagnostics] InstallId`), which is not derived from the Steam account.

The export keeps every line of the log and replaces only what says who or
where someone is:

- player names (`<name>`), wherever they appear, taken from the lines that
  name the opponent and from replay names; lobby names (`<lobby>`) and replay
  names (`<replay>`);
- Steam and lobby IDs (`<id1>`, `<id2>`, ...: the same ID gets the same
  number through the file, so who is who can still be followed);
- a path's folders, except the ones everybody has: Windows, Program Files,
  ProgramData, an account's AppData (`C:\Users\<user>\AppData\...`) and a
  Steam library from `steamapps\common` on. Elsewhere the folders become
  `<path>` and the file's own name stays;
- IP addresses (`<ip>`), the ping-location list and the command line.

Relay codes such as `ord#14` and `pop=ord` stay, and so do CPU, GPU and
controller names as the drivers give them. Review the
export before sharing: a name the log wrote somewhere without ever naming it
on a line of a known shape is not recognised.

A crash report gets the same treatment: `umvc3_crash.sanitized.log` is
written beside `umvc3_crash.log` and is the one the crash message names and
opens. Registers, stack words, memory dumps and the module list are unchanged.

For an existing file, including `Timestone.previous.log`, run from the repo:

```sh
g++ -std=c++20 -O2 -DSANITIZE_LOG_CLI UMVC3Hook/code/sanitize_log.cpp -o /tmp/sanitize-log
/tmp/sanitize-log < Timestone.previous.log > Timestone.previous.sanitized.log
```

Use a different output file. Oversized and NUL-containing lines are skipped.
A nonzero exit status means the log was empty or could not be read or written.
