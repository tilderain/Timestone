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
// XInput releases are timed the same way: from the sample a button shown
// down is seen going up in, to the read that shows it up.
// Detail lines are capped per game; totals keep counting.
//
// The keyboard and DirectInput pad buttons have an event queue the latch
// already reads in order, so for them the latch's own window is the source
// (InputDropCheck_Events): presses counted from the events, the ones the game
// could not be shown, and reads the latch could not cover.
//
// Frames in which no character read the pad: their runs are logged with the
// game's state (InputDropCheck_Unread). Until 2026-12-16 they collected
// nothing whatever was held; the pad is now read after its poll, once a
// frame, and the count of blanks is there to show that it holds.
//
// Not covered: anything below the driver (a
// press never delivered was never seen here), and the step from the pad's
// buttons to the game's logical input (bindings), except for a frame that
// collected nothing at all with an XInput button shown down for two reads.
// Offline only the button spacing is logged, every 200 pairs.

#include <cstdint>

// The whole check: false disables all collection.
constexpr bool kInputDropCheck = true;

// Poller thread: the controller as it is now.
void InputDropCheck_Raw(uint32_t user, uint16_t buttons, uint8_t leftTrigger, uint8_t rightTrigger);
// Game thread, at the game's read of that controller: as it is, and as shown.
void InputDropCheck_Read(uint32_t user, uint8_t triggerThreshold,
                         uint16_t rawButtons, uint8_t rawLeft, uint8_t rawRight,
                         uint16_t shownButtons, uint8_t shownLeft, uint8_t shownRight,
                         double readMs, bool continuing, uint16_t discardedOpposite,
                         uint32_t releaseBlips = 0);
// Game thread, at a keyboard or DirectInput pad read: the latch's window.
// firstLost is a virtual-key code or a button number, -1 if nothing was lost.
enum class InputDropDevice : uint8_t { Keyboard, DirectInput };
enum class InputDropWindow : uint8_t { Latched, AfterGap, Incomplete };
void InputDropCheck_Events(InputDropDevice device, InputDropWindow window, uint32_t presses,
                           uint32_t lost, int firstLost, uint32_t readGapMs);
// A DirectInput pad, beyond the press counts above. Its buttons: the spacing
// of presses of different buttons in reads, and the taps only the latch
// showed, by the event times DirectInput gives (their resolution is the
// system's). Its hat and axes: directions that went down and up again between
// two reads. The latch keeps the D-pad's; the left stick's are not shown
// (InputDropCheck_Stick counts them for both kinds of pad).
// The first press of a button in a window, as its event is read.
void InputDropCheck_DiPress(uint32_t slot, uint32_t timeMs, uint32_t bit);
struct InputDropDiRead {
    bool latched;              // the window was whole and continued the last
    uint32_t edges, merged;    // buttons newly shown down; kept as one hold
    uint32_t keptHold[3];      // taps only the latch showed: <4, [4,8), >=8 ms
    uint32_t keptAfterRelease; // ...begun within 30 ms of the same button's release
    uint32_t dirPresses;       // directions going down on the hat or the axes
    uint32_t dirMissed;        // pad mask bits of those no read showed
    uint32_t dirKept;          // D-pad bits shown only because the latch kept them
    bool dirUnchecked;         // too many axis changes to follow in this window
    uint32_t readGapMs;
};
void InputDropCheck_DiRead(uint32_t slot, const InputDropDiRead& read);
// Game thread, at a keyboard or DirectInput pad read: a kept tap was dropped
// for the opposite direction held at the read (input_latch_logic.h). XInput's
// are counted from InputDropCheck_Read's discardedOpposite.
void InputDropCheck_Restored(InputDropDevice device);
// Game thread, at a pad's read that continued the last: the left stick.
// `shown` is the pad mask bits newly down at this read, the other two
// input_latch_logic.h's MissedStick: the flicks between the reads, which the
// latch shows, and those of them it does not (the opposite was held before).
void InputDropCheck_Stick(bool directInput, uint32_t shown, uint32_t missed, uint32_t afterOpposite);
// Game thread, at any device's read: presses the latch kept as one hold (let
// go and pressed again between two reads; on a worn pad, switch bounce).
void InputDropCheck_Merged(uint32_t count);
// Game thread, at any device's read: taps the latch did not keep because the
// same input had just been let go (a switch bouncing on release).
void InputDropCheck_Blips(uint32_t count);
// Game thread, at any device's late read: its window was cut into `pieces`
// frames, shown one a read (input_latch_logic.h).
void InputDropCheck_Sliced(uint32_t pieces);
// Game thread, at the end of a live netplay frame: what it collected from
// the pad, what was scheduled, and the finalized record for the current tick.
// Returns whether this was a playable frame in which no character of the
// local team read the pad (nothing was collected, whatever was held).
// `fight`: the countdown or the fight (sAction steps 3 to 5). Outside it the
// pad is still collected, for the skips, and no character is expected to
// read what it gave: an unread frame is only counted as holding input there.
bool InputDropCheck_Frame(int32_t frame, int32_t delay, uint32_t collected, uint32_t scheduled,
                          uint32_t recorded, bool playable, bool fight);
// Runs of such frames. A frame in one that queues a blank with the pad held
// (`blank`) does so for `delay` frames later, so that frame after the run is
// played as neutral. Each run is logged with what the game was doing.
// Index 0 is the local team's active character, 1 the opponent's.
struct InputDropGameState {
    int32_t step;          // sAction's step
    int32_t action[2];     // the active character's action id, -1 without one
    uint32_t chrFlags[2];  // its mChrF
    uint32_t unitFlags[2]; // its cUnit flags (bit 10: it is updated)
};
// Whether a run is open: the caller reads the state only when it is needed.
bool InputDropCheck_UnreadOpen();
// Once a playable frame, after InputDropCheck_Frame. `pad` is what the local
// player held (0 unless `unread`); `state` may be null on a read frame with no
// run open.
void InputDropCheck_Unread(int32_t frame, int32_t delay, bool unread, uint32_t pad, bool blank,
                           const InputDropGameState* state);
void InputDropCheck_Resolved(int32_t frame, uint32_t mask, bool resim, uint32_t recorded);
// Game thread, after a local character's native input processing on a live
// frame, where it is one the game takes input for: the last step, from the
// timeline to the character. `asked`: the timeline's input was resolved for
// it; `atNetRead`: and given at the game's own network input read; `given`
// that input; `org` and `pause` the character's mOrg and mPause afterwards;
// `recorded` what the frame's record holds for the local player.
//   - not asked with a nonzero record: the character took its input without
//     the timeline (a CPU controller, a native branch that returns early);
//   - org differing from given in anything but the four directions (an
//     ability may turn those round): something changed it on the way;
//   - pause holding buttons the timeline has down: the game's rule that masks
//     what is held when its pause state changes.
void InputDropCheck_Applied(int32_t frame, bool asked, bool atNetRead, uint32_t given,
                            uint32_t org, uint32_t pause, uint32_t recorded);
void InputDropCheck_Reset();
// Where a netplay game ends (controller.cpp).
void InputDropCheck_LogGameSummary();
