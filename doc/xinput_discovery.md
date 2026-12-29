# Asynchronous XInput Discovery

Implemented in `UMVC3Hook/code/xinput_discovery.cpp`. Enabled for mod gameplay
independently of backend diagnostics. Normal Launch disables the owned hooks and
signals the worker to stop. Startup before gameplay activation remains native.

## Native Evidence

Ghidra, `umvc3.exe.unpacked.exe`, port 8192, preferred base `0x140000000`:

- `sPad::redetectSlot` (`0x140514950`) limits attempts to 1000 ms per game slot,
  then scans up to four XInput user indices. Its call at `0x140514A29` reaches
  the `XInputGetState` delay-import thunk at `0x1409981C1`.
- Native discovery skips a user already owned by a slot with `slot+8 == 1`,
  `slot+0xB >= 4`, and matching user index at `slot+0x18`. The four slots start
  at `sPad+0x58`, stride `0x2E0`. The implementation preserves this exclusion.
- `sPad::queryXInputCaps` (`0x140514450`) has one recognized direct caller,
  discovery at `0x140514A5A`. Its call at `0x140514476` reaches the capabilities
  thunk at `0x1409981E5`, with flags `XINPUT_FLAG_GAMEPAD` (1). Native code maps
  the returned subtype/flags into slot fields, which we leave to the original.
- The imported module is `XINPUT1_3.dll` (string at `0x140BD4BD0`). The worker
  loads that same module and resolves its exports, not the game's hooked thunks.
- `sPad::Pad::readPad` calls discovery only for kind-zero slots. Active XInput
  reads use the state thunk separately; failure closes the native slot. The
  explicit `sPad::Pad::detect` path can also request a close/reopen of an
  occupied slot; that uncommon path retains synchronous native behavior.

## Behavior

Four gameplay-owned detours wrap redetection, the two game import thunks and
the XInput check of the DirectInput search.
The existing redetection/state timing hooks moved into this module to avoid
duplicate MinHook ownership. The existing capability-wrapper timing remains.

1. When an empty slot needs discovery, the game thread requests samples for
   unassigned XInput users. Repeated requests coalesce while pending.
2. Until every candidate has a fresh sample, return false from discovery without
   entering native discovery, changing its timer, or starting DirectInput fallback.
3. The worker performs state queries and, for successful state queries, capability
   queries. It holds no cache lock during either driver call and never accesses
   native game objects, memory layouts, or hook trampolines.
4. Once ready, the game thread calls original discovery with a thread-local
   snapshot. Its XInput calls read that snapshot. Slot selection, subtype
   conversion, buffer initialization, and DirectInput fallback remain native.
5. Outside that discovery scope, every state read calls original XInput with the
   caller's actual output pointer. Gameplay does not consume cached button state.
6. Failed live reads increment a per-user generation, invalidating old samples
   even if still within the one-second cache lifetime. Generation changes during
   a worker query also prevent consumption of that result.

The game thread uses a try-lock only. Publication contention defers discovery;
it never waits for the worker. Assigned users are excluded from ordinary
discovery requests, so this does not add repeated worker polls of active pads.
The underlying backend can still serialize queries across different users.

## Lifecycle And Failure

The worker starts during hook installation, but makes no controller queries
until mod gameplay requests discovery. All four hooks are created before any
are queued. Backend/event/thread initialization failures retain native behavior.
The ASI is pinned before worker creation. Stop only signals an atomic state and
event; it never joins a possibly blocked driver call under the loader lock.
An in-flight query can finish after Stop, but cannot access native objects or
freed MinHook trampolines. The event remains allocated for the process lifetime.

No timeout can cancel an arbitrary blocked XInput driver call safely. A stuck
worker delays new device discovery, not frame advancement. DirectInput/WMI
fallback and active XInput reads are still synchronous and can independently
stall. A hotplug can wait for cache expiry, worker completion, and native
redetection eligibility; this is not an instantaneous device-change mechanism.

## A user index outside 0..3 (2026-11-30)

