#pragma once

// Replays.
//
// A game is replayed by simulating it again from its boot configuration, its
// round seed and the two players' final inputs: the log a spectator is fed
// (spectate.h). That log lives here. The two players fill it from their
// session, a spectator from its feed, and while a player's game runs it is
// also written to TimestoneReplays, a chunk about once a second, so a game
// that ends in a crash is on disk up to its last second.
//
// Later, noted here so the file format leaves room for them:
//  - hitbox display during playback;
//  - both players' inputs shown during playback.

#include <cstddef>
#include <climits>
#include <cstdint>
#include <deque>
#include <vector>

// --- The log -----------------------------------------------------------------------
#pragma pack(push, 1)
// What a battle is booted with. Also sent to spectators as it is (spectate.cpp).
struct ReplayConfig {
    int32_t chars[2][3];
    int32_t colors[2][3];
    int32_t assists[2][3];
    uint8_t simpleMode[2];
    uint8_t autoJump[2];
    uint8_t voice[2][3];
    int32_t stageId;
    int32_t timer;
    uint8_t cpuMode;
    uint8_t fiveBars;
};
#pragma pack(pop)

struct ReplayCheck {
    int32_t frame;
    uint32_t checksum;
    uint32_t parts[4]; // positions, life, actions, RNG
    uint32_t rng[6];   // RNG hash per team member (team * 3 + member)
};

enum : uint8_t { REPLAY_FINISH_NONE = 0, REPLAY_FINISH_RESTART = 1, REPLAY_FINISH_END = 2 };

struct ReplayGame {
    uint32_t id = 0;
    ReplayConfig config = {};
    bool started = false;
    uint32_t seed = 0;
    uint8_t opening[2] = {0, 0};
    std::vector<uint32_t> inputs; // two per frame: player 1, player 2
    std::vector<ReplayCheck> checks;
    uint8_t finish = REPLAY_FINISH_NONE;
    uint32_t finishSeed = 0;
    ReplayConfig next = {};

    int32_t Frames() const { return static_cast<int32_t>(inputs.size() / 2); }
};

// The game in progress and the one before it (a spectator may still be
// playing that one out). Game thread only.
std::deque<ReplayGame>& Replay_Games();
ReplayGame* Replay_FindGame(uint32_t id);
ReplayGame* Replay_OldestAfter(uint32_t id);
ReplayGame& Replay_PushGame(uint32_t id, const ReplayConfig& config);

// --- The file ----------------------------------------------------------------------
// A fixed header, never packed, then chunks: one type byte, a 32-bit payload
// size, the payload. A reader skips the types it does not know. Numbers are
// little-endian.
enum : uint32_t {
    REPLAY_FLAG_PACKED = 1u << 0,     // chunk numbers are varints, inputs run-length coded
    REPLAY_FLAG_ENDED = 1u << 1,      // closed by the recorder: `frames` and the end fields are set
    REPLAY_FLAG_DESYNC = 1u << 2,
    REPLAY_FLAG_CRASH = 1u << 3,
    REPLAY_FLAG_INCOMPLETE = 1u << 4, // an input was no longer known when it was logged
    // The players' character files differed (chardata_check.h): a desync of
    // this game is expected, and its replay is not sent to the developer.
    REPLAY_FLAG_DATA_DIFFERS = 1u << 5,
};
enum : uint8_t {
    REPLAY_END_NONE = 0,
    REPLAY_END_RESULT = 1,    // played to a result
    REPLAY_END_ABANDONED = 2, // left, restarted or disconnected before one
    REPLAY_END_CRASH = 3,
    REPLAY_END_LOST = 4,      // the process ended without closing the file
};
enum : uint8_t {
    REPLAY_CHUNK_INPUTS = 1,   // first frame, frame count, then (run, p1, p2)...
    REPLAY_CHUNK_CHECKS = 2,   // (frame, checksum, parts[4], rng[6])...
    REPLAY_CHUNK_ROLLBACK = 3, // this peer's rollbacks: see replay.cpp
    REPLAY_CHUNK_DESYNC = 4,   // frame, count, then (frame, valid, local, remote)...
    REPLAY_CHUNK_TAIL = 5,     // as INPUTS: frames not yet final when the game crashed
    REPLAY_CHUNK_CRASH = 6,    // code, address low/high, frame, resimulating, resim frame
    REPLAY_CHUNK_END = 7,      // reason, winner, frames
    REPLAY_CHUNK_DESYNC_PARTS = 8, // as CHECKS: this peer's own, for the frames of DESYNC
};
constexpr uint8_t kReplayNoWinner = 0xFF;
constexpr uint16_t kReplayVersion = 1;

