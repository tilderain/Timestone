#pragma once
#include <cstdint>

struct XInputState;

// Sub-frame input latching. The game reads each device once per frame; a
// press and release (or release and press) that both fall between two reads
// used to vanish. These keep every transition: a button that changed and
// changed back inside one frame window is reported in its changed state for
// that frame, and its current state the next. See doc/input_latch.md.
void InputLatch_Init();
// Nonblocking, including at process detach; the poller never touches game objects.
void InputLatch_Stop();
// sPad::cnvX360Pad input, for the slot about to be decoded. Game thread only.
void InputLatch_XInput(uint64_t slotBase, XInputState* state);
// Starts the poller again if it is waiting for a device to be used. Any thread.
void InputLatch_WakePoller();
