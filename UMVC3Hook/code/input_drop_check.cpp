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
#include <cstring>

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
struct StickCount { uint32_t shown, missed, afterOpposite; };
StickCount g_stick[2] = {}; // XInput, DirectInput
struct Delivery {
    uint32_t live, liveDiff, unobserved, unobservedNonzero, resim, resimDiff, lines;
    uint32_t queued, queueDiff, noQueue;
} g_delivery{};
uint32_t g_frames = 0, g_frameMisses = 0;
int g_lines = 0;
// Keyboard, DirectInput: this game's windows.
struct EventCounts { uint32_t presses, lost, afterGap, incomplete; };
EventCounts g_events[2] = {};
uint32_t g_merged = 0, g_blips = 0;
struct Sliced { uint32_t reads, pieces, most; } g_sliced{};
// The last step: the timeline's input against what a local character was left with.
struct Applied { uint32_t characters, atNetRead, notAsked, changed, masked, lines; } g_applied{};
// Read intervals between the two the summary always had: [8,15) and (18,25] ms.
uint32_t g_short = 0, g_long = 0;
// Action buttons shown down at this frame's pad read and at the one before.
uint32_t g_shownNow = 0, g_shownBefore = 0;
uint32_t g_shownNotCollected = 0;
// Offline, the button spacing is logged every kOfflinePairs pairs, counted
// from here: a player can set it beside the same line of a netplay game.
constexpr unsigned kOfflinePairs = 200;
unsigned g_offlineBase[XUSER_MAX_COUNT][4] = {};
// DirectInput pads, by slot.
struct DiPad {
    ButtonSpacing spacing;
    uint32_t keptHold[3], keptAfterRelease, dirPresses, dirMissed, dirKept, dirUnchecked;
    unsigned base[4];
    bool used;
} g_di[4] = {};
int g_diLines = 0;

// A run of frames in which no character read the pad.
struct UnreadRun {
    int32_t first = -1, last = -1;
    uint32_t held = 0, firstPad = 0;
    // FALLBACK'S CHECK, liable to be removed with the fallback input read
    // (controller.cpp, the banner at hkbuttonRemap): only that read can
    // queue a blank with the pad held.
    uint64_t heldBits = 0; // one bit a frame that queued a blank with the pad held, the newest lowest
    InputDropGameState start{};
} g_run;
struct UnreadTotals { uint32_t runs, frames, held, neutralAfter, lines; } g_unread{};

