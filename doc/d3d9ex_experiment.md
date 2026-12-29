# Experimental self-contained D3D9Ex / FLIPEX backend

Implemented 2026-10-16. This is an experiment, not a validated latency
improvement. Windows driver/gameplay testing is still required.

## Enable and revert

Enabled by default since 2026-11-19. The executable-adjacent `Timestone.ini`
setting is read once at startup and turns it off:

```ini
[Graphics]
ExperimentalD3D9Ex=0
```

Absent or non-zero means the D3D9Ex backend; zero means the previous D3D9
backend. Where Direct3D 9 runs through Microsoft's D3D9On12 layer (`d3d9on12.dll`
loaded: Intel Arc, Iris Xe and UHD graphics, which have no Direct3D 9 driver of
their own) the previous backend is used unless the setting is `2`. Added
2026-11-19 after an Arc A750 was the one machine where 0.6.3 loaded slowly; that
the layer is the cause, and that the fallback cures it, is not yet confirmed
there. Changing the setting requires a complete game restart. If the Ex device
cannot be created (old Windows, a driver without FLIPEX, a non-system
`d3d9.dll`, a failed hook or latency call) the game falls back to the previous
backend for that run and logs why. A failure after the device is running (a
failed `Present` or texture upload) still closes the game. The Esc menu's
Settings panel shows the backend in use on its first line: `Direct3D 9Ex
(flip)`, `Direct3D 9`, or `Direct3D 9 (9Ex unavailable)` after a fallback. The frame queue is always capped at one frame
(`SetMaximumFrameLatency(1)`); there is no setting for it. This does not change the user's CAPCOM display configuration or
render-thread setting.

No external graphics wrapper is needed. The experimental backend requires the
loaded `d3d9.dll` to be the system DLL; with a local dgVoodoo/DXVK/ReShade D3D9
proxy the game falls back to the previous backend rather than combining the
proxy with native resource adaptations.
Start testing with third-party overlays disabled. Wine/Proton support is not
established; the system-DLL path check alone does not establish native Windows
driver compatibility.

For the initial presentation comparison, use desktop-resolution borderless
fullscreen through Timestone's existing fullscreen option. Keep refresh rate,
VSync and RenderingThread identical between runs. Check PresentMon for
`Composed: Flip` or `Hardware: Independent Flip`; Independent Flip is dependent
on Windows/driver/window configuration, not guaranteed by FLIPEX. Measure actual
button-to-photon latency separately. A one-frame queue limit is not a promise of
one-frame total latency or a one-frame reduction.

## Device and reset integration

- Only the native renderer creation job can select Ex. The common CreateDevice
  hook retains its existing dual-process serialization; helper devices remain
  unchanged. EndScene hooks are obtained from the actual game device.
- Creation uses `Direct3DCreate9Ex` / `CreateDeviceEx`, windowed FLIPEX, two
  requested backbuffers, no swapchain MSAA or lockable backbuffer, and
  `SetMaximumFrameLatency(1)`. VSync selection is preserved.
- Native fullscreen requests still become borderless. Runtime resets normalize
  the same presentation parameters and pass through the existing managed Reset
  boundary and overlay Reset chain, with the backend operation changed to
  `ResetEx`. Static default-pool resources persist across ResetEx.
- Cooperative probes use `CheckDeviceState`. Occlusion is not fatal; a mode
  change requests native recovery. Device failures remain failures, not fake
  successful presents/resets. The prototype requires restarting after a fatal
  presentation/device error rather than attempting full device recreation.
- Effective primary swapchain parameters must report windowed FLIPEX. Logs show
  actual swap effect and buffer count, and an `active FLIPEX` startup message.
- Additional swapchains are not converted. Their native Present path supplies
  a destination HWND, which is invalid for FLIPEX.

## Present with VSync on must not wait inside Direct3D