A 0.6.11 crash capture of 2026-11-29 faulted in `XINPUT1_3.dll+0x8D64`
(version 9.18.944.0) in the middle of a netplay match, on the game thread,
under `sPad__pollActiveDevice` -> this module's state hook -> Steam's overlay.
That build of the library was disassembled: `+0x8D64` is the `rep movs` of a
16-byte copy, reached from `XInputGetState` (`+0x2ABA`) through the state
callback at `+0x4EC0`, whose destination is the caller's `pState`. The
destination was `0x12`: the overlay called `XInputGetState(0, 0x12)`. `rbx`,
which the state hook keeps the user index in across the call and which that
unoptimized library never touches, was `0x12` as well. The reading: the slot's
device index (`slot+0x18`) was 18, and the overlay's hook turned an index it
did not expect into the output pointer. The overlay was not disassembled, and
nothing in the plugin was found writing that field.

`ReadState` now answers a user index of 4 or more with
`ERROR_DEVICE_NOT_CONNECTED` and does not call down. The game closes a slot
whose poll fails and detects the controller again. The first eight times are
logged with what all four slots hold (`Input: a pad slot asked for XInput user
...`). Capability reads are left alone: native detection asks for user 4
whenever it found no controller, every second, without harm.

## DirectInput pads that are pulled and plugged in again (2026-12-08)

Reported: a PS4 pad that disconnects is not found again until the game is
restarted. Without Steam Input a DualShock 4 is a DirectInput device (no `IG_`).

`sPad::redetectSlot` searches DirectInput only while bit `0x10` is in the flags
it is given, and when `sPad::initJoyPad` finds nothing it clears that bit
(`0x140514AC8`) and stores the flags back in the slot (`slot+0x10`, i.e.
`sPad+0x68+index*0x2E0`, at `0x140514AD5`). `sPad::Pad::readPad` passes the
stored flags to the next attempt (`0x140514D03`). The constructor starts every
slot with `0x18` (`0x14050FD10`), so empty slots lose the bit at startup, and a
DirectInput pad's slot loses it on the first search after the pad is pulled.
From then on only XInput is looked for. The rest works: the close
(`0x1405106A0`) releases the device and clears its `sPad+0xBF0` entry, and
`initJoyPad` calls `EnumDevices(DI8DEVCLASS_GAMECTRL, DIEDFL_ATTACHEDONLY)`
every time. The vanilla game behaves the same, and Normal Launch is unchanged.

`sPad::Pad::readPad` (`0x140514B90`) redetects an empty slot only when every
slot below it has a device, so one slot searches at a time: the lowest empty
one. A search is dear. `initJoyPad` enumerates twice (flags `0x101`, then `1`
when the first pass chose nothing), and the callback (`0x140510070`) runs the
uncached WMI check of `0x140510220` for every controller each pass lists while
`sPad.mXInput` is set, all on the game thread.

So the bit is given back only when a joystick or gamepad that XInput does not
serve was plugged in (until 2026-12-21: when any was plugged or pulled), and
only to the slot that searches (changed 2026-12-10; the first version
listed on the game thread, counted every HID device and set the bit on every
empty slot, which left bits behind that fired a search later, when a higher
slot became the lowest empty one):

- The redetection hook, called for the lowest empty slot, asks the discovery
  worker at most once a second to list the raw input devices. The worker keeps
  the handles of the HID devices whose usage is generic desktop joystick (page
  1, usage 4) or gamepad (usage 5) and raises a flag when there is one that was
  not there last time and whose device path lacks `IG_`, the mark of an XInput
  pad. A headset, a mouse receiver or a keyboard changes nothing, and neither
  does a pad that was pulled.
  The listing is not on the game thread because Wine's `GetRawInputDeviceList`
  closes and reopens every mouse, keyboard and HID device when more than two
  seconds have passed (`win32u/rawinput.c`, `rawinput_update_device_list`, read
  in Proton 10).
- The next hook call takes the flag and puts `0x10` into the stored flags of
  the asking slot and into the call's own flags. Native searches DirectInput
  once and clears the bit again if nothing is found.
- When a search with the bit ends with the slot holding a DirectInput device
  (kind 2) and the list has another that no slot holds, the slot that is now
  the lowest empty one gets the bit as well, for a second pad plugged at the
  same moment.

With the worker unavailable (XInput backend failed to load) nothing lists and
the behaviour is the vanilla one. The log says `Input: controller rescan; pad
slot N looks for DirectInput pads again` (first 16 times). Mock-tested; not run
with a controller.

## XInput pads and the DirectInput search (2026-12-21)

