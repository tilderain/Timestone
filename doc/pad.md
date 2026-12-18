# Native Pad Input

**Status: Native reference with current-plugin notes. Live spot-check 2026-10-26.**
`sPad` performs hardware polling and produces game input masks. The rollback
timeline is applied later by `controller.cpp` at
`cChrInput__processFrameInput`; live `sPad` state is not authoritative history.

## Address Conventions

`sPad` embeds four hardware slots beginning at object offset `+0x58`, with
stride `0x2E0`:

```c
slotObject = sPad + 0x58 + slotIndex * 0x2E0;
```

Some native getters instead use offsets relative to the `sPad` object:

```c
currentButtons = *(uint32_t *)(sPad + 0x1BC + slotIndex * 0x2E0);
```

These identify the same field because `0x58 + 0x164 == 0x1BC`. Tables below
state which origin they use; older notes mixed these origins.

## `sPad` Layout

| Object offset | Verified role |
|---:|---|
| `+0x38` | Enables decoded XInput/DirectInput input; polling clears button state when disabled |
| `+0x40` | Previous millisecond timer sample |
| `+0x48` | Millisecond delta used by vibration/repeat processing |
| `+0x58` | First of four `0x2E0` hardware slots |
| `+0xBE0` | Vibration/capability-related global byte initialized by the constructor |
| `+0xBE2` | Keyboard mapping/configuration byte |
| `+0xBE3` | Deferred per-frame poll flag |
| `+0xBE8` | `IDirectInput8` interface pointer |
| `+0xBF0` | Four DirectInput device pointers |
| `+0xC20` | Keyboard blocking state consulted by keyboard readers |
| `+0xC30` | Keyboard blocking state consulted by the main input getter |

The constructor is `sPad__sPad_ctor` at `0x14050FBA0`; the singleton pointer is
at `0x140E174B8` and the getter is at `0x140001B00`.

## Slot Layout

Offsets in this table are relative to `slotObject` (`sPad+0x58+index*0x2E0`):

| Slot offset | Type | Verified role |
|---:|---|---|
| `+0x08` | byte | Device-active/present state |
| `+0x09` | byte | Device readiness/state byte |
| `+0x0A` | byte | Slot index |
| `+0x0B` | byte | Device kind: 0 triggers detection, 2 is DirectInput, other active kinds use XInput |
| `+0x10` | `uint32_t` | Detection capability/selection flags |
| `+0x18` | `uint32_t` | XInput or DirectInput device index |
| `+0x1D` | byte | Trigger threshold |
| `+0x1E` | `int16_t` | Analog-stick threshold |
| `+0x164` | `uint32_t` | Current decoded buttons (`sPad+index*0x2E0+0x1BC`) |
| `+0x168` | `uint32_t` | Previous decoded buttons |
| `+0x16C` | `uint32_t` | Rising-edge buttons |
| `+0x170` | `uint32_t` | Falling-edge buttons |
| `+0x174` | `uint32_t` | Changed-button mask |
| `+0x178` | `uint32_t` | Repeat-button mask/state |
| `+0x17C..+0x188` | `int32_t[4]` | Raw right/left stick axes |
| `+0x18C/+0x18D` | bytes | Raw right/left trigger values |

## Hardware Polling

`sPad__perFrameUpdate` at `0x140514570` updates the global time delta and visits
all four slots. Active slots call `sPad__pollActiveDevice` at `0x140514B90`; a
successful poll then runs button/vibration post-processing.

`sPad__pollActiveDevice` dispatches by `slot+0x0B`:

- Kind 0 invokes rate-limited device redetection.
- Kind 2 polls an `IDirectInputDevice8`, reads a `0x110`-byte device state, and
  decodes it when `sPad+0x38` is enabled.
- Other active kinds call `XInputGetState` and decode the returned state when
  `sPad+0x38` is enabled.
- A successful hardware poll while `+0x38` is disabled clears
  `slot+0x164..+0x18F`.
- A failed poll closes/resets the slot handle.

Native redetection at `0x140514950` commonly assigns active XInput slots a kind
greater than 3. Documentation should not claim that the poller checks exactly
kind 4; its native branch is `kind != 0 && kind != 2`.

## Sub-Frame Latching

Presses and releases between two `readPad` calls are kept by
[input latching](input_latch.md): XInput state is adjusted in the
`cnvX360Pad` hook from a 1 kHz poller, and DirectInput buttons in a
`cnvWinPad` hook from the device's event buffer, before the native decode.

## One Controller In Two Slots

