#!/usr/bin/env python3
"""Native checks for the replay file format: what is written reads back the same."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def run_binary(binary, **options):
    """Runs a test program. Killed by a signal before it could say anything is
    the sanitizer failing to start (seen in sandboxes), not the test: again."""
    for attempt in range(4):
        result = subprocess.run([str(binary)], stderr=subprocess.PIPE, text=True,
                                **{k: v for k, v in options.items() if k != "text"}
                                if "capture_output" not in options else {"stdout": subprocess.PIPE})
        if result.returncode >= 0 or "Assertion" in result.stderr or attempt == 3:
            break
    if result.returncode != 0:
        raise AssertionError(f"{binary} failed ({result.returncode}):\n{result.stderr[-2000:]}")
    return result
CODE = ROOT / "UMVC3Hook/code"

HARNESS = r'''
#include <cassert>
#include <cstdio>

std::vector<uint32_t> MakeInputs(int frames) {
    std::vector<uint32_t> pairs;
    uint32_t state = 12345;
    uint32_t p1 = 0, p2 = 0;
    for (int i = 0; i < frames; ++i) {
        state = state * 1664525u + 1013904223u;
        if ((state >> 28) < 4) p1 = (state >> 8) & 0xFFFFF; // changes every few frames
        if ((state >> 24 & 0xF) < 2) p2 = (state >> 4) & 0xFFFFF;
        pairs.push_back(p1);
        pairs.push_back(p2);
    }
    return pairs;
}

ReplayFileHeader MakeHeader(bool packed) {
    ReplayFileHeader header = {};
    memcpy(header.magic, "TSRP", 4);
    header.version = kReplayVersion;
    header.headerSize = sizeof(header);
    header.flags = packed ? uint32_t(REPLAY_FLAG_PACKED) : 0u;
    header.winner = kReplayNoWinner;
    header.seed = 0xCAFEF00D;
    return header;
}

// A whole file: the inputs in chunks of `chunk` frames, a check every 60.
std::vector<uint8_t> MakeFile(bool packed, const std::vector<uint32_t>& pairs, int chunk,
                              std::vector<size_t>* chunkEnds = nullptr) {
    std::vector<uint8_t> file(1 << 20);
    const ReplayFileHeader header = MakeHeader(packed);
    memcpy(file.data(), &header, sizeof(header));
    Out out = {file.data() + sizeof(header), file.size() - sizeof(header)};
    const int frames = int(pairs.size() / 2);
    for (int first = 0; first < frames; first += chunk) {
        const int count = frames - first < chunk ? frames - first : chunk;
        PutInputs(out, REPLAY_CHUNK_INPUTS, &pairs[size_t(first) * 2], first, count, packed);
        if (chunkEnds) chunkEnds->push_back(sizeof(header) + out.size);
        ReplayCheck check = {first + count, 0x1000u + first, {1, 2, 3, 0xFFFFFFFF}, {9, 8, 7, 6, 5, 4}};
        PutChecks(out, &check, 1, packed);
        if (chunkEnds) chunkEnds->push_back(sizeof(header) + out.size);
    }
    assert(out.ok);
    file.resize(sizeof(header) + out.size);
    return file;
}
'''

ROUND_TRIP = r'''
int main() {
    const std::vector<uint32_t> pairs = MakeInputs(5000);
    size_t sizes[2] = {};
    for (int packed = 0; packed < 2; ++packed) {
        std::vector<uint8_t> file = MakeFile(packed != 0, pairs, 60);
        // Rollbacks, a desync, an end.
        std::vector<uint8_t> more(4096);
        Out out = {more.data(), more.size()};
        size_t chunk = BeginChunk(out, REPLAY_CHUNK_ROLLBACK);
        PutRollbackEvent(out, {false, 100, 7, 0}, packed != 0);
        PutRollbackEvent(out, {true, 103, 0x10, 0x8010}, packed != 0);
        EndChunk(out, chunk);
        chunk = BeginChunk(out, REPLAY_CHUNK_DESYNC);
        PutNum(out, 4000, packed != 0);
        PutNum(out, 2, packed != 0);
        for (uint32_t frame : {3999u, 4000u}) {
            PutNum(out, frame, packed != 0);
            PutNum(out, 3, packed != 0);
            PutNum(out, 0xAAAA0000u + frame, packed != 0);
            PutNum(out, 0xBBBB0000u + frame, packed != 0);
        }
        EndChunk(out, chunk);
        const ReplayCheck own[2] = {{3999, 0xAAAA0000u + 3999, {1, 2, 3, 4}, {5, 6, 7, 8, 9, 10}},
                                    {4000, 0xAAAA0000u + 4000, {11, 12, 13, 0xFFFFFFFF}, {0, 0, 0, 0, 0, 77}}};
        PutChecks(out, own, 2, packed != 0, REPLAY_CHUNK_DESYNC_PARTS);
        PutEnd(out, REPLAY_END_RESULT, 1, 5000, packed != 0);
        assert(out.ok);
        file.insert(file.end(), more.begin(), more.begin() + out.size);
        sizes[packed] = file.size();

        ReplayFile read;
        assert(Replay_Parse(file.data(), file.size(), &read));
        assert(read.validBytes == file.size());
        assert(read.inputs == pairs);
        assert(read.tail.empty());
        assert(read.checks.size() == 84);
        assert(read.checks[1].frame == 120 && read.checks[1].checksum == 0x1000u + 60);
        assert(read.checks[1].parts[3] == 0xFFFFFFFF && read.checks[1].rng[5] == 4);
        assert(read.rollbacks.size() == 2);
        assert(!read.rollbacks[0].misprediction && read.rollbacks[0].frame == 100 && read.rollbacks[0].used == 7);
        assert(read.rollbacks[1].misprediction && read.rollbacks[1].used == 0x10 && read.rollbacks[1].actual == 0x8010);
        assert(read.desync.size() == 2 && read.desync[1].frame == 4000 && read.desync[1].remote == 0xBBBB0000u + 4000);
        // The desync's own parts are kept apart from the game's checks.
        assert(read.desyncParts.size() == 2 && read.desyncParts[0].frame == 3999 && read.desyncParts[0].rng[0] == 5);
        assert(read.desyncParts[1].checksum == 0xAAAA0000u + 4000 && read.desyncParts[1].parts[3] == 0xFFFFFFFF &&
               read.desyncParts[1].rng[5] == 77);
        assert(read.ended);
        // The header was not closed, so the end chunk fills it in.
        assert(read.header.endReason == REPLAY_END_RESULT && read.header.winner == 1 && read.header.frames == 5000);
        assert(read.header.seed == 0xCAFEF00D);
    }
    // Packing is the point of the flag.
    assert(sizes[1] * 3 < sizes[0]);
    printf("%zu %zu\n", sizes[0], sizes[1]);
    return 0;
}
'''

CUT_OFF = r'''
int main() {
    const std::vector<uint32_t> pairs = MakeInputs(600);
    std::vector<size_t> ends;
    const std::vector<uint8_t> file = MakeFile(true, pairs, 60, &ends);
    // Cut anywhere: what parses is exactly the whole chunks before the cut.
    for (size_t size = sizeof(ReplayFileHeader); size <= file.size(); ++size) {
        ReplayFile read;
        assert(Replay_Parse(file.data(), size, &read));
        size_t whole = sizeof(ReplayFileHeader);
        size_t chunks = 0;
        for (size_t end : ends)
            if (end <= size) { whole = end; ++chunks; }
        assert(read.validBytes == whole);
        assert(read.inputs.size() == ((chunks + 1) / 2) * 60 * 2);
        assert(read.checks.size() == chunks / 2);
        assert(!read.ended);
        for (size_t i = 0; i < read.inputs.size(); ++i) assert(read.inputs[i] == pairs[i]);
    }
    // Shorter than a header, or not ours.
    ReplayFile read;
    assert(!Replay_Parse(file.data(), sizeof(ReplayFileHeader) - 1, &read));
    std::vector<uint8_t> other = file;
    other[0] = 'X';
    assert(!Replay_Parse(other.data(), other.size(), &read));
    return 0;
}
'''

CHUNKS = r'''
int main() {
    const std::vector<uint32_t> pairs = MakeInputs(120);
    std::vector<uint8_t> file = MakeFile(true, pairs, 60);
    std::vector<uint8_t> more(4096);
    Out out = {more.data(), more.size()};
    // A chunk of a kind this build does not know is passed over.
    size_t chunk = BeginChunk(out, 200);
    for (int i = 0; i < 37; ++i) PutByte(out, uint8_t(0x80 | i));
    EndChunk(out, chunk);
    // A crash's tail follows the final frames and is kept apart from them.
    const uint32_t tail[] = {1, 2, 1, 2, 3, 4};
    PutInputs(out, REPLAY_CHUNK_TAIL, tail, 120, 3, true);
    const size_t good = out.size;
    // Final frames after a tail, or frames that do not follow on, end the reading.
    PutInputs(out, REPLAY_CHUNK_INPUTS, tail, 120, 3, true);
    assert(out.ok);
    file.insert(file.end(), more.begin(), more.begin() + out.size);
    ReplayFile read;
    assert(Replay_Parse(file.data(), file.size(), &read));
    assert(read.inputs == pairs);
    assert(read.tail == std::vector<uint32_t>(tail, tail + 6));
    assert(read.validBytes == file.size() - (out.size - good));

    std::vector<uint8_t> gap = MakeFile(true, pairs, 60);
    Out late = {more.data(), more.size()};
    PutInputs(late, REPLAY_CHUNK_INPUTS, tail, 125, 3, true); // frames 120..124 missing
    const size_t before = gap.size();
    gap.insert(gap.end(), more.begin(), more.begin() + late.size);
    assert(Replay_Parse(gap.data(), gap.size(), &read));
    assert(read.inputs == pairs && read.validBytes == before);

    // A buffer too small is reported, never overrun.
    uint8_t tiny[16];
    Out small = {tiny, sizeof(tiny)};
    PutInputs(small, REPLAY_CHUNK_INPUTS, pairs.data(), 0, 60, true);
    assert(!small.ok && small.size <= sizeof(tiny));
    return 0;
}
'''

# The playback controller against a stand-in game: frames are numbers, a
# snapshot is the fact that one was saved, and a re-simulation moves the frame.
PLAY_PRELUDE = r"""
#include <algorithm>
#include <atomic>
#include <cassert>
#include <climits>
#include <cstdio>
#include <cstring>
#include <set>
#define UMVC3HOOK_VERSION "test"
void HookLog(const char*, ...) {}
static constexpr int ROLLBACK_PINNED = 16;
int32_t simFrame = 0; // the next frame the game simulates
int32_t pins[ROLLBACK_PINNED];
int pinCount = 0, mostPins = 0;
int32_t ring[16];
std::set<int32_t> snapshots;
std::vector<std::pair<int32_t, int32_t>> resims;
uint32_t stateChecksum = 7;
bool resimBreaksState = false;
void ResetGame() {
    simFrame = 0; pinCount = 0; snapshots.clear();
    for (int32_t& pin : pins) pin = -1;
    for (int32_t& frame : ring) frame = -1;
}
bool Rollback_PinFrame(int32_t frame) {
    for (int32_t pin : pins) if (pin == frame) return true;
    for (int32_t& pin : pins) if (pin < 0) { pin = frame; mostPins = std::max(mostPins, ++pinCount); return true; }
    return false;
}
void Rollback_UnpinFrame(int32_t frame) {
    for (int32_t& pin : pins) if (pin == frame) { pin = -1; --pinCount; snapshots.erase(frame); }
}
bool Rollback_HasSnapshot(int32_t frame) { return snapshots.count(frame) != 0; }
void Rollback_SaveSnapshot(int32_t frame) {
    bool pinned = false;
    for (int32_t pin : pins) pinned = pinned || pin == frame;
    if (!pinned) {
        int32_t& slot = ring[frame % 16];
        bool slotPinned = false;
        for (int32_t pin : pins) slotPinned = slotPinned || pin == slot;
        if (slot >= 0 && !slotPinned) snapshots.erase(slot);
        slot = frame;
    }
    snapshots.insert(frame);
}
void Rollback_ReSimulate(int32_t start, int32_t end) {
    assert(snapshots.count(start) && end > start);
    resims.push_back({start, end});
    simFrame = end;
    if (resimBreaksState) ++stateChecksum;
}
void Controller_SetFrameCounter(int32_t frame) { simFrame = frame; }
std::vector<std::pair<int32_t, int32_t>> traced;
void Replay_TraceRollback(int32_t start, int32_t live) { traced.push_back({start, live}); }
void Replay_TraceRollbackDone() {}
uint32_t Controller_ChecksumNow(uint32_t parts[4]) {
    for (int i = 0; i < 4; ++i) parts[i] = stateChecksum + i;
    return stateChecksum;
}
"""

PLAY_HARNESS = r"""
constexpr int32_t kIntro = 120; // frames before the fight
int32_t StepOf(int32_t frame) { return frame < kIntro ? 1 : 5; }
bool checksMatch = true;
int restarts = 0, checked = 0;