#pragma pack(push, 1)
struct ReplayFileHeader {
    char magic[4]; // "TSRP"
    uint16_t version;
    uint16_t headerSize;
    uint32_t flags;
    char build[24];
    char commit[16];
    uint64_t startTime; // FILETIME, UTC
    int32_t frames;     // final frames in the file; 0 until it is closed
    int32_t desyncFrame;
    int32_t crashFrame;
    uint32_t gameId;
    uint32_t seed;
    uint8_t opening[2];
    uint8_t endReason;
    uint8_t winner;    // team, or kReplayNoWinner
    uint8_t localSide; // the team of the player who recorded it
    uint8_t delayFrames;
    uint8_t rollbackFrames;
    uint8_t firstTo;
    uint8_t wins[2]; // the set score before this game
    ReplayConfig config;
    char names[2][48]; // UTF-8
    uint64_t matchId;  // Netplay_MatchId: the same in both players' files; 0 for none
    uint8_t reserved[98];
};
#pragma pack(pop)
static_assert(sizeof(ReplayFileHeader) == 384);

// One of this peer's rollbacks, or an input it had predicted wrongly.
struct ReplayRollbackEvent {
    bool misprediction; // else a rollback: frame = restored, value = frames replayed
    int32_t frame;
    uint32_t used;   // misprediction: the input simulated with...
    uint32_t actual; // ...and the one that arrived
};
struct ReplayDesyncSample {
    int32_t frame;
    uint32_t valid; // bit 0: local, bit 1: remote
    uint32_t local, remote;
};
struct ReplayFile {
    ReplayFileHeader header = {};
    std::vector<uint32_t> inputs;     // two per frame, from frame 0
    std::vector<uint32_t> tail;       // two per frame, following `inputs`: not final
    std::vector<ReplayCheck> checks;
    std::vector<ReplayRollbackEvent> rollbacks;
    std::vector<ReplayDesyncSample> desync;
    std::vector<ReplayCheck> desyncParts; // this peer's checksums of those frames, in parts
    bool ended = false;   // an END chunk was read
    size_t validBytes = 0; // up to the last whole chunk
};
// False when `data` is not a replay. A file cut off mid-chunk parses up to
// the last whole one.
bool Replay_Parse(const uint8_t* data, size_t size, ReplayFile* out);

// --- Recording (a player's own game) -----------------------------------------------
// Once at start-up: the writer thread, files left behind by a process that
// did not close them, and the oldest replays past what is kept.
void Replay_Init();
// Before the process exits: an open file is closed as abandoned.
void Replay_Shutdown();
// Who is playing, as the lobby knows it. Kept until changed.
void Replay_SetMatchInfo(const char* p1Name, const char* p2Name, int firstTo, int winsP1,
                         int winsP2);
// A game of the log began on frame 0 / is over. Each game is one file.
void Replay_RecGameStart(uint32_t gameId);
void Replay_RecGameEnd();
// Once per frame after the frames that became final were logged.
void Replay_RecPump();
void Replay_RecResult(int32_t winTeam);
void Replay_RecDesync(int32_t frame);
// This peer restored `startFrame` and is replaying up to `endFrame`; and, for
// each replayed frame whose remote input had been predicted wrongly, both values.
void Replay_RecRollback(int32_t startFrame, int32_t endFrame);
void Replay_RecMisprediction(int32_t frame, uint32_t used, uint32_t actual);
// A frame's input had left the input rings before it was logged.
void Replay_RecIncomplete(int32_t frame);
// From the crash handler, on the crashing thread. Allocates nothing.
void Replay_OnCrash(uint32_t code, uint64_t address);
// The replay of a desynced game that Replay_Shutdown or Replay_OnCrash closed,
// or of the game a crash ended, once: those paths upload nothing themselves,
// so the caller sends it (LogUpload_SendReplay) if AutoUploadLogs is on or,
// after a crash, the player said yes.
// `desynced` says which of the two it is (a game that did both counts as
// desynced). False when there is none.
bool Replay_TakeUnsent(char* path, size_t size, bool& desynced);

// --- The library ---------------------------------------------------------------------
struct ReplayEntry {
    char name[200]; // file name in TimestoneReplays
    ReplayFileHeader header;
};
// Reads the headers of every replay there is, newest first. Game thread.
int Replay_LibraryRefresh();
int Replay_LibraryCount();
const ReplayEntry* Replay_LibraryEntry(int index);
bool Replay_LibraryDelete(int index);

