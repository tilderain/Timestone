// Does every press reach a frame? See input_drop_check.h.
#include "../pch.h"
#include "input_drop_check.h"
#include "input_drop_logic.h"

#include "mk10utils.h"
#include "netplay.h"

#include <XInput.h>
#include <atomic>
#include <cstdio>

extern void HookLog(const char* fmt, ...);

namespace {
using namespace InputDropLogic;

constexpr int kLinesPerGame = 12;
constexpr double kBreakMs = 200.0; // the latch starts afresh after this long too

// The trackers belong to the game thread. The poller only writes the
// controller's changes into a ring the game thread empties at its pad read,
// so neither thread ever waits for the other: a lock here could hold the
// game's pad read for as long as the poller happened to be descheduled.
Tracker g_pads[XUSER_MAX_COUNT];
struct Sample { double ms; uint16_t buttons; uint8_t left, right, user; };
constexpr uint32_t kRing = 1024; // changes, not samples: seconds of mashing
Sample g_ring[kRing];
std::atomic<uint32_t> g_written{0}, g_read{0};
std::atomic<bool> g_overflowed{false};
uint8_t g_threshold[XUSER_MAX_COUNT] = {30, 30, 30, 30};
Counters g_atSummary = {};
uint32_t g_frames = 0, g_frameMisses = 0;
int g_lines = 0;
// Keyboard, DirectInput: this game's windows.
struct EventCounts { uint32_t presses, lost, afterGap, incomplete; };
EventCounts g_events[2] = {};
uint32_t g_merged = 0;

double NowMs()
{
    static double toMs = 0.0;
    LARGE_INTEGER value;
    if (toMs == 0.0) {
        QueryPerformanceFrequency(&value);
        toMs = 1000.0 / static_cast<double>(value.QuadPart);
    }
    QueryPerformanceCounter(&value);
    return static_cast<double>(value.QuadPart) * toMs;
}

uint32_t Down(uint16_t buttons, uint8_t left, uint8_t right, uint8_t threshold)
{
    return buttons | (left > threshold ? kLeftTrigger : 0) | (right > threshold ? kRightTrigger : 0);
}

const char* Name(uint32_t input)
{
    static const char* const names[kInputs] = {
        "Up", "Down", "Left", "Right", "Start", "Back", "LS", "RS", "LB", "RB",
        "Guide", "bit 11", "A", "B", "X", "Y", "LT", "RT",
    };
    for (int i = 0; i < kInputs; ++i)
        if (input == 1u << i) return names[i];
    return "?";
}

Counters Total()
{
    Counters total = {};
    for (const Tracker& pad : g_pads) {
        total.presses += pad.Count().presses;
        total.kept += pad.Count().kept;
        total.missed += pad.Count().missed;
        total.secondPresses += pad.Count().secondPresses;
    }
    return total;
}
} // namespace

void InputDropCheck_Raw(uint32_t user, uint16_t buttons, uint8_t leftTrigger, uint8_t rightTrigger)
{
    if (!kInputDropCheck || user >= XUSER_MAX_COUNT) return;
    // Poller thread only. A sample that changes nothing costs one compare.
    static uint32_t last[XUSER_MAX_COUNT] = {~0u, ~0u, ~0u, ~0u};
    const uint32_t packed = buttons | static_cast<uint32_t>(leftTrigger) << 16 |
                            static_cast<uint32_t>(rightTrigger) << 24;
    if (packed == last[user]) return;
    last[user] = packed;
    const uint32_t written = g_written.load(std::memory_order_relaxed);
    if (written - g_read.load(std::memory_order_acquire) >= kRing) {
        g_overflowed.store(true, std::memory_order_relaxed); // nobody is reading: not a game
        return;
    }
    g_ring[written % kRing] = {NowMs(), buttons, leftTrigger, rightTrigger, static_cast<uint8_t>(user)};
    g_written.store(written + 1, std::memory_order_release);
}

namespace {
// Game thread: what the poller saw since the last pad read.
void Drain()
{
    const uint32_t written = g_written.load(std::memory_order_acquire);
    uint32_t read = g_read.load(std::memory_order_relaxed);
    for (; read != written; ++read) {
        const Sample& sample = g_ring[read % kRing];
        g_pads[sample.user].Raw(sample.ms, Down(sample.buttons, sample.left, sample.right,
                                                g_threshold[sample.user]));
    }
    g_read.store(read, std::memory_order_release);
    if (g_overflowed.exchange(false, std::memory_order_relaxed))
        for (Tracker& pad : g_pads) pad.Forget(0);
}
} // namespace