Reported on 0.6.107: lag spikes when a second controller was plugged and pulled
in a match. The log has two freezes of 288-384 ms per pull, the second starting
one second after the first (the game's limit between attempts), none waiting for
the opponent and none resimulating. Both were DirectInput searches:

- The plug raised the list flag, so the empty slot got the bit. XInput filled
  the slot, the search was never made, and the bit stayed in the slot's flags.
  It was spent when the pad was pulled. A pad that is there from the start has
  the same bit from the constructor or from `Native_EnsurePadSlotsActive`.
- The pull changed the list, which gave the bit once more.

Now the hook clears the bit in every slot an XInput pad holds, and only a new
pad without `IG_` in its path raises the flag. The native search leaves `IG_`
devices out itself (`0x140510220`), so it could not have found one. When XInput
fills the slot that was to look for a new DirectInput pad, the next empty slot
gets the bit. The lobby's `XInputDiscovery_RequestRescan` still asks for a
search whatever the list says.

## DirectInput pads: fewer and cheaper searches (2026-12-21)

A search stops the game, and in an online match the opponent with it: 0.3 s is
about 18 frames, and rollback covers 8. Anyone could do that on purpose with a
cable. Three changes:

- **A pulled DirectInput pad costs none.** Its slot had the same leftover bit,
  which is now cleared while the slot holds the pad. That search was also what
  brought back a pad that failed a read without leaving the machine, so 300 ms
  after a DirectInput slot empties the worker is asked for a new list, and the
  slot searches if the list has a DirectInput pad that no slot holds. Without
  the worker the bit is left alone.
- **An extra pad waits until the player is back in the lobby.** For the whole
  netplay session (loading, games, results and the character select between
  them; not as a spectator) a new DirectInput pad is left for later if a held
  pad has had a button down in the session and no pad that had one was lost
  since the last search. A player whose pad dropped out, or who has only an
  idle virtual pad in a slot, gets the search at once. Until the evening of
  2026-12-21 it waited only for the end of each game.
- **The XInput check is answered from the list.** `0x140510220` is hooked. The
  worker's list has each pad's vendor and product id and whether its path has
  `IG_`; the product GUID's `Data1` holds the same two ids. The native WMI check
  still runs when the GUID is not of the `PIDVID` form, the pad is not listed,
  or its path could not be read.

After a search that found a DirectInput pad, the next slot now searches only if
the list has another one that no slot holds.

Josh's log of 2026-12-21 with these (a stick put back three times in an offline
match): 55-57 ms a search, no check by Windows, none on a pull. The searches at
startup that found nothing, and so opened nothing, took 51-53 ms: what was left
was `EnumDevices`.

## Controllers listed in the background (2026-12-21)

`initJoyPad` calls `EnumDevices` twice (`0x101`, then `1`) on the
`IDirectInput8` at `sPad+0xBE8`. The worker now makes the same two passes on the
same object when the set of pads in the raw input list has changed, before the
game thread hears of the new pad, and keeps the instances (at most 16).

For the length of a search the pointer at `sPad+0xBE8` is a stand-in object. Its
`EnumDevices` gives the kept instances to the game's callback in the order they
came, until it says stop; the other ten methods go to the real object. No code
and no method table is patched. The game still chooses, opens and stores the
device itself, on its own thread. The kept instances are plain copies of
`dwSize` bytes, so it does not matter whether the game uses the A or W interface.

The game makes its own passes, as before, when:

- a DirectInput pad of the raw list is missing from the worker's list
  (DirectInput can be behind for a moment);
- there were more devices than either list holds, or a pass failed;
- the search was asked for by the lobby (`XInputDiscovery_RequestRescan`), or
  comes before the first list, as at startup.

The log says `Input: DirectInput controllers listed in the background in X ms`
for each listing, and each search says whether the controllers were listed `in
the background` or `by the search`. 
Run on 2026-12-21 (Josh, stick 2C22:2300, offline match): 0.7-0.8 ms a search
for a stick put back, down from 55-57, with 53-79 ms listings on the worker and
no search when an XInput pad came and went.

That stick is two controllers to DirectInput (`mi_03&col01` and `col02`) and
filled two slots at startup, but only one of the two is a joystick or gamepad in
the raw list. Which controllers no slot holds is therefore counted from the
worker's DirectInput list when it is complete.

## A pad put back goes to the slot it had (2026-12-21)

