#pragma once

// What the graphics driver's own control panel says about vsync and frame
// rate limits for this game, written to Timestone.log. A driver can force
// vsync on or cap the frame rate whatever the game asks for, and then Present
// waits where the mod's frame schedule expects it not to.
//
// Read-only, once per process, on a thread of its own (the driver's settings
// library can take a moment to load), so the lines arrive shortly after the
// call. Call it once the device exists.
void DriverVsyncCheck_Log();