void InputDropCheck_Read(uint32_t user, uint8_t triggerThreshold,
                         uint16_t rawButtons, uint8_t rawLeft, uint8_t rawRight,
                         uint16_t shownButtons, uint8_t shownLeft, uint8_t shownRight)
{
    if (!kInputDropCheck || user >= XUSER_MAX_COUNT) return;
    const double now = NowMs();
    const uint32_t down = Down(rawButtons, rawLeft, rawRight, triggerThreshold);
    const uint32_t shown = Down(shownButtons, shownLeft, shownRight, triggerThreshold);
    Miss misses[kInputs];
    int count = 0;
    Drain();
    Tracker& pad = g_pads[user];
    g_threshold[user] = triggerThreshold;
    if (pad.LastReadMs() >= 0.0 && now - pad.LastReadMs() >= kBreakMs) pad.Forget(down);
    count = pad.Read(now, down, shown, misses, kInputs);
    if (!Netplay_IsActive()) return;
    for (int i = 0; i < count && g_lines < kLinesPerGame; ++i, ++g_lines) {
        const Miss& miss = misses[i];
        char held[32];
        if (miss.heldMs < 0.0) snprintf(held, sizeof(held), "still held");
        else snprintf(held, sizeof(held), "held %.1f ms", miss.heldMs);
        HookLog("Input check: a press of %s on controller %u (%s, pressed %.1f ms before a pad read, "
                "reads %.1f ms apart) was not shown to the game%s\n",
                Name(miss.input), user, held, miss.beforeReadMs, miss.readGapMs,
                miss.kind == MissKind::SecondPress
                    ? ": the button was shown held from before, let go and pressed again between two reads"
                    : miss.kind == MissKind::HeldUnshown ? ", though held through two reads" : "");
    }
}

void InputDropCheck_Events(InputDropDevice device, InputDropWindow window, uint32_t presses,
                           uint32_t lost, int firstLost, uint32_t readGapMs)
{
    if (!kInputDropCheck) return;
    if (window == InputDropWindow::Latched && !presses && !lost) return; // nearly every read
    if (!Netplay_IsActive()) return;
    const bool keyboard = device == InputDropDevice::Keyboard;
    EventCounts& counts = g_events[keyboard ? 0 : 1];
    counts.presses += presses;
    counts.lost += lost;
    if (window == InputDropWindow::AfterGap) { ++counts.afterGap; return; } // loading, a hitch: logged elsewhere
    if (window == InputDropWindow::Incomplete) ++counts.incomplete;
    else if (!lost) return;
    if (g_lines >= kLinesPerGame) return;
    ++g_lines;
    if (window == InputDropWindow::Incomplete)
        HookLog("Input check: a %s read %u ms after the one before could not be latched: its event "
                "queue overflowed or could not be read, so a press inside it may not have been shown\n",
                keyboard ? "keyboard" : "DirectInput pad", readGapMs);
    else
        HookLog("Input check: %u press(es) on the %s could not be shown to the game (%s %d first; "
                "reads %u ms apart): pressed twice between two reads, or pressed and let go in the "
                "read that showed an earlier press ending\n",
                lost, keyboard ? "keyboard" : "DirectInput pad", keyboard ? "key code" : "button",
                firstLost, readGapMs);
}

void InputDropCheck_Merged(uint32_t count)
{
    if (!kInputDropCheck || !Netplay_IsActive()) return;
    g_merged += count;
}

void InputDropCheck_Frame(int32_t frame, int32_t delay, uint32_t collected, uint32_t scheduled)
{
    if (!kInputDropCheck) return;
    ++g_frames;
    if (collected == scheduled) return;
    ++g_frameMisses;
    if (g_lines >= kLinesPerGame) return;
    ++g_lines;
    HookLog("Input check: frame %d collected %08X from the pad, but frame %d (delay %d) plays %08X: "
            "%08X left out, %08X not from this read\n",
            frame, collected, frame + delay, delay, scheduled, collected & ~scheduled,
            scheduled & ~collected);
}

void InputDropCheck_LogGameSummary()
{
    if (!kInputDropCheck) return;
    const Counters total = Total();
    const uint32_t missed = total.missed - g_atSummary.missed;
    const uint32_t second = total.secondPresses - g_atSummary.secondPresses;
    HookLog("Input check: game summary: %u presses on XInput controllers, %u shown only because "
            "the latch kept them, %u not shown (%u of them a second press between two reads) | "
            "keyboard: %u presses, %u not shown, %u reads not latched (+%u after a gap) | "
            "DirectInput pads: %u presses, %u not shown, %u reads not latched (+%u after a gap) | "
            "%u times a button let go and pressed again between two reads was kept as one hold | "
            "%u of %u frames play something other than what they collected from the pad\n",
            total.presses - g_atSummary.presses, total.kept - g_atSummary.kept, missed, second,
            g_events[0].presses, g_events[0].lost, g_events[0].incomplete, g_events[0].afterGap,
            g_events[1].presses, g_events[1].lost, g_events[1].incomplete, g_events[1].afterGap,
            g_merged, g_frameMisses, g_frames);
    g_events[0] = g_events[1] = {};
    g_merged = 0;
    g_atSummary = total;
    g_frames = 0;
    g_frameMisses = 0;
    g_lines = 0;
}
