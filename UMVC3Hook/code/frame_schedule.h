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

// The margin FrameSchedule_WaitForDecision last kept, in ms (0 before the first).
float FrameSchedule_DecisionMarginMs();
