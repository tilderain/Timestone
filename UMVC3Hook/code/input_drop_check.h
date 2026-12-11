#pragma once

// Input drop check: does every press reach a frame?
//
// Two places an input can be lost inside the plugin, each watched:
//
//  1. Controller to pad read. The 1 ms poller (input_latch.cpp) sees every
//     state of an XInput pad. Each press it sees must be shown down by a pad
//     read of the game. One that is not is logged with the button, how long
//     it was held, how long before the pad read it was pressed and how far
//     apart the reads were.
//  2. Pad read to frame. What a frame collects from the pad must be what the
//     frame it is scheduled on (frame + delay) plays. A frame whose slot held
//     something else is logged with both values.
//
// Lines start "Input check:", at most kLinesPerGame a game, and each netplay
// game ends with a summary line. On unless kInputDropCheck below is false.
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

// The whole check: false makes the four calls below do nothing at all.
constexpr bool kInputDropCheck = true;

// Poller thread: the controller as it is now.
void InputDropCheck_Raw(uint32_t user, uint16_t buttons, uint8_t leftTrigger, uint8_t rightTrigger);
// Game thread, at the game's read of that controller: as it is, and as shown.
void InputDropCheck_Read(uint32_t user, uint8_t triggerThreshold,
                         uint16_t rawButtons, uint8_t rawLeft, uint8_t rawRight,
                         uint16_t shownButtons, uint8_t shownLeft, uint8_t shownRight);
// Game thread, at a keyboard or DirectInput pad read: the latch's window.
// firstLost is a virtual-key code or a button number, -1 if nothing was lost.
enum class InputDropDevice : uint8_t { Keyboard, DirectInput };
enum class InputDropWindow : uint8_t { Latched, AfterGap, Incomplete };
void InputDropCheck_Events(InputDropDevice device, InputDropWindow window, uint32_t presses,
                           uint32_t lost, int firstLost, uint32_t readGapMs);
// Game thread, at any device's read: presses the latch kept as one hold (let
// go and pressed again between two reads; on a worn pad, switch bounce).
void InputDropCheck_Merged(uint32_t count);
// Game thread, at the end of a live netplay frame: what it collected from
// the pad and what the frame it is scheduled on will play.
void InputDropCheck_Frame(int32_t frame, int32_t delay, uint32_t collected, uint32_t scheduled);
// Where a netplay game ends (controller.cpp).
void InputDropCheck_LogGameSummary();