// Closes the open run: `end` is the game's state at the first frame read
// again, null where the game ended inside the run.
void CloseRun(int32_t delay, const InputDropGameState* end)
{
    const int32_t frames = g_run.last - g_run.first + 1;
    const uint64_t tail = delay <= 0 ? 0 : delay >= 64 ? ~0ull : (1ull << delay) - 1;
    // Their blanks are what the frames after the run are played on.
    const uint32_t neutralAfter = end ? __builtin_popcountll(g_run.heldBits & tail) : 0;
    ++g_unread.runs;
    g_unread.frames += frames;
    g_unread.held += g_run.held;
    g_unread.neutralAfter += neutralAfter;
    if (g_unread.lines < 16) {
        ++g_unread.lines;
        char after[96] = "no read frame followed it";
        if (end)
            snprintf(after, sizeof(after), "then step %d, action %d (theirs %d)", end->step,
                     end->action[0], end->action[1]);
        const InputDropGameState& s = g_run.start;
        HookLog("Input check: frames %d-%d (%d): no character read the pad | at its start game step %d, "
                "action %d flags %08X unit %08X (theirs %d flags %08X unit %08X); %s | pad held on %u "
                "of them (first %08X); %u frame(s) after it played as neutral with the pad held "
                "(delay %d)\n",
                g_run.first, g_run.last, frames, s.step, s.action[0], s.chrFlags[0], s.unitFlags[0],
                s.action[1], s.chrFlags[1], s.unitFlags[1], after, g_run.held, g_run.firstPad,
                neutralAfter, delay);
    }
    g_run = {};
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
        total.edges += pad.Count().edges;
        total.merged += pad.Count().merged;
        total.compressed += pad.Count().compressed;
        total.abandoned += pad.Count().abandoned;
        for (int i = 0; i < 3; ++i) total.releaseGaps[i] += pad.Count().releaseGaps[i];
        for (int i = 0; i < 3; ++i) total.keptHold[i] += pad.Count().keptHold[i];
        total.keptAfterRelease += pad.Count().keptAfterRelease;
        total.releases += pad.Count().releases;
        total.releasesLate += pad.Count().releasesLate;
        for (int i = 0; i < 3; ++i) total.releaseWait[i] += pad.Count().releaseWait[i];
        total.releaseWaitMs += pad.Count().releaseWaitMs;
        if (pad.Count().releaseWaitMost > total.releaseWaitMost)
            total.releaseWaitMost = pad.Count().releaseWaitMost;
        total.heldPastRelease += pad.Count().heldPastRelease;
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
                         double now, bool continuing, uint16_t discardedOpposite,
                         uint32_t releaseBlips)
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
        else if (gap < 15) ++g_short;
        if (gap > 25) ++g_slow;
        else if (gap > 18) ++g_long;
        if (gap > g_maxGap) g_maxGap = gap;
    }
    if (!continuing) {
        if (gap >= InputLatch_StaleMs()) ++g_gapResets;
        pad.Forget(down);
    }
    // A tap left out on purpose is not a press the game is owed.
    count = pad.Read(now, down, shown, misses, kInputs, discardedOpposite | releaseBlips);
    g_shownNow |= shown & ButtonSpacing::kXInputActions;
    const unsigned* spacing = pad.Spacing().spacing;
    unsigned* base = g_offlineBase[user];
    if (!Netplay_IsActive()) {
        const unsigned pairs = spacing[0] + spacing[1] + spacing[2] + spacing[3] -
                               (base[0] + base[1] + base[2] + base[3]);
        if (pairs >= kOfflinePairs) {
            HookLog("Input check: offline: XInput=%u action pairs <=50ms apart, 0/1/2/3+ reads=%u/%u/%u/%u\n",
                    user, spacing[0] - base[0], spacing[1] - base[1], spacing[2] - base[2],
                    spacing[3] - base[3]);
            for (int i = 0; i < 4; ++i) base[i] = spacing[i];
        }
        return;
    }
    for (int i = 0; i < 4; ++i) base[i] = spacing[i];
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
    if (pad.HeldPastRelease() && g_lines < kLinesPerGame) {
        ++g_lines;
        HookLog("Input check: frame=%d XInput=%u inputs %05X were shown down by a read at which they "
                "were up, and by the read before (raw=%05X shown=%05X readGap=%.1fms)\n",
                Controller_GetExecutingFrame(), user, pad.HeldPastRelease(), down, shown, gap);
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

void InputDropCheck_DiPress(uint32_t slot, uint32_t timeMs, uint32_t bit)
{
    if (!kInputDropCheck || slot >= 4) return;
    g_di[slot].spacing.actions = ~0u;
    g_di[slot].spacing.Press(timeMs, bit);
}

void InputDropCheck_DiRead(uint32_t slot, const InputDropDiRead& read)
{
    if (!kInputDropCheck || slot >= 4) return;
    DiPad& pad = g_di[slot];
    if (!read.latched) { // nothing is compared across a break
        pad.spacing.previous = {};
        pad.spacing.count = 0;
        return;
    }
    pad.spacing.Read(read.edges, read.merged);
    const unsigned* spacing = pad.spacing.spacing;
    if (!Netplay_IsActive()) {
        const unsigned pairs = spacing[0] + spacing[1] + spacing[2] + spacing[3] -
                               (pad.base[0] + pad.base[1] + pad.base[2] + pad.base[3]);
        if (pairs >= kOfflinePairs) {
            HookLog("Input check: offline: DirectInput=%u button pairs <=50ms apart, 0/1/2/3+ reads=%u/%u/%u/%u\n",
                    slot, spacing[0] - pad.base[0], spacing[1] - pad.base[1],
                    spacing[2] - pad.base[2], spacing[3] - pad.base[3]);
            for (int i = 0; i < 4; ++i) pad.base[i] = spacing[i];
        }
        return;
    }
    for (int i = 0; i < 4; ++i) pad.base[i] = spacing[i];
    pad.used = true;
    for (int i = 0; i < 3; ++i) pad.keptHold[i] += read.keptHold[i];
    pad.keptAfterRelease += read.keptAfterRelease;
    pad.dirPresses += read.dirPresses;
    pad.dirMissed += __builtin_popcount(read.dirMissed);
    pad.dirKept += __builtin_popcount(read.dirKept);
    if (read.dirUnchecked) ++pad.dirUnchecked;
    const auto& pair = pad.spacing.example;
    if (pair.first && g_diLines < 8) {
        ++g_diLines;
        HookLog("Input check: frame=%d DirectInput=%u pair=%08X->%08X times %.0fms apart readsApart=%u "
                "lastReadGap=%ums\n", Controller_GetExecutingFrame(), slot, pair.first, pair.second,
                pair.ms, pair.apart, read.readGapMs);
    }
    if (read.dirMissed && g_diLines < 12) {
        ++g_diLines;
        HookLog("Input check: frame=%d DirectInput=%u a direction (pad mask %05X) went down and up "
                "again between two reads %u ms apart, and no read showed it (a tap against the "
                "opposite direction, held now or just before, is not kept)\n",
                Controller_GetExecutingFrame(), slot, read.dirMissed,
                read.readGapMs);
    }
}

void InputDropCheck_Restored(InputDropDevice device)
{
    if (!kInputDropCheck || !Netplay_IsActive()) return;
    ++g_restored[device == InputDropDevice::Keyboard ? 0 : 1];
}

void InputDropCheck_Stick(bool directInput, uint32_t shown, uint32_t missed, uint32_t afterOpposite)
{
    if (!kInputDropCheck || !Netplay_IsActive()) return;
    StickCount& count = g_stick[directInput];
    count.shown += __builtin_popcount(shown);
    count.missed += __builtin_popcount(missed);
    count.afterOpposite += __builtin_popcount(afterOpposite);
}

void InputDropCheck_Merged(uint32_t count)
{
    if (!kInputDropCheck || !Netplay_IsActive()) return;
    g_merged += count;
}

void InputDropCheck_Sliced(uint32_t pieces)
{
    if (!kInputDropCheck || !Netplay_IsActive()) return;
    ++g_sliced.reads;
    g_sliced.pieces += pieces;
    if (pieces > g_sliced.most) g_sliced.most = pieces;
}

void InputDropCheck_Blips(uint32_t count)
{
    if (!kInputDropCheck || !Netplay_IsActive()) return;
    g_blips += count;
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

void InputDropCheck_Applied(int32_t frame, bool asked, bool atNetRead, uint32_t given,
                            uint32_t org, uint32_t pause, uint32_t recorded)
{
    if (!kInputDropCheck) return;
    ++g_applied.characters;
    if (atNetRead) ++g_applied.atNetRead;
    const char* what = nullptr;
    if (!asked) {
        if (!recorded) return;
        ++g_applied.notAsked;
        what = "took its input without the timeline being asked";
    } else if ((org ^ given) & ~0xFu) {
        ++g_applied.changed;
        what = "was left with other buttons than the timeline gave";
    } else if (pause & given & ~0xFu) {
        ++g_applied.masked;
        what = "had buttons the timeline holds down masked by the pause rule";
    }
    if (what && g_applied.lines < 8) {
        ++g_applied.lines;
        HookLog("Input check: frame=%d a local character %s: given=%08X mOrg=%08X mPause=%08X "
                "recorded=%08X\n", frame, what, given, org, pause, recorded);
    }
}

bool InputDropCheck_UnreadOpen()
{
    if (!kInputDropCheck) return false;
    return g_run.first >= 0;
}

void InputDropCheck_Unread(int32_t frame, int32_t delay, bool unread, uint32_t pad, bool blank,
                           const InputDropGameState* state)
{
    if (!kInputDropCheck) return;
    if (!unread) {
        if (g_run.first >= 0) CloseRun(delay, state);
        return;
    }
    if (g_run.first >= 0 && frame != g_run.last + 1) CloseRun(delay, nullptr);
    if (g_run.first < 0) {
        g_run.first = frame;
        if (state) g_run.start = *state;
    }
    g_run.last = frame;
    g_run.heldBits = g_run.heldBits << 1 | (blank ? 1 : 0);
    if (pad) {
        ++g_run.held;
        if (!g_run.firstPad) g_run.firstPad = pad;
    }
}

bool InputDropCheck_Frame(int32_t frame, int32_t delay, uint32_t collected, uint32_t scheduled,
                          uint32_t recorded, bool playable, bool fight)
{
    if (!kInputDropCheck) return false;
    const bool unread = playable && g_live.frame != frame;
    // An action button shown down by two pad reads running, and a frame that
    // read the pad and collected nothing at all: the step this check does not
    // otherwise cover (bindings, the pad or keyboard source, focus). A button
    // bound to nothing does this too.
    const uint32_t shownHeld = g_shownNow & g_shownBefore;
    g_shownBefore = g_shownNow;
    g_shownNow = 0;
    if (playable && !unread && shownHeld && !collected) {
        if (++g_shownNotCollected <= 4)
            HookLog("Input check: frame=%d XInput buttons %05X shown down for two reads, and the "
                    "frame collected nothing\n", frame, shownHeld);
    }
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
    if (unread) {
        ++g_delivery.unobserved;
        if (recorded && fight) {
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
    if (collected == scheduled) return unread;
    ++g_frameMisses;
    if (g_lines >= kLinesPerGame) return unread;
    ++g_lines;
    HookLog("Input check: frame %d collected %08X from the pad, but frame %d (delay %d) queued %08X: "
            "%08X left out, %08X not from this read\n",
            frame, collected, frame + delay, delay, scheduled, collected & ~scheduled,
            scheduled & ~collected);
    return unread;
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
    if (g_stick[0].shown | g_stick[0].missed | g_stick[1].shown | g_stick[1].missed)
        HookLog("Input check: left stick: XInput %u directions shown by a read, %u flicks between "
                "two reads kept by the latch, %u not kept (the opposite direction held just before) "
                "| DirectInput %u, %u, %u\n",
                g_stick[0].shown, g_stick[0].missed - g_stick[0].afterOpposite, g_stick[0].afterOpposite,
                g_stick[1].shown, g_stick[1].missed - g_stick[1].afterOpposite, g_stick[1].afterOpposite);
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
            "no live read=%u frames (%u nonzero in the fight)\n", g_delivery.liveDiff, g_delivery.live,
            g_delivery.resimDiff, g_delivery.resim, g_delivery.unobserved, g_delivery.unobservedNonzero);
    uint32_t pending = 0;
    for (const Tracker& pad : g_pads) pending += pad.Pending();
    HookLog("Input check: XInput sampled presses=%u shown edges=%u extra presses within reads=%u "
            "merged into holds=%u | collapsed release gaps <=8/8-16/>16ms=%u/%u/%u | "
            "pending=%u abandoned=%u ring overflows=%u\n", total.presses, total.edges,
            total.compressed, total.merged, total.releaseGaps[0], total.releaseGaps[1],
            total.releaseGaps[2], pending, total.abandoned, g_overflows);
    HookLog("Input check: XInput intervals=%u <8ms=%u >25ms=%u max=%.1fms resets>=%.0fms=%u | "
            "8-15ms=%u 18-25ms=%u\n",
            g_intervals, g_fast, g_slow, g_maxGap, InputLatch_StaleMs(), g_gapResets,
            g_short, g_long);
    HookLog("Input check: XInput taps only the latch showed, held <4/4-8/>=8ms=%u/%u/%u, %u of them "
            "within %.0f ms of the same button being let go | %u frames collected nothing with a "
            "button shown down for two reads\n",
            total.keptHold[0], total.keptHold[1], total.keptHold[2], total.keptAfterRelease,
            kBounceMs, g_shownNotCollected);
    // The pad's part only: the frame that plays the release is the input
    // delay later, as for a press.
    HookLog("Input check: XInput releases=%u, shown up %.1f ms after on average (longest %.1f ms), "
            "<=8/8-17/>17ms=%u/%u/%u, %u not by the first read after | %u times a read showed an "
            "input down that was up at that read and shown down the read before\n",
            total.releases, total.releases ? total.releaseWaitMs / total.releases : 0.0,
            total.releaseWaitMost, total.releaseWait[0], total.releaseWait[1], total.releaseWait[2],
            total.releasesLate, total.heldPastRelease);
    HookLog("Input check: timeline to character: %u local character reads, %u given at the game's "
            "network input read | %u took input without the timeline, %u left with other buttons "
            "than given, %u with held buttons masked by the pause rule\n",
            g_applied.characters, g_applied.atNetRead, g_applied.notAsked, g_applied.changed,
            g_applied.masked);
    // Shown a frame at a time only with [Input] SliceLateReads=1; counted either way.
    HookLog("Input check: %u late reads had input that changed inside them, over %u frames in all "
            "(most in one: %u)\n",
            g_sliced.reads, g_sliced.pieces, g_sliced.most);
    HookLog("Input check: %u taps not shown on any device: the same button had been let go the "
            "read before (a switch bouncing as it is released)\n", g_blips);
    for (unsigned slot = 0; slot < 4; ++slot) {
        const DiPad& pad = g_di[slot];
        if (!pad.used) continue;
        const auto& s = pad.spacing;
        HookLog("Input check: DirectInput=%u button pairs <=50ms apart, 0/1/2/3+ reads=%u/%u/%u/%u "
                "same-time chords=%u excluded groups=%u | taps only the latch showed, held "
                "<4/4-8/>=8ms=%u/%u/%u, %u of them within %.0f ms of the same button being let go | "
                "hat and axes: %u directions pressed, %u taps only the latch showed, %u let go "
                "before a read showed them, %u reads not followed\n", slot, s.spacing[0], s.spacing[1], s.spacing[2], s.spacing[3],
                s.chords, s.excluded, pad.keptHold[0], pad.keptHold[1], pad.keptHold[2],
                pad.keptAfterRelease, kBounceMs, pad.dirPresses, pad.dirKept, pad.dirMissed,
                pad.dirUnchecked);
    }
    if (g_run.first >= 0) CloseRun(0, nullptr);
    HookLog("Input check: %u runs (%u frames) in which no character read the pad; the pad was held "
            "on %u of the frames, and %u frames after a run played as neutral with the pad held\n",
            g_unread.runs, g_unread.frames, g_unread.held, g_unread.neutralAfter);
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
    g_stick[0] = g_stick[1] = {};
    g_events[0] = g_events[1] = {};
    g_merged = g_blips = 0;
    g_applied = {};
    g_sliced = {};
    g_frames = 0;
    g_frameMisses = 0;
    g_lines = 0;
    g_short = g_long = 0;
    g_shownNow = g_shownBefore = g_shownNotCollected = 0;
    std::memset(g_offlineBase, 0, sizeof(g_offlineBase));
    g_run = {};
    g_unread = {};
    for (DiPad& pad : g_di) pad = {};
    g_diLines = 0;
}
