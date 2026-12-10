#pragma once
// Whether frames come out evenly, and whether the display showed each once.
//
// Two measurements, both taken where the game presents a frame:
//  - pacing: the time between one Present and the next, against 60 fps;
//  - display: on the D3D9Ex flip swapchain, the present statistics say which
//    display refresh each frame appeared on, so a frame that is off the
//    pattern 60 fps makes on the display, or was never shown, can be counted.
//    No other backend reports this (and DXVK does not implement it).
//
// With VSync off the same statistics are used to keep each present away from
// the moment the display picks its frame (display_sync_logic.h).

#include <cstdint>

struct IDirect3DDevice9;

// Waits until the performance counter reaches `targetQpc`, to the tick: a
// timer sleep to a millisecond short of it, then a busy spin.
// With `spin` false the wait is the timer sleep alone: no processor time is
// burnt, and it can return a fraction of a millisecond either side of the target.
void FramePacing_WaitUntil(int64_t targetQpc, bool spin = true);

// The game thread, once the frame's pacing wait is over and its work begins.
void FramePacing_OnFrameStart();

// Around every Present on any device, from the thread that presents:
// `token = FramePacing_BeforePresent(device); Present(...); FramePacing_OnPresent(device, token);`
//
// BeforePresent is also where even pacing happens. With VSync off a frame is
// shown the moment its work is done, so frames that take a different time
// land unevenly. So with VSync off the game's frame waits here until a
// fixed time after its start (the longest recent work plus a little): frames
// then land one frame apart, each shown that much later than it could be.
// A present that would then fall where it may or may not make the display's
// next refresh is held a little longer, until it is certain not to.
int64_t FramePacing_BeforePresent(IDirect3DDevice9* device);
void FramePacing_OnPresent(IDirect3DDevice9* device, int64_t beforeToken);

struct FramePacingStats {
    bool valid;            // enough frames seen
    float averageMs;       // mean frame time over the last two seconds
    float worstMs;         // largest distance from 16.67 ms in that time
    uint32_t late;         // frames over 17.67 ms in that time
    // Where unevenness comes from, over the same two seconds:
    float startWorstMs;    // largest distance from 16.67 ms between frame starts
    float workMinMs;       // frame start to the Present call: the frame's work
    float workMaxMs;
    float presentMaxMs;    // longest the Present call itself took
    float holdMs;          // even pacing: frame start to Present, 0 when not holding
    bool displayValid;     // the swapchain reports present statistics
    float refreshHz;       // measured from those statistics
    uint32_t uneven;       // frames off the display's 60 fps pattern, last 10 s
    uint32_t dropped;      // frames that were never shown, last 10 s
    bool latchKnown;       // where a present has to be made by is known, and avoided
    float latchHeldMs;     // how long the last present was held for it, 0 when not
};
FramePacingStats FramePacing_Get();

// What the display did with the frames since the last call, as one log line.
// Called where a netplay game ends (controller.cpp).
void FramePacing_LogGameSummary();