int32_t firstEvent = 0, lastEvent = INT32_MAX;
// The opponent's input each frame was first simulated with, live.
std::vector<uint32_t> liveInputs;
void Open(int32_t frames, ReplayMode mode, std::vector<ReplayRollbackEvent> rollbacks = {}) {
    ResetGame();
    restarts = checked = 0;
    resims.clear();
    traced.clear();
    liveInputs.assign(frames, 0);
    g_play = Playback{};
    for (int32_t f = 0; f < frames; ++f) {
        g_play.file.inputs.push_back(0x100000u + f);
        g_play.file.inputs.push_back(0x200000u + f);
        if (f > 0 && f % 60 == 0) g_play.file.checks.push_back({f, uint32_t(f), {}, {}});
    }
    g_play.file.header.gameId = 3;
    g_play.file.header.localSide = 0;
    g_play.file.header.desyncFrame = g_play.file.header.crashFrame = -1;
    g_play.file.rollbacks = rollbacks;
    g_play.mode = mode;
    g_play.frames = frames;
    g_play.firstEvent = firstEvent;
    g_play.lastEvent = lastEvent;
    if (mode != ReplayMode::Watch) BuildTestEvents();
    g_play.launchPending = true;
    uint32_t id = 0;
    assert(Replay_TakeLaunch(&id) && id == 3 && Replay_IsPlaying());
    assert(!Replay_TakeLaunch(&id));
}

