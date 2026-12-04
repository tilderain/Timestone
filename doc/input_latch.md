# Sub-Frame Input Latching

Implemented in `UMVC3Hook/code/input_latch.cpp` (window arithmetic in
`input_latch_logic.h`, tested by `tools/test_input_latch.py`). Installed with
the gameplay hooks; Normal Launch stays native.

## Problem

The game reads every device once per frame, in `sPad::Pad::readPad`
(`0x140514B90`) and `sKeyboard::updateState` (`0x1406AA1B0`). A button pressed
and released between two reads was never seen, and a release-and-repress
between two reads looked like one continuous hold. Frames that arrive late
then early (resims, input waits) shorten the gap between reads but also leave
long ones, so this is not only a sub-16 ms problem.

## Rule

A frame window is every state an input held from the previous read up to this
one. With `p` the state the game was shown last frame:

```c
shown = (~p & anyDown) | (p & allDown);
```

An input that was up is shown down if it went down at any point in the
window; one that was down is shown up if it went up at any point. With no
pulse in the window this is the current state, so held inputs, and anything
slower than a frame, are unchanged. A pulse costs at most one frame of delay
for the transition after it, which otherwise would not have been seen at all.
Two presses that land in the same window are still shown together.

Applied to: XInput buttons including the D-pad, XInput triggers (digital at
the slot threshold `slot+0x1D`), DirectInput buttons 0..31, and keyboard keys.
Not applied to analog sticks or the DirectInput POV hat: those are still the
value read at the frame.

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

## Not replayed

A read more than 200 ms after the previous one (loading, focus loss) starts a
fresh window. A buffer overflow, a lost device, or more than 256 queued
events skips latching for that frame. None of these hooks run in resim:
`sPad`/`sKeyboard` are polled once per real frame by
`sMvc3Pad__stepFocusGated`. Rollback only sees the decoded result, like any
other local input.

## Log

`Input latch: XInput poller at 1 ms (<timer>)` at startup, `... input buffer on`
per DirectInput device, and `Input latch: <device> change inside one frame kept`
for the first 8 recoveries and every 256th after that.
