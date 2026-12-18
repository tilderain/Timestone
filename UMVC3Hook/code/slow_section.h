#pragma once
// ============================================================================
// TEMPORARY DIAGNOSTIC (added 2026-12-17). REVISIT ON 2027-01-07.
//
// REMOVE THIS FILE, SlowSection_Begin/End (frame_schedule.cpp) AND EVERY
// SlowSection ONCE THE LONG FRAMES BELOW ARE SETTLED: either tester logs go
// about two weeks with no "Netplay: late input read" line outside a game's
// first frames, or one names a cause and that is fixed.
//
// The sections are in framestepper.cpp, lobby_flow.cpp, lobby_room.cpp,
// rollback_hooks.cpp, steam_lobby.cpp, d3d9ex.cpp and dllmain.cpp.
//
// KEEP: the "Netplay: late input read" line (controller.cpp, with
// FrameSchedule_Times), and the hook on SteamAPI_RunCallbacks in
// steam_lobby.cpp. That hook is how the mod knows the game is making the
// call itself (GameRunsCallbacks); only the SlowSection inside it goes.
// ============================================================================
//
// Names the part of a netplay frame that took long. A few frames a game ran
// 20 to 35 ms late on their own; one caught in a lag capture had the time
// inside the frame hook and outside every section the capture times. That one
// was the mod's own SteamAPI_RunCallbacks call from the room pump, which is
// no longer made while the game makes the call itself. Four games after that
// change had no late frame past their first two; whether it also removed the
// long frames that were not on the pump's ticks is not shown.
//
// A SlowSection around a call writes one line when the call takes more than
// its threshold (4 ms unless given) during a netplay game: "Frame: slow:
// <name> took X ms". Sections nest, so an outer one's time includes the inner
// one's. Two timer reads a section.

#include <cstdint>

int64_t SlowSection_Begin();
void SlowSection_End(const char* name, int64_t start, double slowMs = 4.0);

class SlowSection {
    const char* name;
    int64_t start;
    double slowMs;
public:
    explicit SlowSection(const char* value, double slow = 4.0)
        : name(value), start(SlowSection_Begin()), slowMs(slow) {}
    ~SlowSection() { SlowSection_End(name, start, slowMs); }
    SlowSection(const SlowSection&) = delete;
    SlowSection& operator=(const SlowSection&) = delete;
};