The game redetects the lowest empty slot. The lobby and online matches read
every slot, but the menus and offline matches read a player from one
(`sMvc3Manager+0x140`). Josh's log of 17:46: an XInput pad held slot 0 at
startup, the stick got 1 and 2, the pad was pulled and player 1 moved to slot 1
on the main menu. In the match the stick was pulled and put back, was found in
0.7 ms, and went to slots 0 and 1, where player 1 got its unused second half.
The vanilla game picks the slot the same way.

`Redetect` now passes the game the slot that lost a pad instead of the one that
asked: one that lost the same kind (XInput or DirectInput) if there is any, of
those the ones lost last (within a second of each other), the lowest first. With
none lost it is the lowest empty slot, as before. An owed DirectInput search
moves along when the choice changes. The asking slot is told nothing was found.
Two different pads of one kind pulled at the same moment are not told apart.
Mock-tested; not run with a controller.

## A search that misses a listed controller (2026-12-21)

Josh's log of 17:59, stick put back four times: the first and third search had
two controllers in the worker's list, checked both, and found none in 0.1-0.2
ms. The search's bit was spent, so the stick stayed dead until it was put back
once more. Why the game took neither is not known; that it could not open a
stick just enumerated is a guess. (The two searches that did find it filled
slots 0 and 1, which the build with the section above should not do, so this
was probably the build before it.)

A search that finds none is now made again a second later, at most five times,
with a fresh list from the worker, while that list has a controller no slot
holds. Not after a search that had to ask Windows about a controller (WMI).
The search line has the `CreateDevice` calls, how many failed and the last
error; the rescan line has what each slot holds and what the empty ones had;
and the log says at startup which commit the search code is from.

## HID devices that do not answer their name request (2026-12-21)

Uploaded logs showed start-up frozen for minutes on the game thread in
`sPad::initJoyPad` -> `EnumDevices` -> `hid.dll HidD_GetProductString`: 19 of
1088 users, 10 to 49 s per search, four searches at the lobby's start. One was
traced to a keyboard with a display in it. The base game has the same wait,
for fewer searches.

`UMVC3Hook/code/dinput_hid_stringfix.cpp` hooks `sPad::initJoyPad`
(`0x140513f10`, which also keeps the DirectInput discovery timing) and
`HidD_GetProductString`, `HidD_GetManufacturerString` and
`HidD_GetSerialNumberString`. Only while the calling thread is inside
`initJoyPad`, or is the discovery worker listing the controllers ahead of it
(`DInputHidSearch`; without it a silent device would hold the worker, and with
it every XInput pad waiting to be found, for as long as it used to hold the game):

- a device whose top-level usage is not generic desktop joystick, gamepad or
  multi-axis controller is refused without the request being sent;
- a controller's request is sent, and a watchdog thread calls
  `CancelSynchronousIo` on that thread once it is 250 ms old;
- a controller that was cut off or slow is not asked again in the session and
  gets the answer it gave earlier, if any: `initJoyPad` compares the opened
  pad's product name with the saved `JOYPAD/ProductName` and rewrites it when
  they differ.

Each device is logged once (`Input: DirectInput asked HID device ...`,
`Input: HID controller ... did not answer ...`). The lobby
(`Native_EnsurePadSlotsActive`) no longer searches DirectInput for the slots
above one that came back empty. Built only; not run. Open: whether the stuck
interface is refused by usage or needs the cancel, and whether its driver
honours the cancel. If it does not, the wait is paid once a session.

## Diagnostics And Validation

With `LAG_BACKEND_TIMING_ENABLED`:

- `xinput_state`: non-cached state reads through the game thunk, normally active
  controller reads; also includes native startup/explicit synchronous rescans.
- `pad_detect`: original discovery invoked using a ready snapshot.
- `xinput_caps`: native capability-wrapper work, usually consuming the snapshot.
- `xinput_discovery_state` / `xinput_discovery_caps`: actual background API call
  time, reported on the worker thread. These are not main-frame stall costs.

Mock tests compile the production module with timing enabled and disabled. They
cover pending/expiry/coalescing, assigned-user exclusion, live-read forwarding,
failure-output preservation, disconnect generations, lock contention, worker
publication, backend/thread failures, and Normal Launch/stop passthrough.

Runtime validation still requires captures and controller connect/disconnect
tests on the actual Windows/Wine/Steam Input setup. Check that recurring main
thread discovery spikes disappear, active-input timing stays low, controllers
reconnect, and Normal Launch still behaves natively. This change does not prove
that all input or presentation hitches are resolved.