Found 2026-11-19 from a Windows 0.6.3 log. The device is created MULTITHREADED
(behavior 0x46), so every call takes the device's lock, and the game's loader
thread creates and fills textures through it while the game thread presents.
With VSync on and a one-frame queue, `Present` waits inside Direct3D for the
queue to empty: 16 ms of every 16.7 ms frame (`present_max=16.3`, work about
1 ms). If that wait holds the lock, the loader gets it for about a millisecond a
frame. The log fits: 363 textures took 845 ms inside the native create (2.3 ms
each, up to 7 ms each in other windows) while GPU creation and uploads together
took 64 ms; under Proton with VSync off 2338 textures took 100 ms. On the
character select a character's textures took about 5 s to appear. The ordinary
backend queues up to three frames, the game's own 60 fps pacing keeps that
queue from filling, and `Present` there rarely waits.

`PresentFrame` first tries the Ex device with `D3DPRESENT_DONOTWAIT` when VSync
is on, which presents the frame if the queue has room. On
`D3DERR_WASSTILLDRAWING` it waits for the next refresh in `DwmFlush`, which is
not a Direct3D call and leaves the lock free, and then makes the ordinary
waiting `Present`. The frame is therefore still paced by the driver's VSync;
only where the wait is spent changes. Without a compositor to wait for, the
ordinary `Present` does all the waiting as before. A runtime that refuses the
flag is presented the ordinary way from then on (logged once).

Polling the queue with a timer was tried first and is not used: with 1 ms
sleeps a Windows log showed frames starting up to 1.9 ms late (5 to 38 of every
120 more than a millisecond off, against none before), and the texture create
time fell from 845 ms to 56 ms for a similar batch. The `DwmFlush` version has
not run on Windows: the checks are `late=0` in the `PACING` lines again and the
`fill` figure in the `D3D9Ex: textures created=` lines staying low.

## Back buffer at the monitor's size

