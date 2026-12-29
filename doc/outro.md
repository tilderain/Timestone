# Match Outro Continue and Restart

**Status: Native reference with custom-netplay override. Reviewed 2026-10-26.**

## Native Flow

`sAction__move` dispatches action phase 8 to `sAction__stepResult8` at
`0x14000A990`. This phase owns the winner outro and the transition to the result
screen.

For ordinary winner actions `0x89` and `0x8B`, the native function allows the
outro to finish when the animation ends, after a 900-frame timeout, or when its
continue input is accepted. The input path:

1. Requires a local-only match and a nonnegative winning team.
2. Resolves only the winning team's pad through
   `sMvc3Manager__getPlayerCharIdx` at `0x14025AC40`.
3. Reads that pad with `sPad__getRawStickInput_noSOCD` at `0x1402B3B80`.
4. Reads the menu confirmation mask from `sPad+0xBD8` through the wrapper at
   `0x140001A70`.
5. Accepts continue when `rawInput & confirmationMask` is nonzero.

After acceptance, ordinary versus modes allocate a `uBtResult`, add it to
`sUnit` category `0x1C`, and request action phase 9 through
`sAction__setNextStep` at `0x14000AE00`. `sAction__move` applies that queued
phase on the next update.

## Custom Netplay Override

`controller.cpp` hooks `sAction__stepResult8`. During custom netplay it performs
the native confirmation-mask test on both teams' mapped pads. Either player's
confirmation calls `FrameStepper_RequestMatchRestart`, which sends the existing
restart request at the current logical frame (no future lead). The receiving
peer executes it once its frame reaches that target; this is not a proof of a
settled two-peer pause barrier.

The current full-match path first calls `ChrSelImGui_ApplyRestart`, which queues
`aChrSelectBlank` and rebuilds the roster after old battle teardown. When that
reports a full-roster transition, `HookedMove` does **not** also queue phase 12.
The native phase-12 cleanup path remains the fallback when no full-roster
transition was requested, and the separate training-button restart is another
path again. Do not treat every current restart request as a phase-12 rematch.

The same override hooks `sAction__stepResult9_10_11` at `0x14000A3B0`. If the
outro reaches the actual result screen without an earlier confirmation, either
player's confirmation there requests the direct restart as well.

While that restart is pending, the hook does not call the original phase-8
handler. This prevents phase 9 and its result-screen objects from being created
during the pending restart interval. Offline and native game flows retain the
original phase-8 behavior.

Phase-7 fade ownership can differ because rollback retains the live `mpFade`
unit. Custom netplay therefore masks `mGameF.0x800000` only for the duration of
`cChrInput_inputMaskPostProcess`; the native fade flag and lifecycle remain
unchanged while local fade allocation cannot suppress one peer's input.

## Key Addresses

| Address | Verified role |
|---|---|
| `0x140006D20` | `sAction__move`, action-phase dispatcher |
| `0x14000A990` | `sAction__stepResult8`, winner outro/result transition |
| `0x14000A3B0` | `sAction__stepResult9_10_11`, active result-screen flow |
| `0x14000AE00` | Queue the next action phase in `mStepOrder` |
| `0x140001A70` | Return the pad menu-confirmation mask at `sPad+0xBD8` |
| `0x14025AC40` | Resolve a team's mapped pad index |
| `0x1402B3B80` | Read raw pad input without SOCD processing |

## Review scope and evidence

2026-10-26 source anchors: `controller.cpp::IsEitherPlayerResultContinuePressed`,
`hkStepResult8`, `hkStepResult9_10_11`; `framestepper.cpp::RequestMatchRestart`
and `HookedMove`; `chrsel_imgui.cpp::ChrSelImGui_ApplyRestart`; and
`trainingboot.cpp::TrainingBoot_UpdateRestart`. These establish current
restart ownership and the area-transition correction. Native addresses in the
table and the fade-mask note retain earlier evidence; the result bodies and
fade hook were not re-decompiled/re-audited in this pass. Live native review
used Ghidra 8193, `umvc3.exe.unpacked.exe`; no runtime results
are claimed.

## 2026-11-24: room matches (built, not run)

In a room match the two hooks no longer restart on a confirm; what follows a
game is chosen on the native result menu (`native_result.cpp`,
`doc/native_character_select.md`). The outro's own skip is answered from the
input timeline as the intro's is (`doc/intro.md`): while `oStepResult8` runs,
the raw pad read returns the confirm mask (`sPad+0xBD8`) on a face button
newly pressed by either player, else 0. A spectator runs the same path.
Netplay outside a room keeps the behaviour described above.

## 2026-12-28: skipping with a button held (built, not run)

Reported 2026-12-26: the win screen could not be skipped while a button was
held for a charge. The timeline's skip bit was set for as long as any attack
was held, and the skip is taken where the bit goes from clear to set in either
player's input. One held attack therefore blocked every later press, the
opponent's included. The bit is now sent on the frame an attack goes down
(`skip_press.h`, `CaptureLocalSkipInput`; `tools/test_skip_press.py`), for the
intro, the outro and the result screen. A button already down when the phase
begins is not a press; before, it could be taken as one.

How the bit is read is unchanged, so old replays play back as they did and a
peer on an older version leaves on the same frame. An older peer that holds a
button still blocks the skip for both.
