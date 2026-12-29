#pragma once

#include <cstdint>

// When the local player asks to skip the intro, the outro or the result
// screen: on the frame an attack goes down, whatever else is held. No Windows
// in here: tools/test_skip_press.py runs it. See CaptureLocalSkipInput.
struct SkipPress {
    int32_t frame = -2;
    uint32_t held = 0;

    // `attacks`: the attacks down on frame `now`. Sampling starts again after
    // a frame that was not looked at, and what is down then is not a press.
    bool Sample(int32_t now, uint32_t attacks)
    {
        const bool follows = now == frame || now == frame + 1;
        const uint32_t pressed = follows ? attacks & ~held : 0;
        frame = now;
        held = attacks;
        return pressed != 0;
    }
};
