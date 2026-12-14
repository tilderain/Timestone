#pragma once

// Input drop check: does every press reach a frame?
//
// Three checkpoints, not proof that the game accepted a command:
//
//  1. Controller to pad read. The 1 ms poller samples XInput. Each press
//     it sees must be shown down by a pad
//     read of the game. One that is not is logged with the button, how long
//     it was held, how long before the pad read it was pressed and how far
//     apart the reads were.
//  2. Pad read to frame. What a frame collects from the pad must be what the
//     target frame (frame + delay) queues. A frame whose slot held
//     something else is logged with both values.
//  3. Local timeline resolution versus the finalized local frame record,
//     before facing conversion, separately for live play and resimulation.
// Detail lines are capped per game; totals keep counting.
//
// The keyboard and DirectInput pad buttons have an event queue the latch
// already reads in order, so for them the latch's own window is the source
// (InputDropCheck_Events): presses counted from the events, the ones the game
// could not be shown, and reads the latch could not cover.
//
// Not covered: a DirectInput pad's hat and axes, anything below the driver (a
// press never delivered was never seen here), and the step from the pad's
// buttons to the game's logical input (bindings).

#include <cstdint>

// The whole check: false disables all collection.
constexpr bool kInputDropCheck = true;

// Poller thread: the controller as it is now.
void InputDropCheck_Raw(uint32_t user, uint16_t buttons, uint8_t leftTrigger, uint8_t rightTrigger);
// Game thread, at the game's read of that controller: as it is, and as shown.
void InputDropCheck_Read(uint32_t user, uint8_t triggerThreshold,
                         uint16_t rawButtons, uint8_t rawLeft, uint8_t rawRight,
                         uint16_t shownButtons, uint8_t shownLeft, uint8_t shownRight,
                         double readMs, bool continuing, uint16_t discardedOpposite);
// Game thread, at a keyboard or DirectInput pad read: the latch's window.
// firstLost is a virtual-key code or a button number, -1 if nothing was lost.
enum class InputDropDevice : uint8_t { Keyboard, DirectInput };
enum class InputDropWindow : uint8_t { Latched, AfterGap, Incomplete };
void InputDropCheck_Events(InputDropDevice device, InputDropWindow window, uint32_t presses,
                           uint32_t lost, int firstLost, uint32_t readGapMs);
// Game thread, at a keyboard or DirectInput pad read: a kept tap was dropped
// for the opposite direction held at the read (input_latch_logic.h). XInput's
// are counted from InputDropCheck_Read's discardedOpposite.
void InputDropCheck_Restored(InputDropDevice device);
// Game thread, at any device's read: presses the latch kept as one hold (let
// go and pressed again between two reads; on a worn pad, switch bounce).
void InputDropCheck_Merged(uint32_t count);
// Game thread, at the end of a live netplay frame: what it collected from
// the pad, what was scheduled, and the finalized record for the current tick.
void InputDropCheck_Frame(int32_t frame, int32_t delay, uint32_t collected, uint32_t scheduled,
                          uint32_t recorded, bool playable);
void InputDropCheck_Resolved(int32_t frame, uint32_t mask, bool resim, uint32_t recorded);
void InputDropCheck_Reset();
// Where a netplay game ends (controller.cpp).
void InputDropCheck_LogGameSummary();
