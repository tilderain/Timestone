// Does every press reach a frame? See input_drop_check.h.
#include "../pch.h"
#include "input_drop_check.h"
#include "input_drop_logic.h"
#include "input_latch.h"
#include "input_latch_logic.h"
#include "controller.h"

#include "mk10utils.h"
#include "netplay.h"

#include <XInput.h>
#include <atomic>
#include <cstdio>

extern void HookLog(const char* fmt, ...);

namespace {
using namespace InputDropLogic;

constexpr int kLinesPerGame = 12;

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
uint32_t g_overflows = 0, g_gapResets = 0, g_fast = 0, g_slow = 0, g_intervals = 0;
double g_maxGap = 0;
int g_collapseLines = 0;
int g_spacingLines = 0;
TimelineRead g_live;
ScheduleAudit g_schedule;
uint32_t g_missingDirs = 0, g_newDirs = 0;
struct Opposites { uint32_t sampled, right, left, neutral, restoredRight, restoredLeft, restoredDown, restoredUp; } g_lr{};
uint32_t g_restored[2] = {}; // keyboard, DirectInput
struct Delivery {
    uint32_t live, liveDiff, unobserved, unobservedNonzero, resim, resimDiff, lines;
    uint32_t queued, queueDiff, noQueue;
} g_delivery{};
uint32_t g_frames = 0, g_frameMisses = 0;
int g_lines = 0;
// Keyboard, DirectInput: this game's windows.
struct EventCounts { uint32_t presses, lost, afterGap, incomplete; };
EventCounts g_events[2] = {};
uint32_t g_merged = 0;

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
        total.edges += pad.Count().edges;
        total.merged += pad.Count().merged;
        total.compressed += pad.Count().compressed;
        total.abandoned += pad.Count().abandoned;
        for (int i = 0; i < 3; ++i) total.releaseGaps[i] += pad.Count().releaseGaps[i];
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
    g_ring[written % kRing] = {InputLatch_NowMs(), buttons, leftTrigger, rightTrigger, static_cast<uint8_t>(user)};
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
    if (g_overflowed.exchange(false, std::memory_order_relaxed)) {
        ++g_overflows;
        for (Tracker& pad : g_pads) pad.Forget(0);
    }
}
} // namespace

