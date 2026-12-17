#pragma once
#include <cstdint>

struct XInputState;

// The clock of every device's read window and of the input check.
double InputLatch_NowMs();
// A read this long after the one before keeps nothing of what came between.
double InputLatch_StaleMs();
// Game thread: the keys bound to up, down, left and right (0 for none), for
// the rule on opposite directions. Unknown until a netplay frame tells it.
void InputLatch_SetDirectionKeys(const uint8_t keys[4]);
// Preserve short taps between game reads. See doc/input_latch.md.
void InputLatch_Init();
// Nonblocking, including at process detach; the poller never touches game objects.
void InputLatch_Stop();
// sPad::cnvX360Pad input, for the slot about to be decoded. Game thread only.
void InputLatch_XInput(uint64_t slotBase, XInputState* state);
// Starts the poller again if it is waiting for a device to be used. Any thread.
void InputLatch_WakePoller();