In a borderless window the swapchain is the monitor's size whatever resolution
is chosen (2026-12-28), as Windows only skips its compositor for frames of the
monitor's size. `GetBackBuffer` gives the game a surface of its own size
instead, and `PicturePresent` stretches it onto the real back buffer before
each Present. The rest of the mod sees the game's size. `[Graphics]
D3D9ExScalePicture=0` turns it off. Built; not run in the game.

## Managed resource adaptation

The native game cannot run on a bare Ex device because it uses MANAGED resources.
The adapter is game-specific, not a general COM implementation of D3D9 managed
resources. It never returns fake COM textures to the renderer.

| Native function | Address | Relevant behavior |
| --- | --- | --- |
| `rTexture__convert` | `0x140515240` | Ordinary TEX loading passes usage 0, selecting MANAGED |
| `MtTexture__createImpl` | `0x140782060` | Creates/uploads 2D, cube and volume textures; owns COM pointer at +0x48, shared native owner at +0x50 |
| `nDraw__Texture__map` | `0x1407832C0` | Direct texture LockRect/LockBox; output is pointer, row pitch, slice pitch |
| `nDraw__Texture__unmap` | `0x140783A40` | Direct texture unlock, cube face/mip decomposition |
| Native buffer base constructor | `0x1407A31F0` | Usage controls registration for native suspend/resume |
| Vertex creation/resume | `0x14079F900` / `0x14079FBA0` | Static buffers use MANAGED + WRITEONLY |
| Index creation/resume | `0x14079FDA0` / `0x1407A0040` | Static buffers use MANAGED + WRITEONLY |

For managed texture creation, the adapter temporarily selects native staging
usage (3), allowing the existing engine code to perform format-specific initial
uploads into SYSTEMMEM. It then creates a matching DEFAULT GPU texture. The
staging texture is retained in an IUnknown private-data object owned by the GPU
texture. This keeps shared native texture views consistent and releases the CPU
copy automatically on final GPU texture release.

Nothing is uploaded at creation (2026-11-19). The managed pool the game was
written for sends a texture to the GPU when it is first drawn; uploading every
texture whole inside the create call instead put that cost into each character
and stage load. 0.6.3, the first release with this backend on by default, was
reported as loading noticeably longer in character select and into matches,
and in netplay the opponent reached the start barrier more than 1.5 s after a
Proton machine on every rematch (0 of 6 before, 5 of 5 after). That the upload
is the cause was not measured on a Windows driver. A new texture is now listed
in `pendingTextures` and goes up whole by `UpdateTexture`:

- when it is first bound (the `SetTexture` hook, device vtable 65), as the
  managed pool does; or
- before that, in `WarmTextures`, which runs once a frame ahead of Present and
  uploads waiting textures for up to 6 ms while the game is loading (a texture
  was created in the last 250 ms) and 1 ms otherwise or in a synchronized
  netplay battle, so that few are left for their first draw. One found still
  mapped is tried once a frame and does not hold the others up.

A texture the game still has mapped is skipped until it is unmapped, and one
the game released before any use is dropped without an upload. The list holds
a reference on the GPU texture and its staging object, so neither can be freed
while listed. `SetTexture` costs one atomic load when nothing is waiting.

Later native map/unmap calls use staging storage. While a texture's first
upload is still owed an unmap sends nothing. After it, a 2D or cube texture
uploads only the mip (and face) that was mapped, with `UpdateSurface`,
even while other levels are still mapped. A single-level 2D texture (the
per-frame ones, such as `uModel__updateShaderAttributes`' 256x1) goes up with
one `UpdateTexture` call instead, which sends what the lock marked dirty. Volume textures have no per-level
surface copy: they are marked dirty and uploaded whole with `UpdateTexture`
once nothing is mapped. The adapter preserves the native static-map behavior,
including ignoring the rectangle argument for volume textures. Unadapted
textures retain native map and unmap paths.

A temporary log line (`D3D9Ex: textures created=...`, at most every two
seconds) gives the time spent filling CPU textures, creating GPU textures, and
uploading at first draw and ahead of use, for comparing a load on a real
driver. Not yet run in the game on any driver; `tools/test_d3d9ex.py` covers
the paths against mocks.

The CPU copy is kept for the life of the texture, as the managed pool itself
does: a default-pool texture cannot be read back, and native callers map
existing textures (`sScene__initSysTexture`, `rDeformWeightMap__load/save`).

Managed vertex/index creation is translated on the tracked Ex device only.
Native managed usage metadata is not rewritten, and ResetEx preserves these
static resources. Dynamic, render-target, depth/stencil and explicit staging
resource paths stay native.

A static buffer the game fills as it creates it (`nDraw::VertexBuffer::create`
/ `IndexBuffer::create` given data, which is how archives load their models) is
made in SYSTEMMEM, not write-only, and listed in `pendingBuffers` (2026-11-20).
Creating these in the default pool put a GPU allocation and a driver lock per
buffer on the loader's decoder threads, inside the archive decode: on a Windows
NVIDIA machine `stg\102\0000` decoded in 1.6 s on every load against 0.13-0.5 s
under DXVK, and a match load took 3.3 s against about 1 s, with textures
costing about 5% of it. That buffers are the cause was inferred, not measured.
`WarmBuffers` runs once a frame before Present with the same budget rule as
`WarmTextures` (its own 6 ms while loading, 1 ms otherwise): it creates the
default-pool write-only buffer, copies the data in, and stores it in the game's
object (+0x30) in place of the copy. Until then the game draws from the copy,
which Direct3D allows on a hardware-vertex-processing device and is only slow.
The GPU buffer keeps the copy alive through private data, as the managed pool
kept one. The buffer destructors (`0x14079F890`, `0x14079FD30`) take an object
off the list, and the list stays locked for the whole of a send, so an object
cannot be destroyed under one.

Not deferred: a buffer created empty (it is filled later through a lock this
does not see) becomes a default-pool buffer at creation, as before. Not
handled: the game locking a listed buffer again while it is being sent (the
copy could be read half-written, and a later edit to the copy would be lost);
no such lock of a static buffer is known. `[Graphics] D3D9ExStageBuffers=0`
turns the deferral off. The `D3D9Ex: buffers ...` log line gives counts and
times for both routes. Not yet run in the game on any driver.

## Stepping back towards 0.6.3 (2026-11-21)

One Windows machine (RTX 3060, VSync on) ran 0.6.3 without trouble and from
0.6.4 showed hundreds of frames a second in menus, a black screen that never
ends at menu changes, and once `E_FAIL : mpVertexBuffer->Lock(0,0,&pbuf,flags)`
(the game's result checker exits on any failed call) with an access violation
on an `nvd3dumx.dll` worker thread. A log of a hang has no failed call, no
staged buffer (`filled in memory=0` throughout) and the `DONOTWAIT` present in
use. Only that present path can change how fast frames are presented with
VSync on, so it is off unless asked for; that it is also the hang is not
shown. Each change since 0.6.3 has a `[Graphics]` switch:

- `D3D9ExPlainPresent` (default 1): one ordinary `Present` a frame. `0` brings
  back the `DONOTWAIT` try and `DwmFlush` wait (VSync on) and `FORCEIMMEDIATE`
  (VSync off). With it on, the loader waits behind Present again as in 0.6.3.
- `D3D9ExDeferTextures=0`: textures uploaded whole at creation.
- `D3D9ExStageBuffers=0`: no system-memory static buffers.

Nothing sets these by itself: a failure changes no setting for the next start.

For a hang the log gets where every thread is (`D3D9: thread listing`): when the
loader is stuck, when the game thread begins no frame for 10 s, and (temporary)
when the window is closed. `D3D9Ex: N presents in M ms` is written when frames
are presented faster than 100 a second.

A failed call also logs `D3D9: failure callers:` (the game's call chain) and
`D3D9Ex: state at failure:` (present counts, whether the failure fell between
the two present calls of a frame, device state, waiting and staged counts).
None of this has run in the game.

Staging covers less than was assumed: `rModel__convert` creates a model's main
vertex and index buffers empty and fills them through the lock wrappers
(`0x14079FA40` / `0x14079FEE0`), so they are still made on the GPU on the
decoder threads. Only the buffers created with data (model `+0x1D0` / `+0x1D8`)
are staged. Static buffers are locked after creation by `rModel__convert`,
`rDeformWeightMap__load/save`, `uSky__createBuffer`, `rRibbon__rebuildGeometry`
and the `sScene` primitive builders.

This retains CPU texture copies and adds explicit uploads; it can increase
upload cost and does not guarantee improved throughput. It does not emulate
every managed-resource operation for third-party code. Unknown resource paths,
unusual modded formats, and external overlays require runtime verification.

## The window thread's repaint, and a refused Present (2026-11-30)

`sApp__wndProc` (`0x14051C490`) answers `WM_PAINT` with `sRender__redraw`
(`0x14053D0F0`), which calls `Present(0,0,0,0)` on the window thread and only
looks at the result for a lost device. The game thread presents its own frames
from `sRender__endFrameAndPresent` (`0x14053A250`), so the two can overlap.
Two 0.6.11 reports came from that:

- minimizing in the lobby: the game thread's Present returned
  `D3DERR_INVALIDCALL`, and `PresentFrame` treated it as fatal ("restart
  required" box, exit);
- an access violation in `gameoverlayrenderer64.dll`, entered from the window
  thread's Present (crash capture of 2026-11-28).

`d3d9ex.cpp` hooks `sRender__redraw` and marks the thread while it runs;
`PresentFrame` presents nothing on a marked thread. Separately, a Present that
fails with `D3DERR_INVALIDCALL` is now skipped the way an out-of-memory one
already was: fatal only after two seconds of failures with the window on
screen, never while it is minimized. Whether the overlap is what refused the
Present is inferred, not measured; the second change covers the case where it
is not. Neither has been run on the machines that reported it.

## A memory copy for buffers filled after creation (2026-12-10)

Measured on an AMD RX 6900 XT, VSync on, 165 Hz: character archives decoded in
110-330 ms on this backend against 17-50 ms on plain Direct3D 9 (the stage
archive about 900 ms against 74 ms); boot was the same. Raising the frame queue
to three frames while loading made no difference and was dropped. Timing every
Direct3D call the loader makes (texture creates and fills, buffer
Lock/Unlock, shader creates) accounted for about a fifth of a decode.

A stack sampler on every game thread during a decode showed nothing busy in
Direct3D: the decode (`0x1405181F0`) reads the archive in 128 KB pieces into a
ring and polls with `Sleep(1)` (`0x14051844E`) until its three decoder threads
(`0x140517F40`) have finished every entry; the decoders in turn wait with
`Sleep(1)` (`0x140519A79`) for data, and spent their working samples in the
game's own code (`0x140997A20` and near it), not in a Direct3D call.

The buffers a model is built into are created empty in the managed pool and
filled by `rModel__convert` through the lock wrappers, which works on the
vertices in place. Without a managed pool these were default-pool buffers, and
their Lock returned GPU memory (uncached, write-combined; with resizable BAR the
video memory itself), which is very slow to read back. The managed pool locked
a memory copy instead, and so does this backend now: a managed vertex or index
buffer that becomes a default-pool one gets a zeroed memory copy of its size in
its private data (freed with the buffer); `Lock` returns the copy and records
the range written (not for `D3DLOCK_READONLY`); the last `Unlock` locks the GPU
buffer for that range and copies it up in one sequential write; when that lock
fails the range stays recorded and the next unlock sends it. The copy up uses
the Lock and Unlock of the buffer's own kind (vertex or index), and each
distinct function is hooked once, so an implementation that shares one of the
two between the kinds and not the other still works. Buffers without
a copy (dynamic, render, the staged ones) are untouched. Measured with it on the
same machine: the stage archive decoded in 78 ms (was about 900), and no
character archive took 50 ms or more (was 110-330). `[Graphics] D3D9ExShadowBuffers=0` turns it
off. The `D3D9Ex: buffers ...` line now counts buffers given a copy and the
copies made at unlock.

### Buffers the game rewrites every frame give the copy up

`sRender` keeps a ring of three vertex and three index buffers for the frame's
immediate geometry. `sRender__beginFrame` (`0x1405370A0`) locks the frame's pair
whole (lock mode 3, which on these usage-0 buffers is a plain `NOSYSLOCK` lock),
`cDraw__drawUP` (`0x14063A350`) and `cDraw__drawIndexedUP` (`0x14063A040`) hand
out pieces of them, and `sRender__endFrameAndPresent` unlocks them. With a copy,
every unlock sent the whole buffer up: 240 copies of 1.25 MB a second in a
match, 300 MB and 34-47 ms of game-thread time a second (0.6-0.8 ms a frame),
none of which 0.6.96 spent. The second log line (`D3D9Ex: the game's locks of
copied buffers: ...`) is what showed it: the flags the game asked for, the size
copied and the longest single copy.

A buffer still being copied up 5 s after its first copy, and at least 16 times,
gives the copy up and is locked on the GPU from then on, as before the copies
(`RetireIfRewritten`). A model's buffers are done within the second their
archive takes. Seen in a session: six buffers gave it up a few seconds into the
lobby, copies after that only while loading (0.1-1.4 ms a load), archive times
unchanged. `[Graphics] D3D9ExShadowBuffers=2` makes no copies and times the
driver's own Lock and Unlock of the same buffers, for comparing the two on one
machine.

Whether the game reads those buffers back was checked in Ghidra for every caller
of the two functions (41 calls of `drawUP`, 6 of `drawIndexedUP`). Two read:
`cPrim__drawSprite` (`0x14078B200`) and `cPrim__drawSprite4G` (`0x14078AFA0`),
the UI's sprites, nine loads a sprite for a bitfield whose result does not
depend on what the buffer held. Those instructions are replaced at start-up by
plain stores of the same values (`sprite_write_patch.h`; `tools/
test_sprite_patch.py` runs the original and the replacement on the same random
memory and compares). The rest only write. Eleven of the calls were judged
without all of their instructions being read, and about a dozen have no
function body in Ghidra and were read as raw instructions.

Run under DXVK only, where a lock returns ordinary memory: the copies going and
the UI looking right are confirmed there; what either saves on a Windows
driver is not measured.

## Presents timed against the refresh (2026-12-10)

Tester reports: with VSync off the frame counter stays at 60 and the picture
still stutters now and then; with VSync on at 144 Hz inputs feel worse.

With VSync off the game presents on its own 60.00 fps clock and the display
shows, at each refresh, the last frame presented before its pick-up point (the
latch). The two clocks drift. While presents land near the latch, which
wanders a little from refresh to refresh, some frames make the refresh and
some do not: one frame twice, the next never, for as long as the drift takes
to carry the presents past. On a 59.94 Hz display that is about a second in
every 17; on one close to 60.00 it can last half a minute.

`display_sync_logic.h` finds the latch and keeps presents away from it:

- The device is created with `D3DCREATE_ENABLE_PRESENTSTATS` (it was not
  before, and without it `GetPresentStats` is undefined, so the display
  figures in the performance window meant nothing on Windows). Creation is
  tried again without the flag if it is refused.
- After every present `frame_pacing.cpp` reads the statistics and the id the
  present was given (`GetLastPresentCount`). For the last frame displayed
  they say which refresh it appeared on; with the present's time that is its
  lead, how long before its refresh it was presented.
- The least lead seen is an upper bound on the latch, the greatest less one
  refresh period a lower one. A present that would fall between them (plus
  0.4 ms either side once both outcomes were seen there) is held until the
  end of that stretch, where it is certain to wait for the next refresh.
  At about 60 Hz a frame that misses is replaced by the next and never shows
  up in the statistics; it counts as a miss only when the frame before it was
  seen still up on every refresh in between.
- The hold is at most 3 ms and the stretch's width, never runs past 12 ms
  after the frame began, and is not used with VSync on, without statistics
  (DXVK does not implement them), or while the refresh times reported are
  more than 0.3 ms off from one to the next.

What it cannot do: the drift still costs one frame shown twice or skipped
each time the clocks slip a whole refresh (every 17 s at 59.94 Hz), and at
144 Hz a 60 fps frame is up for two refreshes and three by turns whatever is
done. Only a variable refresh display, or running the game at the display's
rate, removes those.

`tools/test_display_sync.py` runs the logic against a simulated display at
59.94 to 240 Hz. Frames off the display's pattern in 20 minutes, without and
with: 924 and 74 at 59.94 Hz (72 is the least there can be), 806 and 6 at
60.002 Hz, 2440 and 841 at 143.86 Hz (840 the least).

Log lines: `FramePacing: display: ...` when statistics are found and when the
latch is; `FramePacing: game summary: ...` after each netplay game, with how
many frames were off the pattern, never shown, how many refreshes frames
stayed up for, where the latch is and how many presents were held. Whether the
statistics mean on Windows what the documentation says is what the first
tester logs have to show: `statistics made no sense` and `refresh times off
by` in that line are the two figures for it. Built; the logic is tested in
simulation only, and nothing of it has run on Windows.

## Verification

- `python3 tools/test_d3d9ex.py`: runs production adapter functions with COM
  ownership mocks under AddressSanitizer/UndefinedBehaviorSanitizer. Covers
  2D/cube/volume staging, shared aliases, mip edits, deferred upload, final release,
  failure propagation, parameter policy, resource-device scoping and Ex status/reset handling.
- `python3 tools/test_d3d9reset.py`: existing managed reset/admission tests,
  including Ex-only FLIPEX validation. The stale expectation of twelve controller
  hooks was corrected to the current eleven (WM_PAINT hook is no longer there).
- `make -j8`: cross-compiles and links the ASI and normal package.

Mocks cannot prove native ABI/callsite coverage or actual D3D9Ex behavior.
Runtime checklist: startup and menus; character/stage loads; superflashes;
repeated rematches; texture-heavy modded skins; ImGui; frame stepping; replay;
resolution/VSync changes; minimize/restore; alt-tab; dual-process training;
online matches with mixed legacy/Ex peers. Compare memory and frame-time spikes
as well as latency. Do not promote this backend to default based on build success.

References:

- https://learn.microsoft.com/en-us/windows/win32/direct3d9/d3dpool
- https://learn.microsoft.com/en-us/windows/win32/direct3darticles/direct3d-9ex-improvements
- https://learn.microsoft.com/en-us/windows/win32/api/d3d9/nf-d3d9-idirect3ddevice9ex-resetex
