#pragma once
// When a frame starts, and when a netplay frame takes the opponent's input.
//
// sMain::move (0x140521DF0) holds each frame until its deadline: in fixed
// frame timing, until its real counter reaches the ideal one. This file owns
// everything the mod does to that deadline and around it:
//  - moving it: the time-sync stretch (controller.cpp) and whole frames of
//    delay (Rollback_DelayNextFrame, rollback.h);
//  - waiting for it to the tick, in place of the native Sleep(1) loop;
//  - in netplay, taking most of that wait before the frame's input decision,
//    so the opponent's input is read a few milliseconds before the frame
//    instead of a whole pacing interval before it.
//
// Game thread only.

#include <cstdint>

// Netplay, ahead of Controller_OnFrameStart: waits until a margin before the
// frame's deadline. The margin is what the decision, a correction and the
// snapshot have taken lately. Returns at once when the frame is not paced by
// sMain (VSync, a frame already late).
void FrameSchedule_WaitForDecision();

// From the sMain::move hook, before the native move: applies the pending
// changes to this frame's deadline and waits for it. `main` is sMain.
void FrameSchedule_WaitForDeadline(uint64_t main);

// Where the two waits of the frame being started began and ended (performance
// counter; 0 for one that was not made or had nothing to wait for), for the
// line a late input read gets (controller.cpp).
struct FrameScheduleTimes {
    int64_t decisionEntered = 0, decisionTarget = 0, decisionWoke = 0;
    int64_t deadlineEntered = 0, deadline = 0, deadlineWoke = 0;
};
const FrameScheduleTimes& FrameSchedule_Times();

// The margin FrameSchedule_WaitForDecision last kept, in ms (0 before the first).
float FrameSchedule_DecisionMarginMs();

// The deadline (performance counter) of the frame FrameSchedule_WaitForDeadline
// last waited for, in the past if that frame was already late; 0 when it had
// none (variable frame timing) or it was taken already. For measuring when
// the frame's input is read against when the frame was due.
int64_t FrameSchedule_TakeDeadlineQpc();
