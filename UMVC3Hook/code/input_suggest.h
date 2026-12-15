#pragma once
#include <cstdint>
#include "input_suggest_logic.h"

struct XInputState;

// Input suggestions: the local player's next input, sent to the opponent the
// moment the controller changes instead of at the game's next read of it.
//
// The game reads its devices once a frame. A button pressed just after a read
// waits most of a frame to be read, and only then is it sent. The controller
// poller (input_latch.cpp) sees the press within a millisecond, so it works
// out what the next read will give the game and, when that differs from what
// was last sent, sends it straight away as a suggestion for the frame that
// read's input will be played on.
//
// A suggestion is a prediction and nothing more. The opponent's game uses it
// in place of "the same as last frame" for frames whose real input has not
// arrived (controller.cpp, PredictRemoteInput); the real input follows as
// always and is the only thing that confirms a frame, feeds a checksum or
// reaches a replay. A wrong suggestion costs what any wrong prediction does.
//
// Devices:
//  - XInput pads: the poller samples them itself. Buttons, triggers, sticks.
//  - DirectInput pads: the poller looks at the events the device has queued
//    since the game's read, without taking them. Buttons and the hat; axes
//    stay as they were at the read.
//  - the keyboard: its queued events likewise, for the keys bound to actions.
// Anything else (a mouse button bound to an action) is carried along as it
// was at the last read.
//
// The prediction rebuilds the game's path from the devices to the logical
// input (input_suggest_logic.h). It is checked every frame against what the
// game itself produced from the same device state, and no suggestion is sent
// for a frame where the two differ.

// Whether reads are worth noting at all: a netplay session with an opponent.
bool InputSuggest_Collecting();

// Game thread, before the native pad poll: last frame's picture is void.
void InputSuggest_BeginPadRead();
// Game thread, per XInput slot as it is decoded: the state the game is shown.
void InputSuggest_NoteXInputRead(uint64_t slotBase, const XInputState* shown);
// Game thread, per DirectInput slot once decoded. `device` is its
// IDirectInputDevice8; `shown` and `end` are the latch's (input_latch.cpp).
struct InputSuggestDiRead {
    uint64_t slotBase;
    void* device;
    uint32_t shown, end, hat;
    InputSuggestLogic::DiDecode decode;
    // D-pad directions the latch added to this read's mask (input_latch.cpp).
    uint32_t keptDirections;
};
void InputSuggest_NoteDirectInputRead(const InputSuggestDiRead& read);
// Game thread, once the keyboard has been read.
struct InputSuggestKeyboardRead {
    void* device;
    InputLatchLogic::Keys shown, end;
    uint8_t keyOfOffset[256];
};
void InputSuggest_NoteKeyboardRead(const InputSuggestKeyboardRead& read);
// Game thread: true once after a frame whose prediction did not match the
// game. The DirectInput decode tables are collected afresh then.
bool InputSuggest_TakeModelMiss();

// Game thread, where the local player's input for the frame is captured.
struct InputSuggestFrame {
    uint64_t pad;            // sPad
    uint32_t generation;     // battle generation
    int32_t targetFrame;     // the frame the next read's input will be played on
    uint32_t padInput;       // the merged pad mask the game read this frame
    uint32_t logicalInput;   // ...and the logical input it became, keyboard included
    uint32_t keyboardInput;  // the keyboard's part of it
    uint32_t remap[InputSuggestLogic::RemapBits]; // each pad bit's logical actions
    InputSuggestLogic::KeyAction keys[InputSuggestLogic::KeyActionCount];
};
void InputSuggest_PublishFrame(const InputSuggestFrame& frame);

// Poller thread (input_latch.cpp). `epoch` is InputSuggest_Epoch() read before
// the pads were sampled; `windows` is each user's latch window after the
// sample was merged in. Touches this module's state, the netplay outbound
// mailbox, and the DirectInput devices the game thread has handed over (each
// held by a reference of this module's own).
uint32_t InputSuggest_Epoch();
void InputSuggest_Poll(uint32_t epoch, const InputSuggestLogic::Pad pads[4], const bool sampled[4],
                       const uint64_t windows[4]);
// Whether the poller is needed although no XInput pad is in use.
bool InputSuggest_WantsPoller();

// Since the last call: suggestions sent, and frames on which the prediction's
// model did not reproduce the game's own input (none are sent for those).
void InputSuggest_TakeStats(uint32_t* sent, uint32_t* modelMisses);