// One tick of the frame stepper. False when nothing was simulated.
bool Tick() {
    int32_t ahead = 0;
    const ReplayStep step = Replay_PlayNext(simFrame, StepOf(simFrame), &ahead);
    if (step == ReplayStep::Restart) {
        ++restarts;
        ResetGame(); // the start-up barrier frees every snapshot
        return false;
    }
    if (step == ReplayStep::Hold) return false;
    assert(ahead >= 0 && ahead <= 8);
    int32_t frame = simFrame;
    Replay_PlayBeforeFrame(frame, Replay_RollsBackInStep(StepOf(frame)));
    if (simFrame != frame) return true; // gone back: nothing more this tick
    if (ahead > 0 && StepOf(frame) == 5) Rollback_SaveSnapshot(frame);
    const int32_t live = frame + ahead; // the frame that is drawn
    // The taken-over team's pad is read on the frames that are played live.
    if (Replay_PlayTakeoverTeam() >= 0) Replay_PlayRecordInput(Replay_PlayTakeoverTeam(), live, 0x900000u + live);
    if (const ReplayGame* game = PlayGame())
        if (size_t(live) < liveInputs.size()) liveInputs[live] = game->inputs[size_t(live) * 2 + 1];
    simFrame = live + 1;
    if (const ReplayGame* game = PlayGame())
        for (const ReplayCheck& check : game->checks)
            if (check.frame == live) { ++checked; Replay_PlayOnCheck(live, checksMatch); }
    for (int32_t key : g_play.keys) assert(Rollback_HasSnapshot(key));
    assert(std::is_sorted(g_play.keys.begin(), g_play.keys.end()));
    return true;
}
int32_t Shown() { return simFrame - 1; }
void RunTo(int32_t frame) { while (simFrame < frame) Tick(); }
void Settle() { for (int i = 0; i < 100000 && (g_play.seekTarget >= 0 || g_play.restartWanted || g_play.jumpKey >= 0); ++i) Tick(); assert(g_play.seekTarget < 0); }
void Press(bool ReplayControls::*button) { ReplayControls controls = {}; controls.*button = true; Replay_PlayControls(controls); }
"""

PLAY_THROUGH = r"""
int main() {
    for (int speed : {1, 2, 4, 8}) {
        Open(5000, ReplayMode::Watch);
        for (int s = 1; s < speed; s *= 2) Press(&ReplayControls::faster);
        assert(g_play.speed == speed);
        int ticks = 0;
        while (!g_play.ended) { Tick(); assert(++ticks < 100000); }
        // Every frame was simulated and none past the last; then it stands.
        assert(simFrame == 5000 && restarts == 0);
        assert(!Tick() && !Tick() && simFrame == 5000);
        if (speed == 1) assert(ticks == 5001 && checked == 83);
        else assert(ticks < 5000 / speed + 200);
        // The first frame of the fight is kept, and of the rest one per
        // stretch: fourteen stretches of 256 do not cover 5000 frames, so 512.
        assert(g_play.firstFightKey == kIntro && g_play.keys.front() == kIntro);
        assert(g_play.keyInterval == 512 && g_play.keys.size() >= 9 && g_play.keys.size() <= 11);
        // Confirm again: from the top.
        Press(&ReplayControls::pause);
        Settle();
        assert(restarts == 1 && !g_play.paused && !g_play.ended);
        Replay_Close();
        assert(!Replay_IsPlaying() && pinCount == 0);
    }
    // A long one: the kept snapshots thin out instead of running out.
    Open(40000, ReplayMode::Watch);
    while (!g_play.ended) Tick();
    assert(mostPins <= ROLLBACK_PINNED && g_play.keyInterval > 256);
    assert(g_play.keys.size() >= 8);
    for (size_t i = 2; i < g_play.keys.size(); ++i)
        assert(g_play.keys[i] - g_play.keys[i - 1] <= 2 * g_play.keyInterval);
    return 0;
}
"""

PLAY_SEEK = r"""
int main() {
    Open(6000, ReplayMode::Watch);
    RunTo(1000);
    // Forward five seconds, without drawing most of it.
    int32_t shown = Shown();
    Press(&ReplayControls::forward);
    int ticks = 0;
    while (g_play.seekTarget >= 0) { Tick(); ++ticks; }
    assert(Shown() == shown + 300 && ticks <= 300 / 9 + 3 && resims.empty() && restarts == 0);
    // Twice in a row: the second starts from where the first was going.
    Press(&ReplayControls::forward);
    Press(&ReplayControls::forward);
    Settle();
    assert(Shown() == shown + 900);

    // Back five seconds: from the kept snapshot before it, not from the top.
    shown = Shown();
    Press(&ReplayControls::back);
    Settle();
    assert(Shown() == shown - 300 && restarts == 0 && resims.size() == 1);
    assert(resims[0].first <= shown - 300 && resims[0].first > shown - 300 - 256);
    assert(resims[0].second == resims[0].first + 1);
    // A check on the way was asked whether that held (the undrawn frames
    // stop on it), and it did.
    const int32_t firstCheck = (resims[0].first / 60 + 1) * 60;
    assert(firstCheck <= Shown() || g_play.verifyFrom >= 0);
    RunTo(simFrame + 70);
    assert(g_play.verifyFrom < 0 && !g_play.keysBad && !g_play.mismatch);

    // Before the fight there is nothing kept: from the top.
    for (int i = 0; i < 8; ++i) Press(&ReplayControls::back);
    Settle();
    if (restarts != 1 || Shown() != 0) fprintf(stderr, "restarts %d shown %d\n", restarts, Shown());
    assert(restarts == 1 && Shown() == 0);

    // Paused: one frame either way.
    RunTo(2000);
    Press(&ReplayControls::pause);
    assert(!Tick() && simFrame == 2000);
    Press(&ReplayControls::forward);
    assert(Tick() && !Tick() && simFrame == 2001);
    Press(&ReplayControls::back);
    Settle();
    assert(Shown() == 1999 && g_play.paused && !Tick());
    Press(&ReplayControls::pause);
    assert(Tick());

    // A snapshot that does not give the game back: found by the next check,
    // then the same frames again from the top, and no snapshot after that.
    RunTo(3000);
    const int before = restarts;
    Press(&ReplayControls::back);
    checksMatch = false;
    while (!g_play.keysBad) Tick();
    checksMatch = true;
    const int32_t failedAt = g_play.seekTarget;
    assert(failedAt > 0 && failedAt % 60 == 0);
    Settle();
    assert(restarts == before + 1 && Shown() == failedAt && g_play.keys.empty() && pinCount == 0);
    RunTo(failedAt + 500);
    assert(g_play.keys.empty() && !g_play.mismatch);
    Press(&ReplayControls::back);
    Settle();
    assert(restarts == before + 2);

    // Past the end: the last frame, and it stands there.
    Press(&ReplayControls::normal);
    for (int i = 0; i < 30; ++i) Press(&ReplayControls::forward);
    Settle();
    assert(Shown() == 5999);
    Tick();
    assert(g_play.ended && simFrame == 6000);
    return 0;
}
"""

PLAY_TAKEOVER = r"""
int main() {
    Open(4000, ReplayMode::Watch);
    RunTo(1500);
    const std::vector<uint32_t> original = PlayGame()->inputs;
    Replay_RequestMenuAction(ReplayMenuAction::TakeP2);
    Tick();
    assert(Replay_PlayTakeoverTeam() == 1 && g_play.takeFrame == 1500);
    // The snapshot there is kept; the later ones and the players' checks go.
    assert(Rollback_HasSnapshot(1500));
    for (int32_t key : g_play.keys) assert(key <= 1500);
    for (const ReplayCheck& check : PlayGame()->checks) assert(check.frame < 1500);
    // The pad has no say over the replay now.
    Press(&ReplayControls::pause);
    assert(!g_play.paused);
    // Played well past the recording's end: it has none of its own.
    RunTo(4500);
    assert(!g_play.ended && !g_play.paused);
    const std::vector<uint32_t>& inputs = PlayGame()->inputs;
    assert(inputs.size() == 4500 * 2);
    assert(inputs[1499 * 2 + 1] == original[1499 * 2 + 1]);
    assert(inputs[1500 * 2 + 1] == 0x900000u + 1500 && inputs[4499 * 2 + 1] == 0x900000u + 4499);
    assert(inputs[1500 * 2] == original[1500 * 2] && inputs[4200 * 2] == 0); // the other team: recorded, then still

    // Retry: back at the takeover's frame with the team's inputs blank.
    const size_t jumps = resims.size();
    Replay_RequestMenuAction(ReplayMenuAction::Retry);
    Tick();
    Settle();
    assert(resims.size() == jumps + 1 && resims.back().first == 1500 && restarts == 0);
    if (Shown() != 1500) fprintf(stderr, "shown %d jumps %zu last %d\n", Shown(), resims.size(), resims.empty() ? -1 : resims.back().first);
    assert(Shown() == 1500 && Replay_PlayTakeoverTeam() == 1);
    assert(PlayGame()->inputs[2000 * 2 + 1] == 0);
    RunTo(1800);
    assert(PlayGame()->inputs[1700 * 2 + 1] == 0x900000u + 1700);

    // Back to the replay: the recording's inputs and checks again, standing
    // on the frame it was left at.
    Replay_RequestMenuAction(ReplayMenuAction::Return);
    Tick();
    Settle();
    assert(Replay_PlayTakeoverTeam() == -1 && g_play.paused && Shown() == 1500);
    assert(PlayGame()->inputs == original && PlayGame()->checks.size() == g_play.file.checks.size());
    Press(&ReplayControls::pause);
    while (!g_play.ended) Tick();
    assert(simFrame == 4000 && !g_play.mismatch);
    return 0;
}
"""

PLAY_ROLLBACK_TEST = r"""
int main() {
    // Two rollbacks: frames 500..505 replayed at 506 with three inputs
    // corrected, and one in the intro, which cannot be run.
    const std::vector<ReplayRollbackEvent> rollbacks = {
        {false, 60, 5, 0},  {true, 61, 0x11, 0x22},
        {false, 500, 6, 0}, {true, 501, 0xAA, 0}, {true, 502, 0xAB, 0}, {true, 503, 0xAC, 0},
        {false, 900, 4, 0}, // nothing was wrong in it: nothing to run
    };
    for (int broken = 0; broken < 2; ++broken) {
        Open(1500, ReplayMode::RollbackTest, rollbacks);
        resimBreaksState = broken != 0;
        assert(g_play.events.size() == 3 && g_play.events[1].live == 506 && g_play.events[1].wrong.size() == 3);
        // No frame of the fight is passed over, whatever the speed.
        Press(&ReplayControls::faster);
        Press(&ReplayControls::faster);
        const std::vector<uint32_t> original = PlayGame()->inputs;
        while (!g_play.ended) Tick();
        // The player's side of it twice: as predicted, then as corrected.
        assert(resims.size() == 2 && resims[0] == std::make_pair(500, 506) && resims[1] == resims[0]);
        assert(g_play.tested == 1 && g_play.failed == broken && g_play.skipped == 1);
        assert(PlayGame()->inputs == original && simFrame == 1500);
        assert(mostPins == 0); // the ring only
        Replay_Close();
    }
    return 0;
}
"""

PLAY_AS_PLAYED = r"""
int main() {
    // Player 1's game: frame 501 guessed twice before it was known, a
    // rollback that corrected nothing, one before the fight, and two at
    // one frame.
    const std::vector<ReplayRollbackEvent> rollbacks = {
        {false, 60, 5, 0},  {true, 61, 0x11, 0x200000u + 61},
        {false, 500, 3, 0}, {true, 500, 0xAA, 0x200000u + 500}, {true, 501, 0xAB, 0xAC},
        {false, 501, 4, 0}, {true, 501, 0xAC, 0x200000u + 501},
        {false, 900, 4, 0},
        {false, 1000, 2, 0}, {true, 1001, 0xBB, 0xBC},
        {false, 1001, 1, 0}, {true, 1001, 0xBC, 0x200000u + 1001},
    };
    Open(1500, ReplayMode::AsPlayed, rollbacks);
    assert(g_play.events.size() == 6);
    const std::vector<uint32_t> final = g_play.file.inputs;
    // Speed and seeking forward never pass over a frame of the fight.
    Press(&ReplayControls::faster);
    while (!g_play.ended) Tick();
    const std::vector<std::pair<int32_t, int32_t>> expected = {
        {500, 503}, {501, 505}, {900, 904}, {1000, 1002}, {1001, 1002}};
    assert(resims == expected && traced == expected);
    assert(g_play.tested == 5 && g_play.skipped == 1 && simFrame == 1500);
    // Each frame was first played with what the recorder had guessed...
    assert(liveInputs[500] == 0xAA && liveInputs[501] == 0xAB && liveInputs[1001] == 0xBB);
    // (one in the intro, which cannot be rolled back to, is played right)
    assert(liveInputs[502] == 0x200000u + 502 && liveInputs[61] == 0x200000u + 61);
    // ...and the game ends on the inputs that were final.
    assert(PlayGame()->inputs == final);
    assert(mostPins == 0); // the ring only
    // From the top, the same again: the guesses are put back.
    Replay_PlayRestart();
    Tick();
    assert(restarts == 1 && PlayGame()->inputs[501 * 2 + 1] == 0xAB);
    resims.clear();
    g_play.paused = false;
    while (!g_play.ended) Tick();
    assert(resims == expected && PlayGame()->inputs == final);
    Replay_Close();

    // Player 2's game: the guesses are about player 1.
    Open(1500, ReplayMode::AsPlayed, {{false, 500, 3, 0}, {true, 500, 0xAA, 0x100000u + 500}});
    g_play.file.header.localSide = 1;
    ResetAsPlayedInputs();
    assert(PlayGame()->inputs[500 * 2] == 0xAA && PlayGame()->inputs[500 * 2 + 1] == 0x200000u + 500);
    Replay_Close();

    // Only some of the rollbacks: the others' frames are right the first time.
    firstEvent = 2, lastEvent = 2;
    Open(1500, ReplayMode::AsPlayed, rollbacks);
    assert(g_play.events.size() == 1 && g_play.events[0].start == 501);
    while (!g_play.ended) Tick();
    assert(resims.size() == 1 && resims[0] == std::make_pair(501, 505));
    assert(liveInputs[500] == 0x200000u + 500 && liveInputs[501] == 0xAC && liveInputs[1001] == 0x200000u + 1001);
    assert(PlayGame()->inputs == final);
    Replay_Close();

    // The recorder rolls back from step 2 on, before the fight is called.
    firstEvent = 0, lastEvent = INT32_MAX;
    Open(1500, ReplayMode::AsPlayed, rollbacks);
    assert(!Replay_RollsBackInStep(1) && Replay_RollsBackInStep(2) && Replay_RollsBackInStep(5));
    Replay_Close();
    Open(1500, ReplayMode::Watch);
    assert(!Replay_RollsBackInStep(2) && Replay_RollsBackInStep(5)); // watching: the fight only
    Replay_Close();

    // None: the reference game.
    firstEvent = 0, lastEvent = -1;
    Open(1500, ReplayMode::AsPlayed, rollbacks);
    assert(g_play.events.empty());
    while (!g_play.ended) Tick();
    assert(resims.empty() && PlayGame()->inputs == final);
    for (int32_t f = 0; f < 1500; ++f) assert(liveInputs[f] == 0x200000u + f);
    // Every frame of the fight has its snapshot in the ring, as in a match.
    assert(Rollback_HasSnapshot(1499) && Rollback_HasSnapshot(1490));
    Replay_Close();
    return 0;
}
"""


class ReplayFormatTest(unittest.TestCase):
    def run_native(self, main):
        header = (CODE / "replay.h").read_text().replace("#pragma once", "")
        source = (CODE / "replay.cpp").read_text()
        begin, end = source.index("// [format-begin]"), source.index("// [format-end]")
        Path("/tmp/opencode").mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix="replay-", dir="/tmp/opencode") as out:
            cpp, binary = Path(out) / "test.cpp", Path(out) / "test"
            cpp.write_text("#include <cstring>\n" + header + source[begin:end] + HARNESS + main)
            subprocess.run(
                ["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                 str(cpp), "-o", str(binary)],
                check=True)
            return run_binary(binary, capture_output=True, text=True).stdout

    def test_round_trip_packed_and_raw(self):
        raw, packed = map(int, self.run_native(ROUND_TRIP).split())
        # 5000 frames: twelve bytes a frame raw.
        self.assertGreater(raw, 5000 * 12)
        self.assertLess(packed, raw // 3)

    def test_file_cut_off_anywhere_keeps_whole_chunks(self):
        self.run_native(CUT_OFF)

    def test_unknown_tail_and_out_of_order_chunks(self):
        self.run_native(CHUNKS)


class ReplayPlaybackTest(unittest.TestCase):
    def run_native(self, main):
        header = (CODE / "replay.h").read_text().replace("#pragma once", "")
        source = (CODE / "replay.cpp").read_text()

        def part(name):
            return source[source.index(f"// [{name}-begin]"):source.index(f"// [{name}-end]")]

        Path("/tmp/opencode").mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix="replay-", dir="/tmp/opencode") as out:
            cpp, binary = Path(out) / "test.cpp", Path(out) / "test"
            cpp.write_text(header + PLAY_PRELUDE + part("log") + part("format") + part("playback") +
                           PLAY_HARNESS + main)
            subprocess.run(
                ["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                 str(cpp), "-o", str(binary)],
                check=True)
            run_binary(binary)

    def test_plays_to_the_end_at_every_speed(self):
        self.run_native(PLAY_THROUGH)

    def test_seeking_forward_back_and_frame_by_frame(self):
        self.run_native(PLAY_SEEK)

    def test_takeover_retry_and_return(self):
        self.run_native(PLAY_TAKEOVER)

    def test_recorded_rollbacks_are_run_again(self):
        self.run_native(PLAY_ROLLBACK_TEST)

    def test_game_is_played_as_the_recorder_had_it(self):
        self.run_native(PLAY_AS_PLAYED)


if __name__ == "__main__":
    unittest.main()