void InputDropCheck_Read(uint32_t user, uint8_t triggerThreshold,
                         uint16_t rawButtons, uint8_t rawLeft, uint8_t rawRight,
                         uint16_t shownButtons, uint8_t shownLeft, uint8_t shownRight,
                         double now, bool continuing, uint16_t discardedOpposite)
{
    if (!kInputDropCheck || user >= XUSER_MAX_COUNT) return;
    const uint32_t down = Down(rawButtons, rawLeft, rawRight, triggerThreshold);
    const uint32_t shown = Down(shownButtons, shownLeft, shownRight, triggerThreshold);
    Miss misses[kInputs];
    int count = 0;
    Drain();
    Tracker& pad = g_pads[user];
    g_threshold[user] = triggerThreshold;
    const double gap = pad.LastReadMs() < 0 ? 0 : now - pad.LastReadMs();
    if (pad.LastReadMs() >= 0) {
        ++g_intervals;
        if (gap < 8) ++g_fast;
        if (gap > 25) ++g_slow;
        if (gap > g_maxGap) g_maxGap = gap;
    }
    if (!continuing) {
        if (gap >= InputLatchLogic::StaleWindowMs) ++g_gapResets;
        pad.Forget(down);
    }
    count = pad.Read(now, down, shown, misses, kInputs, discardedOpposite);
    if (!Netplay_IsActive()) return;
    const auto& pair = pad.Spacing().example;
    if (pair.first && g_spacingLines < 8) {
        ++g_spacingLines;
        HookLog("Input check: frame=%d XInput=%u pair=%05X->%05X sampled=%.1fms readsApart=%u "
                "lastReadGap=%.1fms\n", Controller_GetExecutingFrame(), user, pair.first,
                pair.second, pair.ms, pair.apart, gap);
    }
    // The dropped bit is the tap: the direction kept is its opposite.
    if (discardedOpposite & 4) ++g_lr.restoredRight;
    if (discardedOpposite & 8) ++g_lr.restoredLeft;
    if (discardedOpposite & 1) ++g_lr.restoredDown;
    if (discardedOpposite & 2) ++g_lr.restoredUp;
    if (const unsigned samples = pad.HorizontalConflict()) {
        if (samples & 0xF000) ++g_lr.sampled;
        else {
            if ((down & 0xC) == 8) ++g_lr.right;
            else if ((down & 0xC) == 4) ++g_lr.left;
            else ++g_lr.neutral;
            if (g_lr.right + g_lr.left + g_lr.neutral <= 8)
                HookLog("Input check: frame=%d delay=%d XInput=%u D-pad latched L+R without sampled overlap "
                        "raw=%X shown=%X samples=%04X readGap=%.1fms\n", Controller_GetExecutingFrame(),
                        Controller_GetDelayFrames(), user, down & 15, shown & 15, samples, gap);
        }
    }
    if (pad.MissingDirs() || pad.NewDirs()) {
        if (g_missingDirs + g_newDirs < 8)
            HookLog("Input check: frame=%d XInput=%u D-pad raw=%X shown=%X intermediate=%04X "
                    "unsampled=%04X readGap=%.1fms\n", Controller_GetExecutingFrame(), user,
                    down & 15, shown & 15, pad.MissingDirs(), pad.NewDirs(), gap);
        g_missingDirs += __builtin_popcount(pad.MissingDirs());
        g_newDirs += __builtin_popcount(pad.NewDirs());
    }
    if (pad.CollapsedLast() && g_collapseLines < 8) {
        ++g_collapseLines;
        HookLog("Input check: frame=%d delay=%d XInput=%u collapsed=%05X raw=%05X shown=%05X "
                "readGap=%.1fms longestRelease=%.1fms\n", Controller_GetExecutingFrame(),
                Controller_GetDelayFrames(), user, pad.CollapsedLast(), down, shown, gap, pad.LongestReleaseMs());
    }
    for (int i = 0; i < count && g_lines < kLinesPerGame; ++i, ++g_lines) {
        const Miss& miss = misses[i];
        char held[32];
        if (miss.heldMs < 0.0) snprintf(held, sizeof(held), "still held");
        else snprintf(held, sizeof(held), "held %.1f ms", miss.heldMs);
        HookLog("Input check: frame=%d a press of %s on controller %u (%s, pressed %.1f ms before a pad read, "
                "reads %.1f ms apart) was not shown to the game%s\n",
                Controller_GetExecutingFrame(), Name(miss.input), user, held, miss.beforeReadMs, miss.readGapMs,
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

void InputDropCheck_Restored(InputDropDevice device)
{
    if (!kInputDropCheck || !Netplay_IsActive()) return;
    ++g_restored[device == InputDropDevice::Keyboard ? 0 : 1];
}

void InputDropCheck_Merged(uint32_t count)
{
    if (!kInputDropCheck || !Netplay_IsActive()) return;
    g_merged += count;
}

void InputDropCheck_Resolved(int32_t frame, uint32_t mask, bool resim, uint32_t recorded)
{
    if (!kInputDropCheck) return;
    if (!resim) {
        g_live.Observe(frame, mask);
        return;
    }
    ++g_delivery.resim;
    if (mask == recorded) return;
    ++g_delivery.resimDiff;
    if (g_delivery.lines++ < 8)
        HookLog("Input check: rollback frame=%d recorded=%08X resolved=%08X\n", frame, recorded, mask);
}

void InputDropCheck_Frame(int32_t frame, int32_t delay, uint32_t collected, uint32_t scheduled,
                          uint32_t recorded, bool playable)
{
    if (!kInputDropCheck) return;
    g_schedule.Queue(frame + delay, scheduled);
    if (playable) {
        if (const auto* original = g_schedule.Find(frame)) {
            ++g_delivery.queued;
            if (original->mask != recorded) {
                ++g_delivery.queueDiff;
                if (g_delivery.lines++ < 8)
                    HookLog("Input check: frame=%d originally queued=%08X recorded=%08X\n",
                            frame, original->mask, recorded);
            }
        } else ++g_delivery.noQueue; // e.g. fill frames on a delay increase
    }
    if (playable && g_live.frame != frame) {
        ++g_delivery.unobserved;
        if (recorded) {
            ++g_delivery.unobservedNonzero;
            if (g_delivery.lines++ < 8)
                HookLog("Input check: frame=%d recorded=%08X no local timeline read\n", frame, recorded);
        }
    } else if (playable) {
        ++g_delivery.live;
        if (!g_live.Matches(recorded)) {
            ++g_delivery.liveDiff;
            if (g_delivery.lines++ < 8)
                HookLog("Input check: live frame=%d recorded=%08X resolved OR=%08X AND=%08X\n",
                        frame, recorded, g_live.any, g_live.all);
        }
    }
    g_live = {};
    ++g_frames;
    if (collected == scheduled) return;
    ++g_frameMisses;
    if (g_lines >= kLinesPerGame) return;
    ++g_lines;
    HookLog("Input check: frame %d collected %08X from the pad, but frame %d (delay %d) queued %08X: "
            "%08X left out, %08X not from this read\n",
            frame, collected, frame + delay, delay, scheduled, collected & ~scheduled,
            scheduled & ~collected);
}

void InputDropCheck_LogGameSummary()
{
    if (!kInputDropCheck) return;
    const Counters total = Total();
    HookLog("Input check: XInput D-pad L+R: sampled overlap=%u, no sampled overlap ending "
            "right=%u left=%u neutral=%u\n", g_lr.sampled, g_lr.right, g_lr.left, g_lr.neutral);
    HookLog("Input check: held direction kept over an opposite tap: XInput right=%u left=%u down=%u up=%u "
            "| keyboard=%u | DirectInput=%u\n", g_lr.restoredRight, g_lr.restoredLeft,
            g_lr.restoredDown, g_lr.restoredUp, g_restored[0], g_restored[1]);
    for (unsigned user = 0; user < XUSER_MAX_COUNT; ++user) {
        if (!g_pads[user].Count().presses) continue;
        const auto& s = g_pads[user].Spacing();
        HookLog("Input check: XInput=%u action pairs <=50ms apart, 0/1/2/3+ reads=%u/%u/%u/%u "
                "same-sample chords=%u excluded groups=%u\n", user, s.spacing[0], s.spacing[1],
                s.spacing[2], s.spacing[3], s.chords, s.excluded);
    }
    HookLog("Input check: queued vs record mismatches=%u/%u frames, no capture target=%u | "
            "XInput D-pad intermediate diagonals=%u unsampled diagonals shown=%u\n",
            g_delivery.queueDiff, g_delivery.queued, g_delivery.noQueue, g_missingDirs, g_newDirs);
    HookLog("Input check: local timeline vs record: live mismatches=%u/%u frames, rollback mismatches=%u/%u reads, "
            "no live read=%u frames (%u nonzero)\n", g_delivery.liveDiff, g_delivery.live,
            g_delivery.resimDiff, g_delivery.resim, g_delivery.unobserved, g_delivery.unobservedNonzero);
    uint32_t pending = 0;
    for (const Tracker& pad : g_pads) pending += pad.Pending();
    HookLog("Input check: XInput sampled presses=%u shown edges=%u extra presses within reads=%u "
            "merged into holds=%u | collapsed release gaps <=8/8-16/>16ms=%u/%u/%u | "
            "pending=%u abandoned=%u ring overflows=%u\n", total.presses, total.edges,
            total.compressed, total.merged, total.releaseGaps[0], total.releaseGaps[1],
            total.releaseGaps[2], pending, total.abandoned, g_overflows);
    HookLog("Input check: XInput intervals=%u <8ms=%u >25ms=%u max=%.1fms resets>=%.0fms=%u\n",
            g_intervals, g_fast, g_slow, g_maxGap, InputLatchLogic::StaleWindowMs, g_gapResets);
    HookLog("Input check: game summary: %u presses on XInput controllers, %u shown only because "
            "the latch kept them, %u not shown (%u of them a second press between two reads) | "
            "keyboard: %u presses, %u not shown, %u reads not latched (+%u after a gap) | "
            "DirectInput pads: %u presses, %u not shown, %u reads not latched (+%u after a gap) | "
            "%u times a button let go and pressed again between two reads was kept as one hold | "
            "%u of %u frames scheduled a different mask than collected\n",
            total.presses, total.kept, total.missed, total.secondPresses,
            g_events[0].presses, g_events[0].lost, g_events[0].incomplete, g_events[0].afterGap,
            g_events[1].presses, g_events[1].lost, g_events[1].incomplete, g_events[1].afterGap,
            g_merged, g_frameMisses, g_frames);
}

void InputDropCheck_Reset()
{
    if (!kInputDropCheck) return;
    g_read.store(g_written.load(std::memory_order_acquire), std::memory_order_release);
    g_overflowed.store(false, std::memory_order_relaxed);
    for (Tracker& pad : g_pads) pad = {};
    g_overflows = g_gapResets = g_intervals = g_fast = g_slow = 0;
    g_maxGap = 0;
    g_collapseLines = 0;
    g_spacingLines = 0;
    g_live = {};
    g_delivery = {};
    g_schedule = {};
    g_missingDirs = g_newDirs = 0;
    g_lr = {};
    g_restored[0] = g_restored[1] = 0;
    g_events[0] = g_events[1] = {};
    g_merged = 0;
    g_frames = 0;
    g_frameMisses = 0;
    g_lines = 0;
}