// --- Playback ------------------------------------------------------------------------
// A replay is watched as a match is (spectate.h, Spectate_StartLocal), with
// this deciding each step: pause, speed, where to go. Game thread unless said.
enum class ReplayMode : uint8_t {
    Watch,
    // Debugging: the recording player's rollbacks are run again as the game
    // is played. Before each, the state is what a game without it has; then
    // the frames it replayed are simulated with the inputs that had been
    // predicted, restored and simulated with the real ones, and the two
    // states compared. One that differs is a restore that did not undo its
    // frames; a crash inside one happens here too.
    RollbackTest,
    // Debugging a desync: the game as the recording player's machine ran it.
    // Each frame is first played live with the opponent's input the recorder
    // had guessed, and each of its rollbacks is run for real on the frame it
    // happened on. With no rollbacks left in (Replay_OpenPath), it is the
    // game a peer that never guessed wrong would have had: the reference.
    AsPlayed,
};
// Loads a replay of the library. The lobby then boots it (Replay_TakeLaunch).
bool Replay_Open(int index, ReplayMode mode);
// The same for a file anywhere, by its path. As played, only the rollbacks
// numbered firstRollback..lastRollback (from 0, in the order recorded) happen.
bool Replay_OpenPath(const char* path, ReplayMode mode, int32_t firstRollback = 0,
                     int32_t lastRollback = INT32_MAX);
// True once after Replay_Open: the game is in the log, ready to be watched.
bool Replay_TakeLaunch(uint32_t* gameId);
bool Replay_IsPlaying();
// Back out of the battle (or the boot failed).
void Replay_Close();
bool Replay_GetNames(const char** p1, const char** p2);

enum class ReplayStep : uint8_t { Hold, Play, Restart };
// What to do with `frame`, the next to simulate: nothing, play it after
// `fastForward` frames that are not drawn, or start the game over.
ReplayStep Replay_PlayNext(int32_t frame, int32_t actionStep, int32_t* fastForward);
// Right before a frame is played, `inFight` when the game can be
// re-simulated: jumps back to a kept snapshot, keeps new ones, runs the
// rollback test. After going back the game is on another frame, and that
// tick simulates nothing more.
void Replay_PlayBeforeFrame(int32_t frame, bool inFight);
// The players' checksum for a frame was compared with this simulation's.
void Replay_PlayOnCheck(int32_t frame, bool matches);

struct ReplayControls {
    bool pause;          // toggle
    bool back, forward;  // five seconds; one frame while paused
    bool faster, normal; // 1x, 2x, 4x, 8x; back to 1x
};
void Replay_PlayControls(const ReplayControls& controls);
void Replay_PlayRestart();
// Takeover: from the frame the replay is on, `team` is played from the pad
// and the other goes on as recorded (then stands still). Retry goes back to
// that frame; Return gives the team back to the replay there.
void Replay_PlayTakeover(int team);
void Replay_PlayRetry();
void Replay_PlayReturn();
int Replay_PlayTakeoverTeam(); // -1: none
// The same asked for from the pause menu, which is not on the game thread:
// done at the next frame.
enum class ReplayMenuAction : uint8_t { None, Restart, TakeP1, TakeP2, Retry, Return };
void Replay_RequestMenuAction(ReplayMenuAction action);
int Replay_ShownTakeoverTeam(); // any thread; -1: none
bool Replay_ShownRollbackTest(); // any thread
// Whether the replay re-simulates in this step of sAction: the fight, and for
// a game played as it was every step its recorder rolled back in. Game thread.
bool Replay_RollsBackInStep(int32_t actionStep);
// The build a replay must name to be this one's.
const char* Replay_BuildVersion();
// The taken-over team's input for a frame, as it is pressed (controller.cpp).
void Replay_PlayRecordInput(int team, int32_t frame, uint32_t input);
// Overlay thread: the progress bar.
void Replay_DrawOverlay();

// --- Reproducing a desync (doc/desync_repro.md) --------------------------------------
// -replay=<file> on the command line: the replay is opened from the lobby's
// top menu as soon as that is up, and every frame's state is written next to
// the file as text (<file>.<name>.trace) to be compared with another run's.
//   -replay-mode=asplayed|clean|test|watch|catchup   (asplayed)
//                                             catchup: watched as a spectator
//                                             catching up, eight undrawn
//                                             frames to each drawn one
//   -replay-rollbacks=<first>-<last>          as played: only these
//   -replay-name=<name>                       of the trace; the mode's otherwise
//   -replay-dump=<frame>                      a snapdump of the frames up to it
//   -replay-end=<frame>                       played no further than this
//   -replay-native-frustum                    gameplay follows the window's shape
//                                             again, as before the 16:9 rule
//   -replay-exit                              the game closes at the end
void Replay_CommandLine(const char* commandLine);
// The lobby is idle on its top menu: opens the command line's replay, once.
void Replay_CommandLineOpen();
// A frame of a replay was simulated: live, or again by a rollback.
void Replay_TraceFrame(int32_t frame, bool resimulated);
// Each game tick: closes the game once a -replay-exit replay has ended.
void Replay_CommandLineTick();