`sPad__initJoyPad` (`0x140513F10`) enumerates DirectInput game controllers
with `sPad__enumDirectInputControllerCallback` (`0x140510070`). While
`sPad.mXInput` is set, the callback skips a device that
`sPad__isXInputDeviceViaWmi` (`0x140510220`) recognises: Microsoft's sample,
which lists `Win32_PNPEntity`, looks for `IG_` in the device id and compares
its `VID_`/`PID_` with the product GUID. Every failure in it (COM, the WMI
service, the 10 s `Next` timeout, ids that do not match) answers "not XInput",
and the controller is then opened as DirectInput as well: one slot of kind 4
and one of kind 2 for a single pad, with two different button layouts.

Natively that is invisible, because a player is read from one slot. The plugin
reads every slot in the lobby and in a netplay match, so the press arrived
twice (reported 2026-11-28: A in the lobby also pressed X, L in a match also
called an assist). `Pad_SlotIsXInputTwin` (controller.cpp) asks the DirectInput
device for its interface path (`GetProperty(DIPROP_GUIDANDPATH)`, vtable
`+0x28`) and leaves a slot whose path contains `ig_` out of `ReadAllPadSlots`,
`Native_ReadInput` and `FollowActivePad` while an XInput slot is open. The log
names each DirectInput device's path once (`Input: pad slot N is a DirectInput
device ...`). Not yet confirmed on the reporter's machine.

A wrapper that makes a virtual Xbox controller from another pad (DS4Windows,
Steam Input, Switch pad drivers) and leaves the pad visible gives two
separate devices, which no path tells apart. `NotePadPairs` (controller.cpp)
goes by behaviour: a DirectInput slot whose button presses come within a poll
of an XInput slot's 16 times running, with no XInput press alone in between,
is taken for the same controller and left out through the same check. Sticks
and triggers are not counted. Built 2026-12-16, not run.

## XInput Translation

`sPad__decodeXInputState_toButtons` at `0x1405111B0` converts XInput state into
the game's internal mask at `slot+0x164`:

| Internal bit | Verified XInput source |
|---:|---|
| `0x000001` | Back |
| `0x000002` | Left thumb |
| `0x000004` | Right thumb |
| `0x000008` | Start |
| `0x000010` | D-pad up |
| `0x000020` | D-pad right |
| `0x000040` | D-pad down |
| `0x000080` | D-pad left |
| `0x000100` | Left shoulder |
| `0x000200` | Right shoulder |
| `0x000400` | Left trigger above threshold |
| `0x000800` | Right trigger above threshold |
| `0x001000` | Y |
| `0x002000` | B |
| `0x004000` | A |
| `0x008000` | X |
| `0x010000/0x020000/0x040000/0x080000` | Left-stick up/right/down/left above threshold |
| `0x100000/0x200000/0x400000/0x800000` | Right-stick up/right/down/left above threshold |

It also stores the prior mask, derives rising/falling/change masks, and updates
repeat state.

## Game Input Getter

`sPad__getPlayerInput_withSOCDClean` at `0x1402B3700` accepts a slot index:

1. Indices above 3 return zero.
2. If the requested index equals the manager's player-0 mapping and keyboard
   input is not blocked at `sPad+0xC30`, it returns keyboard translation instead
   of the hardware slot.
3. Otherwise it reads
   `sPad + slotIndex * 0x2E0 + 0x1BC` and applies SOCD cleaning.

The keyboard and pad sources are alternatives in this native getter, not an
automatic OR. The choice is the byte at `sPad+0xC30` (0 keyboard, 1 pad),
maintained every frame by `0x1402B42C0`: a rising edge on the hardware slot
player 0 is mapped to sets it; any key trigger or mouse button clears it; with
no connected slot it is cleared. `cChrInput__buttonRemap` has the same gate
for player 0 (`sPad__isFocusOrMenuInput`, `0x1402B4170`): while the byte is 0
(and the pause byte `+0xC49` is 0) it ignores the pad mask it was given and
returns the keyboard's actions. So natively player 1's pad does nothing unless
it is on player 0's slot and the byte has flipped to 1.

In a netplay match the local player, host or client, is read by the plugin
instead (`ReadAllPadSlots` and `RemapLocalInput` in controller.cpp): decoded
buttons from all four hardware slots whose active and device-kind fields are
nonzero, SOCD applied once to the combined mask, remapped through the player's
own bindings with the source byte held on "pad" for player 0's remap, and the
keyboard's actions (a remap of nothing as player 0) added while the process is
foreground. It reads existing native poll results; it does not poll or
reacquire devices itself. This avoids assuming the local controller is in
hardware slot 0 or that the source byte is on "pad". Unused connected
controllers can contribute input too. Until 2026-11-26 only the client was
read this way; the host went through the native getter and gate (report of
2026-11-25: a player could play as P2 and not as P1 in the same session).
Offline routing is unchanged.

The result menu of a room match (`native_result.cpp`, `LocalRead`) goes
through the native menu getters (`0x1402B3B80` trigger, `0x1402B3950` repeat,
`0x1402B3700` held), pointing the local player's index at each slot in turn.
All three have the keyboard gate above, so for the player on index 0 every
pass was the keyboard while the byte was 0, and only a press on the slot the
byte follows set it (reported 2026-12-13: REMATCH only from the keyboard).
Since 2026-12-14 the byte is held on 1 for the slot passes and one more pass
with it on 0 reads the keyboard; the "return to the main menu?" pop-up picks
its slot from the held buttons the same way. Built, not run.

`0x1402B3950` is a related getter that reads object-relative `+0x1D0` instead of
`+0x1BC` and uses an alternate keyboard translator. Intro code that calls this
family should not be described as reading the same field without checking the
exact callee.

## SOCD Rules

The `0x1402B3700` getter applies these exact mask transformations in order:

```c
if ((input & 0x00080020) == 0x00080020) input &= ~0x00000020;
if ((input & 0x00020080) == 0x00020080) input &= ~0x00020000;
if ((input & 0x000000A0) == 0x000000A0) input &= ~0x00000020;
if ((input & 0x000A0000) == 0x000A0000) input &= ~0x00020000;
if ((input & 0x00040010) == 0x00040010) input &= ~0x00040000;
if ((input & 0x00010040) == 0x00010040) input &= ~0x00000040;
if ((input & 0x00000050) == 0x00000050) input &= ~0x00000040;
if ((input & 0x00050000) == 0x00050000) input &= ~0x00040000;
```

This resolves D-pad/analog cross-conflicts as well as conflicts within one
direction source. A short statement such as "left wins and up wins" omits half
of the tested combinations.

## Training Boot

The current training boot does not force every slot to kind 4 or synthesize a
connected player-2 device. `SetupPadToPlayerMapping` currently:

- Maps manager slots 0 and 1 to players 0 and 1, leaving slots 2 and 3
  unassigned.
- Clears keyboard-block bytes at `sPad+0xC20` and `sPad+0xC30`.
- On a netplay client, copies both resolved P1 gameplay binding tables to P2
  through the native `sGameConfig` setters before P2 input is transmitted.

That mapping does not outlive the match: back at the lobby or the main menu,
`ApplyPressStartState` (lobby_flow.cpp) clears players 2 to 4 again, the state
the press-start screen leaves. See
[the lobby notes](native_lobby_ui.md) for what the offline menus read from it.

Training boot must not call
`sPad__Map__resetDefaultTranslation @ 0x1405142A0` after startup. `sPad::PadSlot`
already calls it from its constructor. The function writes the fixed default
32-byte DirectInput translation table at map-relative `+0x118..+0x137` and
clears `+0x138..+0x13B`; calling it again can overwrite the player's loaded
physical-button assignments while leaving the higher-level `sGameConfig`
layout selection unchanged.

Comments showing forced player-2 active flags are disabled code and must not be
reported as current behavior.

## Rollback Boundary

Since 2026-12-16 the local player's input is read once a frame at the end of
`sKeyboard::move` (`0x1406A9D40`). `sMvc3Main::move` runs `sMain::move`, the
focus update, `sNetPad__processOnlineInput` (`0x140289C30`, which polls the
pads), the renderer's frame start, `sAction`'s step, then the moves of the
pad, mouse and keyboard systems, and only after those `sUnit`'s move, where
the characters process their input. `CaptureLocalInputAtPadRead`
(controller.cpp) reads every slot and the keyboard there, queues the result
for frame + delay and sends it. Before, the read was made where the first of
the local player's characters processed its input, so a frame in which none
did collected nothing whatever was held. A CPU-played team, the autotest and
the neutral frames a game starts on are still left to the character's read.

For a few hours the read was made right after the pad poll, at
`sNetPad__sendOnlineInputFrame` (`0x1402896E0`), which is where the game's own
netplay captures. The keyboard has not been read yet at that point: what was
captured was the frame before's keys, a frame of lag for every keyboard
player, and it was felt before it was found.

Since 2026-12-17, in netplay, the keyboard's move is made right after the pad
poll (`KeyboardInput_MoveEarly`, from the hook of
`sNetPad__processOnlineInput`), and the game's own call further down does
nothing that frame. The read and the send follow it there, and only then the
second look for the opponent's input and the correction it may make
(`Controller_ResolveInputAtFrameStart`), which used to come straight after
`sMain::move` and made every device's read late by what it took. The
correction cannot go later: the collision begin-frame, `sArea`'s move and
`sAction`'s step that follow are what a replayed tick starts with too. Other
readers of the keyboard between the two places see a key a frame sooner.
Offline nothing moves. Built, not run in the game.

The old way of both (the pad read and the timeline given inside the
`cChrInput__buttonRemap` hook) is still in `hkbuttonRemap` as a fallback,
marked `FALLBACK READ` and `FALLBACK GIVE` there with the conditions for
taking it out.

The timeline's input is given at the game's own network input read, also
since 2026-12-16. `cChrInput__processFrameInput` tests, at `0x14002E242`,
that the battle type is live online (3 or 9), that `g_sMvc3SyncPad` exists
and that its byte `+0xD10` is set, and then stores
`sNetPad__readBufferedInputForTeam` (`0x140289520`) into `mRawInput` at
`0x14002E277`, after the pad has been remapped and after the training and
replay branches, just before ability inversion, `mOrg`, facing and the pause
mask. The first 20 bytes of the test are replaced by a call to `NetInputRead`
(controller.cpp) and a jump to the store: it answers with the timeline's
input for a character of a netplay game, and otherwise does what the code
did. The same value is still returned from the `cChrInput__buttonRemap` hook
a few instructions earlier, as described below.

The game's ring behind that read is not used. It holds 16 bits a frame in two
120-slot rings (`+0xD18`, `+0xD20`; bit 15 stands for `0x100000`), chosen by
`sAgentSession`'s local slot, at a cursor (`+0xD34`, `+0xD38`) that only the
native sender (`sNetPad__tickInputSender`, `0x14028BC10`) advances; the read
itself counts calls at `+0xD3C`/`+0xD40`. The mod's battles are not live
online, the native session does not run (native_network_disable.md), and the
timeline's skip bit is bit 31. A CPU-played character returns before the
read, and so does a team `sReplay` is recording.

The game summary's `timeline to character` line checks the step after it:
how many local character reads were given their input there, and how many
were left with other buttons than given, took input without the timeline
being asked, or had held buttons masked by the game's pause rule.

`controller.cpp` hooks `cChrInput__processFrameInput` at `0x14002DD60` to scope
timeline ownership to the character currently being processed. A nested hook
on `cChrInput__buttonRemap` at `0x14002DA30` captures local input after physical
button bindings become logical actions and substitutes delayed or remote input
on the ordinary pad path. A second scoped hook at
`cChrInput__swapLRIfFaceLeft` (`0x14002E560`) enforces the timeline for native
action/CPU sources that bypass `buttonRemap`. The rest of native processing
remains authoritative for facing conversion, ability inversion, team state,
pause suppression, and final per-character fields. Re-simulation injects the
same canonical pre-facing logical values from snapshots.

The attached `uChrCpu` source reaches the first facing-conversion call with its
fresh logical mask at return site `0x14002DE57`. The owning peer captures that
specific value into the local timeline. Other calls that bypass `buttonRemap`
are substituted but not captured, preventing replay or special-state values
from becoming new network input.

The native function gates character input through
`cChrInput__isGameplayActive` at `0x14002DCE0`. Member 0 is accepted directly.
A reserve member is accepted only while eligible for a team transition, or
while native active/local-control rules select it. An ordinary on-screen assist
fails this gate after native processing clears its input. Because the timeline
hooks run only inside the native function after this gate, they cannot
repopulate an assist after its early return. The explicit predicate retained by
the outer hook protects the separate offline post-native autotest path.

The documented snapshot restore policy explicitly rewinds the embedded
`cChrInput` scalar payload at `cChr+0x21D8..+0x2737`. Its timer/counter arrays
and final input masks are pointer-free, but
packed pairs such as a zero previous mask followed by direction `2` can resemble
an aligned address to the generic character pointer guard.

"Rings" in older notes is legacy diagnostic terminology: the reviewed native
`0x14002E5A0` indexes hold/trigger ages and rapid-press counts by button bit.
Do not interpret packed diagnostic qwords as native pointer fields or as
16-entry `uint64_t` histories. See [the dash investigation](dash_resim_root_cause.md).

## Key Addresses

| Address | Function |
|---|---|
| `0x140001B00` | `sPad__getInstance` |
| `0x14002DA30` | `cChrInput__buttonRemap` |
| `0x14002DCE0` | `cChrInput__isGameplayActive` |
| `0x14002DD60` | `cChrInput__processFrameInput` |
| `0x14002E560` | `cChrInput__swapLRIfFaceLeft` |
| `0x1402B3700` | Main slot/keyboard getter with SOCD cleaning |
| `0x1402B3950` | Alternate slot/keyboard getter with SOCD cleaning |
| `0x14050FBA0` | `sPad` constructor |
| `0x1405111B0` | Decode XInput state to internal button mask |
| `0x1405142A0` | Initialize a pad translation map |
| `0x140514570` | Per-frame four-slot poll |
| `0x140514950` | Redetect a hardware slot |
| `0x140514B90` | Poll the active device for one slot |
