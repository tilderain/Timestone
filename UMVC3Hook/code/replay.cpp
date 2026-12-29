#include "../pch.h"
#include "replay.h"

#include "../imgui/imgui.h"
#include "log_upload.h"
#include "chardata_check.h"
#include "netplay.h"
#include "rollback.h"
#include "rollback_diagnostics.h"
#include "rollback_snapdump.h"

#include <Windows.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cfloat>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

// TODO (playback): hitbox display.
// TODO (playback): show both players' inputs.

extern void HookLog(const char* fmt, ...);
extern "C" int32_t Controller_GetDelayFrames();
extern "C" int32_t Controller_GetRollbackFrames();
extern "C" int32_t Controller_GetExecutingFrame();
extern "C" uint32_t Controller_GetRecordedLocalInput(int32_t frame);
extern "C" uint32_t Controller_GetUsedRemoteInput(int32_t frame);
extern "C" int Controller_GetChecksumPair(int32_t frame, uint32_t* local, uint32_t* remote);
extern "C" bool Controller_GetChecksumDetail(int32_t frame, uint32_t* checksum, uint32_t parts[4],
                                             uint32_t rng[6]);
extern "C" bool AutoTest_IsActive();

#ifndef UMVC3HOOK_VERSION
#define UMVC3HOOK_VERSION "0.0.0"
#endif
#ifndef UMVC3HOOK_GIT_COMMIT
#define UMVC3HOOK_GIT_COMMIT "unknown"
#endif

// ---------------------------------------------------------------------------
// The log
// ---------------------------------------------------------------------------
// [log-begin] (as the format below: built on its own by the tests)
std::deque<ReplayGame>& Replay_Games()
{
    static std::deque<ReplayGame> games;
    return games;
}

ReplayGame* Replay_FindGame(uint32_t id)
{
    if (!id) return nullptr;
    for (ReplayGame& game : Replay_Games())
        if (game.id == id) return &game;
    return nullptr;
}

ReplayGame* Replay_OldestAfter(uint32_t id)
{
    for (ReplayGame& game : Replay_Games())
        if (game.id > id) return &game;
    return nullptr;
}

ReplayGame& Replay_PushGame(uint32_t id, const ReplayConfig& config)
{
    std::deque<ReplayGame>& games = Replay_Games();
    while (games.size() >= 2) games.pop_front();
    games.emplace_back();
    ReplayGame& game = games.back();
    game.id = id;
    game.config = config;
    return game;
}
// [log-end]

// ---------------------------------------------------------------------------
// The file format. Nothing between the two markers touches the platform: the
// tests build this part on its own (tools/test_replay.py).
// ---------------------------------------------------------------------------
// [format-begin]
namespace {

// Writes into a buffer of fixed size and remembers running out of it, so the
// crash handler can use it without allocating.
struct Out {
    uint8_t* data;
    size_t capacity;
    size_t size = 0;
    bool ok = true;
};

void PutByte(Out& out, uint8_t value)
{
    if (out.size < out.capacity) out.data[out.size++] = value;
    else out.ok = false;
}

void PutU32(Out& out, uint32_t value)
{
    for (int i = 0; i < 4; ++i) PutByte(out, static_cast<uint8_t>(value >> (i * 8)));
}

// Packed: seven bits a byte, low bits first, the top bit says more follow.
void PutNum(Out& out, uint32_t value, bool packed)
{
    if (!packed) {
        PutU32(out, value);
        return;
    }
    while (value >= 0x80) {
        PutByte(out, static_cast<uint8_t>(value | 0x80));
        value >>= 7;
    }
    PutByte(out, static_cast<uint8_t>(value));
}

size_t BeginChunk(Out& out, uint8_t type)
{
    PutByte(out, type);
    const size_t sizeAt = out.size;
    PutU32(out, 0);
    return sizeAt;
}

void EndChunk(Out& out, size_t sizeAt)
{
    if (!out.ok) return;
    const uint32_t size = static_cast<uint32_t>(out.size - sizeAt - 4);
    for (int i = 0; i < 4; ++i) out.data[sizeAt + i] = static_cast<uint8_t>(size >> (i * 8));
}

// `pairs`: p1, p2 of frame `first`, then of the next... Packed, frames that
// repeat the pair before them are counted instead of written.
void PutInputs(Out& out, uint8_t type, const uint32_t* pairs, int32_t first, int32_t count,
               bool packed)
{
    const size_t chunk = BeginChunk(out, type);
    PutNum(out, static_cast<uint32_t>(first), packed);
    PutNum(out, static_cast<uint32_t>(count), packed);
    for (int32_t i = 0; i < count;) {
        const uint32_t p1 = pairs[i * 2], p2 = pairs[i * 2 + 1];
        int32_t run = 1;
        while (packed && i + run < count && pairs[(i + run) * 2] == p1 &&
               pairs[(i + run) * 2 + 1] == p2)
            ++run;
        PutNum(out, static_cast<uint32_t>(run), packed);
        PutNum(out, p1, packed);
        PutNum(out, p2, packed);
        i += run;
    }
    EndChunk(out, chunk);
}

void PutChecks(Out& out, const ReplayCheck* checks, size_t count, bool packed,
               uint8_t type = REPLAY_CHUNK_CHECKS)
{
    const size_t chunk = BeginChunk(out, type);
    for (size_t i = 0; i < count; ++i) {
        PutNum(out, static_cast<uint32_t>(checks[i].frame), packed);
        PutNum(out, checks[i].checksum, packed);
        for (uint32_t part : checks[i].parts) PutNum(out, part, packed);
        for (uint32_t rng : checks[i].rng) PutNum(out, rng, packed);
    }
    EndChunk(out, chunk);
}

// A rollback chunk is a run of these, in the order they happened.
void PutRollbackEvent(Out& out, const ReplayRollbackEvent& event, bool packed)
{
    PutByte(out, event.misprediction ? 1 : 0);
    PutNum(out, static_cast<uint32_t>(event.frame), packed);
    PutNum(out, event.used, packed);
    if (event.misprediction) PutNum(out, event.actual, packed);
}

void PutEnd(Out& out, uint8_t reason, uint8_t winner, int32_t frames, bool packed)
{
    const size_t chunk = BeginChunk(out, REPLAY_CHUNK_END);
    PutNum(out, reason, packed);
    PutNum(out, winner, packed);
    PutNum(out, static_cast<uint32_t>(frames), packed);
    EndChunk(out, chunk);
}

struct In {
    const uint8_t* at;
    const uint8_t* end;
    bool ok = true;
};

uint8_t GetByte(In& in)
{
    if (in.at < in.end) return *in.at++;
    in.ok = false;
    return 0;
}

uint32_t GetU32(In& in)
{
    uint32_t value = 0;
    for (int i = 0; i < 4; ++i) value |= static_cast<uint32_t>(GetByte(in)) << (i * 8);
    return value;
}

uint32_t GetNum(In& in, bool packed)
{
    if (!packed) return GetU32(in);
    uint32_t value = 0;
    for (int shift = 0; shift < 35; shift += 7) {
        const uint8_t byte = GetByte(in);
        value |= static_cast<uint32_t>(byte & 0x7F) << shift;
        if (!(byte & 0x80)) return value;
    }
    in.ok = false;
    return 0;
}

// The longest game a file may hold (as spectate.cpp accepts from a feed).
constexpr uint32_t kMaxFileFrames = 60 * 60 * 30;

// Appends an input chunk to `pairs`, which must end where the chunk begins.
bool GetInputs(In& in, bool packed, size_t framesBefore, std::vector<uint32_t>& pairs)
{
    const uint32_t first = GetNum(in, packed);
    const uint32_t count = GetNum(in, packed);
    if (!in.ok || first != framesBefore + pairs.size() / 2 || count > kMaxFileFrames ||
        first + count > kMaxFileFrames)
        return false;
    uint32_t read = 0;
    while (read < count) {
        const uint32_t run = GetNum(in, packed);
        const uint32_t p1 = GetNum(in, packed);
        const uint32_t p2 = GetNum(in, packed);
        if (!in.ok || run == 0 || run > count - read) return false;
        for (uint32_t i = 0; i < run; ++i) {
            pairs.push_back(p1);
            pairs.push_back(p2);
        }
        read += run;
    }
    return in.at == in.end;
}

} // namespace

bool Replay_Parse(const uint8_t* data, size_t size, ReplayFile* out)
{
    *out = ReplayFile{};
    if (!data || size < sizeof(ReplayFileHeader) || memcmp(data, "TSRP", 4) != 0) return false;
    ReplayFileHeader& header = out->header;
    memcpy(&header, data, sizeof(header));
    if (header.version != kReplayVersion || header.headerSize < sizeof(header) ||
        header.headerSize > size)
        return false;
    const bool packed = (header.flags & REPLAY_FLAG_PACKED) != 0;
    size_t at = header.headerSize;
    out->validBytes = at;
    while (size - at >= 5) {
        const uint8_t type = data[at];
        In sizeIn = {data + at + 1, data + at + 5};
        const uint32_t length = GetU32(sizeIn);
        if (length > size - at - 5) break; // cut off mid-chunk
        In in = {data + at + 5, data + at + 5 + length};
        bool good = true;
        switch (type) {
        case REPLAY_CHUNK_INPUTS:
            // Final frames follow one another; none come after a tail.
            good = out->tail.empty() && GetInputs(in, packed, 0, out->inputs);
            break;
        case REPLAY_CHUNK_TAIL:
            good = GetInputs(in, packed, out->inputs.size() / 2, out->tail);
            break;
        case REPLAY_CHUNK_CHECKS:
        case REPLAY_CHUNK_DESYNC_PARTS:
            while (in.at < in.end && in.ok) {
                ReplayCheck check = {};
                check.frame = static_cast<int32_t>(GetNum(in, packed));
                check.checksum = GetNum(in, packed);
                for (uint32_t& part : check.parts) part = GetNum(in, packed);
                for (uint32_t& rng : check.rng) rng = GetNum(in, packed);
                if (in.ok)
                    (type == REPLAY_CHUNK_CHECKS ? out->checks : out->desyncParts).push_back(check);
            }
            good = in.ok;
            break;
        case REPLAY_CHUNK_ROLLBACK:
            while (in.at < in.end && in.ok) {
                ReplayRollbackEvent event = {};
                event.misprediction = GetByte(in) != 0;
                event.frame = static_cast<int32_t>(GetNum(in, packed));
                event.used = GetNum(in, packed);
                if (event.misprediction) event.actual = GetNum(in, packed);
                if (in.ok) out->rollbacks.push_back(event);
            }
            good = in.ok;
            break;
        case REPLAY_CHUNK_DESYNC: {
            GetNum(in, packed); // the frame it was noticed on: also in the header
            const uint32_t count = GetNum(in, packed);
            for (uint32_t i = 0; i < count && in.ok; ++i) {
                ReplayDesyncSample sample = {};
                sample.frame = static_cast<int32_t>(GetNum(in, packed));
                sample.valid = GetNum(in, packed);
                sample.local = GetNum(in, packed);
                sample.remote = GetNum(in, packed);
                if (in.ok) out->desync.push_back(sample);
            }
            good = in.ok;
            break;
        }
        case REPLAY_CHUNK_END: {
            const uint32_t reason = GetNum(in, packed);
            const uint32_t winner = GetNum(in, packed);
            const uint32_t frames = GetNum(in, packed);
            good = in.ok;
            if (good) {
                out->ended = true;
                // A file closed by its recorder says the same in its header.
                if (!(header.flags & REPLAY_FLAG_ENDED)) {
                    header.endReason = static_cast<uint8_t>(reason);
                    header.winner = static_cast<uint8_t>(winner);
                    header.frames = static_cast<int32_t>(frames);
                }
            }
            break;
        }
        default: break; // a newer build's chunk
        }
        if (!good) break;
        at += 5 + length;
        out->validBytes = at;
    }
    return true;
}
// [format-end]

// ---------------------------------------------------------------------------
// Recording
// ---------------------------------------------------------------------------
namespace {

constexpr bool kPacked = true;
// Final frames gathered before a chunk is handed to the writer: a second.
constexpr int32_t kFlushFrames = 60;
// Frames per input chunk. Its worst case (no two frames alike, five bytes a
// number) fits the scratch buffers below.
constexpr int32_t kChunkFrames = 1024;
constexpr size_t kScratchBytes = 32 * 1024;
// Replays kept. The oldest go first; those of a desync or a crash have their
// own, smaller allowance and are not pushed out by ordinary games.
constexpr size_t kKeepPlain = 500;
constexpr size_t kKeepLabelled = 100;
// Frames around a desync whose checksums go into the file.
constexpr int32_t kDesyncSamples = 180;
constexpr int32_t kTailFrames = 64;
constexpr DWORD kCrashLockMs = 250;

// --- The writer ----------------------------------------------------------------
struct Job {
    enum Type : uint8_t { Open, Append, Close } type = Append;
    std::vector<uint8_t> bytes; // Open and Close: the header
    char path[MAX_PATH] = {};   // Open: the file; Close: its final name
};
// Lock order: file, then queue. The writer holds the file lock while it takes
// a job and runs it, so whoever holds both sees every earlier job either in
// the queue or on disk.
SRWLOCK g_fileLock = SRWLOCK_INIT;
SRWLOCK g_queueLock = SRWLOCK_INIT;
std::deque<Job> g_jobs;
// The queue was written out by the crash or exit path: the writer drops it.
bool g_jobsWritten = false;
HANDLE g_wake = nullptr;
HANDLE g_file = INVALID_HANDLE_VALUE;
char g_partPath[MAX_PATH] = {};
char g_directory[MAX_PATH] = {};
std::atomic<bool> g_writerStarted{false};

bool WriteAll(const uint8_t* data, size_t size)
{
    if (g_file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    return WriteFile(g_file, data, static_cast<DWORD>(size), &written, nullptr) &&
           written == size;
}

// Caller holds the file lock.
void CloseFile(const uint8_t* header, size_t headerSize, const char* finalPath)
{
    if (g_file == INVALID_HANDLE_VALUE) return;
    if (SetFilePointer(g_file, 0, nullptr, FILE_BEGIN) != INVALID_SET_FILE_POINTER)
        WriteAll(header, headerSize);
    CloseHandle(g_file);
    g_file = INVALID_HANDLE_VALUE;
    MoveFileExA(g_partPath, finalPath, MOVEFILE_REPLACE_EXISTING);
    g_partPath[0] = '\0';
}

// Caller holds the file lock.
void Execute(const Job& job)
{
    switch (job.type) {
    case Job::Open:
        if (g_file != INVALID_HANDLE_VALUE) CloseHandle(g_file); // left for the next start-up
        CreateDirectoryA(g_directory, nullptr);
        // Readable by others while it is written; nobody else may write it.
        g_file = CreateFileA(job.path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        snprintf(g_partPath, sizeof(g_partPath), "%s", job.path);
        WriteAll(job.bytes.data(), job.bytes.size());
        break;
    case Job::Append:
        WriteAll(job.bytes.data(), job.bytes.size());
        break;
    case Job::Close:
        CloseFile(job.bytes.data(), job.bytes.size(), job.path);
        break;
    }
}

void Push(Job&& job)
{
    AcquireSRWLockExclusive(&g_queueLock);
    g_jobs.push_back(std::move(job));
    ReleaseSRWLockExclusive(&g_queueLock);
    if (g_wake) SetEvent(g_wake);
}

void FinalName(char* path, size_t size, const char* base, uint32_t flags)
{
    snprintf(path, size, "%s\\%s%s%s.tsr", g_directory, base,
             (flags & REPLAY_FLAG_DESYNC)
                 ? (flags & REPLAY_FLAG_DATA_DIFFERS) ? "_DESYNC_MODDED" : "_DESYNC" : "",
             (flags & REPLAY_FLAG_CRASH) ? "_CRASH" : "");
}

// A file some process stopped writing without closing: whatever whole chunks
// it holds are kept, and unless it had been ended it is a crash's.
void RecoverFile(const char* name)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\%s", g_directory, name);
    // Exclusive: a game still writing it (another instance) keeps it.
    const HANDLE file = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    const DWORD size = GetFileSize(file, nullptr);
    std::vector<uint8_t> bytes(size != INVALID_FILE_SIZE && size <= 16u * 1024 * 1024 ? size : 0);
    DWORD read = 0;
    ReplayFile parsed;
    const bool good = !bytes.empty() &&
                      ReadFile(file, bytes.data(), size, &read, nullptr) && read == size &&
                      Replay_Parse(bytes.data(), bytes.size(), &parsed);
    if (!good) {
        CloseHandle(file);
        DeleteFileA(path);
        HookLog("Replay: %s is not a replay; removed\n", name);
        return;
    }
    ReplayFileHeader header = parsed.header;
    header.frames = static_cast<int32_t>(parsed.inputs.size() / 2);
    if (!parsed.ended) {
        header.flags |= REPLAY_FLAG_CRASH;
        header.endReason = REPLAY_END_LOST;
        if (header.crashFrame < 0) header.crashFrame = header.frames;
    }
    header.flags |= REPLAY_FLAG_ENDED;
    DWORD written = 0;
    SetFilePointer(file, static_cast<LONG>(parsed.validBytes), nullptr, FILE_BEGIN);
    SetEndOfFile(file);
    SetFilePointer(file, 0, nullptr, FILE_BEGIN);
    WriteFile(file, &header, sizeof(header), &written, nullptr);
    CloseHandle(file);

    char base[MAX_PATH];
    snprintf(base, sizeof(base), "%s", name);
    if (char* extension = strstr(base, ".tsr.part")) *extension = '\0';
    char finalPath[MAX_PATH];
    FinalName(finalPath, sizeof(finalPath), base, header.flags);
    MoveFileExA(path, finalPath, MOVEFILE_REPLACE_EXISTING);
    HookLog("Replay: %s was left unfinished (%d frames); kept as %s\n", name, header.frames,
            parsed.ended ? "ended" : "a crash's");
}

void Recover()
{
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof(pattern), "%s\\*.tsr.part", g_directory);
    std::vector<std::string> names;
    WIN32_FIND_DATAA found;
    const HANDLE find = FindFirstFileA(pattern, &found);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        names.emplace_back(found.cFileName);
    } while (FindNextFileA(find, &found));
    FindClose(find);
    for (const std::string& name : names) RecoverFile(name.c_str());
}

// File names begin with the date and time, so their order is their age.
void Prune()
{
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof(pattern), "%s\\*.tsr", g_directory);
    std::vector<std::string> plain, labelled;
    WIN32_FIND_DATAA found;
    const HANDLE find = FindFirstFileA(pattern, &found);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        const std::string name = found.cFileName;
        const bool marked = name.find("_DESYNC") != std::string::npos ||
                            name.find("_CRASH") != std::string::npos;
        (marked ? labelled : plain).push_back(name);
    } while (FindNextFileA(find, &found));
    FindClose(find);
    const auto trim = [](std::vector<std::string>& names, size_t keep) {
        if (names.size() <= keep) return;
        std::sort(names.begin(), names.end());
        for (size_t i = 0; i < names.size() - keep; ++i) {
            char path[MAX_PATH];
            snprintf(path, sizeof(path), "%s\\%s", g_directory, names[i].c_str());
            DeleteFileA(path);
        }
        HookLog("Replay: removed the %zu oldest replays\n", names.size() - keep);
    };
    trim(plain, kKeepPlain);
    trim(labelled, kKeepLabelled);
}

// AutoUploadLogs: the replay of a game that desynced goes to the developer
// once its file is closed, on a thread of its own (the upload can take ten
// seconds). The crash and exit paths close the file themselves and send it
// with the log (Replay_TakeUnsent).
DWORD WINAPI DesyncUploadThread(LPVOID parameter)
{
    char* path = static_cast<char*>(parameter);
    if (LogUpload_Paused(LogUploadKind::Desync))
        HookLog("Replay: desync replay uploads are paused by the Timestone developers; nothing sent\n");
    else
        HookLog(LogUpload_SendReplay(LogUploadKind::Desync, path, false)
                    ? "Replay: desync replay sent to the Timestone developers (AutoUploadLogs)\n"
                    : "Replay: the desync replay could not be sent (AutoUploadLogs)\n");
    delete[] path;
    return 0;
}

void UploadDesync(const Job& close)
{
    ReplayFileHeader header;
    if (close.bytes.size() < sizeof(header)) return;
    memcpy(&header, close.bytes.data(), sizeof(header));
    if (!(header.flags & REPLAY_FLAG_DESYNC) || !LogUpload_AutoEnabled() || AutoTest_IsActive())
        return;
    if (header.flags & REPLAY_FLAG_DATA_DIFFERS) {
        HookLog("Replay: desync replay not sent: the players' character files differed\n");
        return;
    }
    char* path = new char[MAX_PATH];
    snprintf(path, MAX_PATH, "%s", close.path);
    const HANDLE thread = CreateThread(nullptr, 0, DesyncUploadThread, path, 0, nullptr);
    if (thread) CloseHandle(thread);
    else delete[] path;
}

DWORD WINAPI WriterThread(LPVOID)
{
    Recover();
    Prune();
    for (;;) {
        WaitForSingleObject(g_wake, INFINITE);
        bool closed = false;
        for (;;) {
            AcquireSRWLockExclusive(&g_fileLock);
            AcquireSRWLockExclusive(&g_queueLock);
            if (g_jobsWritten) {
                g_jobs.clear();
                g_jobsWritten = false;
            }
            if (g_jobs.empty()) {
                ReleaseSRWLockExclusive(&g_queueLock);
                ReleaseSRWLockExclusive(&g_fileLock);
                break;
            }
            Job job = std::move(g_jobs.front());
            g_jobs.pop_front();
            ReleaseSRWLockExclusive(&g_queueLock);
            Execute(job);
            const bool opened = job.type != Job::Open || g_file != INVALID_HANDLE_VALUE;
            closed = closed || job.type == Job::Close;
            ReleaseSRWLockExclusive(&g_fileLock);
            if (!opened) HookLog("Replay: could not create %s; this game is not saved\n", job.path);
            if (job.type == Job::Close) UploadDesync(job);
        }
        if (closed) Prune();
    }
}

// --- The recorder (game thread) --------------------------------------------------
struct MatchInfo {
    char names[2][48] = {"", ""};
    uint8_t firstTo = 1;
    uint8_t wins[2] = {0, 0};
};
MatchInfo g_info;

struct Recorder {
    uint32_t game = 0; // the log's game being written; 0 for none
    int32_t nextFrame = 0;
    size_t nextCheck = 0;
    ReplayFileHeader header = {};
    char base[160] = {};
    // Rollback events since the last chunk, already in file form.
    uint8_t events[8192];
    size_t eventBytes = 0;
    bool incompleteLogged = false;
};
Recorder g_rec;
// Set while a file is open, for the threads that are not the game's.
std::atomic<bool> g_active{false};
uint8_t g_scratch[kScratchBytes];
uint8_t g_crashScratch[kScratchBytes];

// What the log holds past what was written, as chunks. False when `out` was
// too small for all of it: write it out and call again.
bool BuildPending(Out& out)
{
    const ReplayGame* game = Replay_FindGame(g_rec.game);
    if (!game) return true;
    const int32_t frames = game->Frames();
    while (g_rec.nextFrame < frames) {
        const int32_t count = std::min(frames - g_rec.nextFrame, kChunkFrames);
        const size_t before = out.size;
        PutInputs(out, REPLAY_CHUNK_INPUTS, &game->inputs[static_cast<size_t>(g_rec.nextFrame) * 2],
                  g_rec.nextFrame, count, kPacked);
        if (!out.ok) {
            out.size = before;
            out.ok = true;
            return false;
        }
        g_rec.nextFrame += count;
    }
    if (g_rec.nextCheck < game->checks.size()) {
        const size_t before = out.size;
        PutChecks(out, &game->checks[g_rec.nextCheck], game->checks.size() - g_rec.nextCheck,
                  kPacked);
        if (!out.ok) {
            out.size = before;
            out.ok = true;
            return false;
        }
        g_rec.nextCheck = game->checks.size();
    }
    if (g_rec.eventBytes) {
        const size_t before = out.size;
        const size_t chunk = BeginChunk(out, REPLAY_CHUNK_ROLLBACK);
        for (size_t i = 0; i < g_rec.eventBytes; ++i) PutByte(out, g_rec.events[i]);
        EndChunk(out, chunk);
        if (!out.ok) {
            out.size = before;
            out.ok = true;
            return false;
        }
        g_rec.eventBytes = 0;
    }
    return true;
}

void QueueBytes(const Out& out)
{
    if (!out.size) return;
    Job job;
    job.type = Job::Append;
    job.bytes.assign(out.data, out.data + out.size);
    Push(std::move(job));
}

void QueuePending()
{
    for (bool done = false; !done;) {
        Out out = {g_scratch, sizeof(g_scratch)};
        done = BuildPending(out);
        if (!out.size) break; // nothing fits: never the case with these sizes
        QueueBytes(out);
    }
}

void AddEvent(const ReplayRollbackEvent& event)
{
    Out out = {g_rec.events + g_rec.eventBytes, sizeof(g_rec.events) - g_rec.eventBytes};
    PutRollbackEvent(out, event, kPacked);
    if (out.ok) g_rec.eventBytes += out.size; // else more in a second than the buffer holds
}

// Letters, digits and dashes of a name, for the file name; the header keeps
// the name itself.
void FileNamePart(char* out, size_t size, const char* name, const char* fallback)
{
    size_t used = 0;
    for (const char* at = name; *at && used + 1 < size && used < 16; ++at) {
        const char c = *at;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')
            out[used++] = c;
    }
    out[used] = '\0';
    if (!used) snprintf(out, size, "%s", fallback);
}

template <size_t N>
void CopyText(char (&to)[N], const char* from)
{
    snprintf(to, N, "%s", from ? from : "");
}

bool TryLock(SRWLOCK* lock, DWORD milliseconds)
{
    const ULONGLONG until = GetTickCount64() + milliseconds;
    while (!TryAcquireSRWLockExclusive(lock)) {
        if (GetTickCount64() >= until) return false;
        Sleep(1);
    }
    return true;
}

// A desynced game's file closed by the exit or crash path, or the file of
// the game a crash ended. Those paths start no upload of their own: whoever
// sends the log there takes it (one is enough, the process is ending). The
// path is whole before the flag says so.
char g_unsent[MAX_PATH] = {};
std::atomic<bool> g_hasUnsent{false}, g_unsentDesynced{false};

void NoteUnsent(uint32_t flags, const char* finalPath)
{
    if (!(flags & (REPLAY_FLAG_DESYNC | REPLAY_FLAG_CRASH))) return;
    // A desync the character files explain is not sent (chardata_check.h).
    if (!(flags & REPLAY_FLAG_CRASH) && (flags & REPLAY_FLAG_DATA_DIFFERS)) return;
    g_hasUnsent = false;
    snprintf(g_unsent, sizeof(g_unsent), "%s", finalPath);
    g_unsentDesynced = (flags & REPLAY_FLAG_DESYNC) != 0;
    g_hasUnsent = true;
}

// What the writer has not written yet is written by the calling thread,
// whichever it is, and the open file finished: queued chunks, what the log
// holds past them, and the end. Nothing here allocates.
void FinishNow(bool crash, uint32_t code, uint64_t address)
{
    const bool open = g_active.exchange(false);
    if (!g_wake) return; // never recorded anything
    if (!TryLock(&g_fileLock, kCrashLockMs)) return; // start-up finds the file
    if (!TryLock(&g_queueLock, kCrashLockMs)) {
        ReleaseSRWLockExclusive(&g_fileLock);
        return;
    }
    // Also with no game open: the last one's close may still be queued.
    if (!g_jobsWritten)
        for (const Job& job : g_jobs) {
            Execute(job);
            if (job.type == Job::Close && job.bytes.size() >= sizeof(ReplayFileHeader))
                NoteUnsent(reinterpret_cast<const ReplayFileHeader*>(job.bytes.data())->flags,
                           job.path);
        }
    g_jobsWritten = true;
    if (open && g_file != INVALID_HANDLE_VALUE) {
        ReplayFileHeader& header = g_rec.header;
        for (bool done = false; !done;) {
            Out out = {g_crashScratch, sizeof(g_crashScratch)};
            done = BuildPending(out);
            if (!out.size) break;
            WriteAll(out.data, out.size);
        }
        Out out = {g_crashScratch, sizeof(g_crashScratch)};
        if (crash) {
            // The frames simulated and not yet final, as they were simulated:
            // the crash may be in one of them.
            const int32_t executing = Controller_GetExecutingFrame();
            uint32_t pairs[kTailFrames * 2];
            int32_t count = 0;
            for (int32_t frame = g_rec.nextFrame; frame <= executing && count < kTailFrames;
                 ++frame, ++count) {
                const uint32_t local = Controller_GetRecordedLocalInput(frame);
                const uint32_t remote = Controller_GetUsedRemoteInput(frame);
                pairs[count * 2 + header.localSide] = local;
                pairs[count * 2 + (1 - header.localSide)] = remote;
            }
            if (count) PutInputs(out, REPLAY_CHUNK_TAIL, pairs, g_rec.nextFrame, count, kPacked);
            const size_t chunk = BeginChunk(out, REPLAY_CHUNK_CRASH);
            PutNum(out, code, kPacked);
            PutNum(out, static_cast<uint32_t>(address), kPacked);
            PutNum(out, static_cast<uint32_t>(address >> 32), kPacked);
            PutNum(out, static_cast<uint32_t>(executing), kPacked);
            PutNum(out, g_isResimulating ? 1 : 0, kPacked);
            PutNum(out, static_cast<uint32_t>(g_resimulateCurrentFrame), kPacked);
            EndChunk(out, chunk);
            header.flags |= REPLAY_FLAG_CRASH;
            header.crashFrame = executing;
            header.endReason = REPLAY_END_CRASH;
        } else {
            header.endReason = header.winner != kReplayNoWinner ? REPLAY_END_RESULT
                                                                 : REPLAY_END_ABANDONED;
        }
        header.flags |= REPLAY_FLAG_ENDED;
        header.frames = g_rec.nextFrame;
        PutEnd(out, header.endReason, header.winner, header.frames, kPacked);
        WriteAll(out.data, out.size);
        char finalPath[MAX_PATH];
        FinalName(finalPath, sizeof(finalPath), g_rec.base, header.flags);
        CloseFile(reinterpret_cast<const uint8_t*>(&header), sizeof(header), finalPath);
        NoteUnsent(header.flags, finalPath);
    }
    if (open) g_rec.game = 0;
    ReleaseSRWLockExclusive(&g_queueLock);
    ReleaseSRWLockExclusive(&g_fileLock);
}

} // namespace

void Replay_Init()
{
    if (g_writerStarted.exchange(true)) return;
    if (Rollback_ResolveDllPath(g_directory, sizeof(g_directory), "TimestoneReplays") < 0) {
        g_directory[0] = '\0';
        HookLog("Replay: no folder to write to; replays are off\n");
        return;
    }
    g_wake = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    const HANDLE thread = g_wake ? CreateThread(nullptr, 0, WriterThread, nullptr, 0, nullptr)
                                 : nullptr;
    if (!thread) {
        g_directory[0] = '\0';
        HookLog("Replay: the writer thread could not be started; replays are off\n");
        return;
    }
    CloseHandle(thread);
}

void Replay_Shutdown()
{
    FinishNow(false, 0, 0);
}

void Replay_OnCrash(uint32_t code, uint64_t address)
{
    FinishNow(true, code, address);
}

bool Replay_TakeUnsent(char* path, size_t size, bool& desynced)
{
    if (AutoTest_IsActive() || !g_hasUnsent.exchange(false)) return false;
    snprintf(path, size, "%s", g_unsent);
    desynced = g_unsentDesynced;
    return true;
}

void Replay_SetMatchInfo(const char* p1Name, const char* p2Name, int firstTo, int winsP1,
                         int winsP2)
{
    CopyText(g_info.names[0], p1Name);
    CopyText(g_info.names[1], p2Name);
    const auto byte = [](int value) { return static_cast<uint8_t>(std::clamp(value, 0, 255)); };
    g_info.firstTo = byte(firstTo);
    g_info.wins[0] = byte(winsP1);
    g_info.wins[1] = byte(winsP2);
}

void Replay_RecGameStart(uint32_t gameId)
{
    if (g_rec.game) Replay_RecGameEnd();
    Replay_Init();
    const ReplayGame* game = Replay_FindGame(gameId);
    if (!game || !game->started || !g_directory[0]) return;

    g_rec.game = gameId;
    g_rec.nextFrame = 0;
    g_rec.nextCheck = 0;
    g_rec.eventBytes = 0;
    g_rec.incompleteLogged = false;
    ReplayFileHeader& header = g_rec.header;
    header = ReplayFileHeader{};
    memcpy(header.magic, "TSRP", 4);
    header.version = kReplayVersion;
    header.headerSize = sizeof(header);
    header.flags = kPacked ? uint32_t(REPLAY_FLAG_PACKED) : 0u;
    CopyText(header.build, UMVC3HOOK_VERSION);
    CopyText(header.commit, UMVC3HOOK_GIT_COMMIT);
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    header.startTime = (static_cast<uint64_t>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
    header.desyncFrame = -1;
    header.crashFrame = -1;
    header.gameId = gameId;
    header.matchId = Netplay_MatchId();
    header.seed = game->seed;
    header.opening[0] = game->opening[0];
    header.opening[1] = game->opening[1];
    header.winner = kReplayNoWinner;
    header.localSide = Netplay_IsHost() ? 0 : 1;
    header.delayFrames = static_cast<uint8_t>(std::clamp(Controller_GetDelayFrames(), 0, 255));
    header.rollbackFrames = static_cast<uint8_t>(std::clamp(Controller_GetRollbackFrames(), 0, 255));
    header.firstTo = g_info.firstTo;
    header.wins[0] = g_info.wins[0];
    header.wins[1] = g_info.wins[1];
    header.config = game->config;
    CopyText(header.names[0], g_info.names[0][0] ? g_info.names[0] : "Player 1");
    CopyText(header.names[1], g_info.names[1][0] ? g_info.names[1] : "Player 2");

    SYSTEMTIME local;
    GetLocalTime(&local);
    char names[2][20];
    FileNamePart(names[0], sizeof(names[0]), g_info.names[0], "P1");
    FileNamePart(names[1], sizeof(names[1]), g_info.names[1], "P2");
    // The recorder's side: the two players' files of one game differ (each
    // has its own rollbacks), and two instances on one machine do not collide.
    snprintf(g_rec.base, sizeof(g_rec.base), "%04u-%02u-%02u_%02u-%02u-%02u_%s_vs_%s_P%d",
             local.wYear, local.wMonth, local.wDay, local.wHour, local.wMinute, local.wSecond,
             names[0], names[1], header.localSide + 1);

    Job job;
    job.type = Job::Open;
    job.bytes.assign(reinterpret_cast<const uint8_t*>(&header),
                     reinterpret_cast<const uint8_t*>(&header) + sizeof(header));
    snprintf(job.path, sizeof(job.path), "%s\\%s.tsr.part", g_directory, g_rec.base);
    Push(std::move(job));
    g_active = true;
    HookLog("Replay: recording game %u as %s\n", gameId, g_rec.base);
}

void Replay_RecPump()
{
    if (!g_rec.game) return;
    const ReplayGame* game = Replay_FindGame(g_rec.game);
    if (!game) {
        Replay_RecGameEnd(); // the log moved on without it
        return;
    }
    if (game->Frames() - g_rec.nextFrame >= kFlushFrames) QueuePending();
}

void Replay_RecGameEnd()
{
    if (!g_rec.game) return;
    // The crash or exit path may be finishing the file right now.
    if (!g_active.exchange(false)) return;
    QueuePending();
    ReplayFileHeader& header = g_rec.header;
    header.endReason = header.winner != kReplayNoWinner ? REPLAY_END_RESULT : REPLAY_END_ABANDONED;
    header.flags |= REPLAY_FLAG_ENDED;
    header.frames = g_rec.nextFrame;
    Out out = {g_scratch, sizeof(g_scratch)};
    PutEnd(out, header.endReason, header.winner, header.frames, kPacked);
    QueueBytes(out);

    Job job;
    job.type = Job::Close;
    job.bytes.assign(reinterpret_cast<const uint8_t*>(&header),
                     reinterpret_cast<const uint8_t*>(&header) + sizeof(header));
    FinalName(job.path, sizeof(job.path), g_rec.base, header.flags);
    Push(std::move(job));
    HookLog("Replay: game %u closed after %d frames (%s)\n", g_rec.game, header.frames,
            header.endReason == REPLAY_END_RESULT ? "played to a result" : "no result");
    g_rec.game = 0;
}

void Replay_RecResult(int32_t winTeam)
{
    if (g_rec.game && (winTeam == 0 || winTeam == 1))
        g_rec.header.winner = static_cast<uint8_t>(winTeam);
}

void Replay_RecDesync(int32_t frame)
{
    if (!g_rec.game || (g_rec.header.flags & REPLAY_FLAG_DESYNC)) return;
    g_rec.header.flags |= REPLAY_FLAG_DESYNC;
    if (CharData_Differs()) g_rec.header.flags |= REPLAY_FLAG_DATA_DIFFERS;
    g_rec.header.desyncFrame = frame;
    // The peer's half may have come after the game began.
    if (!g_rec.header.matchId) g_rec.header.matchId = Netplay_MatchId();
    // Both checksums of the frames up to it, as far as the rings still have
    // them: the first that differs is where to look.
    Out out = {g_scratch, sizeof(g_scratch)};
    const size_t chunk = BeginChunk(out, REPLAY_CHUNK_DESYNC);
    const int32_t first = std::max(0, frame - kDesyncSamples + 1);
    PutNum(out, static_cast<uint32_t>(frame), kPacked);
    PutNum(out, static_cast<uint32_t>(frame - first + 1), kPacked);
    for (int32_t at = first; at <= frame; ++at) {
        uint32_t local = 0, remote = 0;
        const int valid = Controller_GetChecksumPair(at, &local, &remote);
        PutNum(out, static_cast<uint32_t>(at), kPacked);
        PutNum(out, static_cast<uint32_t>(valid), kPacked);
        PutNum(out, local, kPacked);
        PutNum(out, remote, kPacked);
    }
    EndChunk(out, chunk);
    // This side's checksums of the same frames in parts, so the two players'
    // files say what differed first: positions, life, actions or whose RNG.
    static ReplayCheck parts[kDesyncSamples];
    size_t count = 0;
    for (int32_t at = first; at <= frame; ++at) {
        ReplayCheck& check = parts[count];
        check.frame = at;
        if (Controller_GetChecksumDetail(at, &check.checksum, check.parts, check.rng)) ++count;
    }
    if (count) PutChecks(out, parts, count, kPacked, REPLAY_CHUNK_DESYNC_PARTS);
    if (out.ok) QueueBytes(out);
    HookLog("Replay: game %u marked as a desync at frame %d%s\n", g_rec.game, frame,
            (g_rec.header.flags & REPLAY_FLAG_DATA_DIFFERS)
                ? " (expected: the players' character files differ)" : "");
}

void Replay_RecRollback(int32_t startFrame, int32_t endFrame)
{
    if (!g_rec.game || endFrame <= startFrame) return;
    AddEvent({false, startFrame, static_cast<uint32_t>(endFrame - startFrame), 0});
}

void Replay_RecMisprediction(int32_t frame, uint32_t used, uint32_t actual)
{
    if (!g_rec.game || used == actual) return;
    AddEvent({true, frame, used, actual});
}

void Replay_RecIncomplete(int32_t frame)
{
    if (!g_rec.game) return;
    g_rec.header.flags |= REPLAY_FLAG_INCOMPLETE;
    if (g_rec.incompleteLogged) return;
    g_rec.incompleteLogged = true;
    HookLog("Replay: the inputs of frame %d were gone before they were logged; this replay "
            "will not play back right from there\n", frame);
}

// ---------------------------------------------------------------------------
// The library
// ---------------------------------------------------------------------------
namespace {
std::vector<ReplayEntry> g_library;

bool ReadHeader(const char* path, ReplayFileHeader* header)
{
    const HANDLE file = CreateFileA(path, GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD read = 0;
    const bool good = ReadFile(file, header, sizeof(*header), &read, nullptr) &&
                      read == sizeof(*header) && memcmp(header->magic, "TSRP", 4) == 0 &&
                      header->version == kReplayVersion;
    CloseHandle(file);
    return good;
}
} // namespace

int Replay_LibraryRefresh()
{
    Replay_Init();
    g_library.clear();
    if (!g_directory[0]) return 0;
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof(pattern), "%s\\*.tsr", g_directory);
    WIN32_FIND_DATAA found;
    const HANDLE find = FindFirstFileA(pattern, &found);
    if (find == INVALID_HANDLE_VALUE) return 0;
    do {
        ReplayEntry entry = {};
        char path[MAX_PATH];
        snprintf(path, sizeof(path), "%s\\%s", g_directory, found.cFileName);
        if (strlen(found.cFileName) >= sizeof(entry.name) || !ReadHeader(path, &entry.header))
            continue;
        CopyText(entry.name, found.cFileName);
        // Text from a file: always ended.
        entry.header.names[0][sizeof(entry.header.names[0]) - 1] = '\0';
        entry.header.names[1][sizeof(entry.header.names[1]) - 1] = '\0';
        entry.header.build[sizeof(entry.header.build) - 1] = '\0';
        g_library.push_back(entry);
    } while (FindNextFileA(find, &found));
    FindClose(find);
    // Names begin with the date and time: newest first.
    std::sort(g_library.begin(), g_library.end(), [](const ReplayEntry& a, const ReplayEntry& b) {
        return strcmp(a.name, b.name) > 0;
    });
    return static_cast<int>(g_library.size());
}

int Replay_LibraryCount()
{
    return static_cast<int>(g_library.size());
}

const ReplayEntry* Replay_LibraryEntry(int index)
{
    return index >= 0 && index < Replay_LibraryCount() ? &g_library[index] : nullptr;
}

bool Replay_LibraryDelete(int index)
{
    const ReplayEntry* entry = Replay_LibraryEntry(index);
    if (!entry) return false;
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\%s", g_directory, entry->name);
    if (!DeleteFileA(path)) return false;
    HookLog("Replay: deleted %s\n", entry->name);
    g_library.erase(g_library.begin() + index);
    return true;
}

// ---------------------------------------------------------------------------
// Playback
// ---------------------------------------------------------------------------
extern "C" void Controller_SetFrameCounter(int32_t frame);
extern "C" uint32_t Controller_ChecksumNow(uint32_t parts[4]);
// A line in the state trace (below): a recorded rollback is about to be run.
void Replay_TraceRollback(int32_t start, int32_t live);
// ...and it is over: how long it took goes in the trace.
void Replay_TraceRollbackDone();

// [playback-begin] (no platform code up to the end marker: tools/test_replay.py)
namespace {

// sAction's step while the fight itself runs: the only time the game can be
// re-simulated, so the only time snapshots are kept or gone back to.
constexpr int32_t kFightStep = 5;
// ...and the first step a player's game rolls back in (controller.cpp,
// IsPastIntroStep): the players can already move before the fight is called.
// A game played as it was has to roll back wherever its recorder did.
constexpr int32_t kFirstRollbackStep = 2;
constexpr int32_t kJumpFrames = 5 * 60; // back / forward
// Frames simulated ahead of each drawn one while going to a frame: what the
// spectator's catch-up has always used.
constexpr int32_t kSeekChunk = 8;
constexpr int kMaxSpeed = 8;
// Kept snapshots (rollback.h, ROLLBACK_PINNED): one this many frames apart,
// twice as far apart each time the slots run out. Two are set aside, for the
// first frame of the fight and for where a takeover began.
constexpr int32_t kKeyInterval = 256;
constexpr size_t kKeySlots = ROLLBACK_PINNED - 2;

// One of the recording player's rollbacks, with the inputs it corrected.
struct TestEvent {
    int32_t start = 0; // frame restored
    int32_t live = 0;  // frame the game was on: frames [start, live) were replayed
    struct Wrong {
        int32_t frame;
        uint32_t used;
        uint32_t actual; // what the rollback replayed the frame with
    };
    std::vector<Wrong> wrong;
};

struct Playback {
    bool launchPending = false;
    bool playing = false;
    ReplayMode mode = ReplayMode::Watch;
    ReplayFile file; // as it was read: the inputs here are never changed
    char name[200] = {};
    uint32_t game = 0;
    int32_t frames = 0; // frames the replay has
    int32_t frame = 0;  // the next to simulate, as of the last tick
    int32_t shown = -1; // the last one simulated: the picture on screen
    bool inFight = false;
    bool paused = false;
    bool ended = false;
    int stepFrames = 0; // single frames owed while paused
    int speed = 1;
    // Going to a frame: it is the last one simulated when that is done.
    int32_t seekTarget = -1;
    bool seekBack = false; // the way there has not been chosen yet
    bool restartWanted = false;
    // Kept snapshots, in frame order.
    std::vector<int32_t> keys;
    int32_t keyInterval = kKeyInterval;
    int32_t firstFightKey = -1;
    bool keysBad = false;    // one of them did not restore the game: restarts from here on
    int32_t jumpKey = -1;    // to be restored before the next frame
    int32_t verifyFrom = -1; // restored to here: the next check says whether it held
    bool mismatch = false;   // a check differed with nothing to blame but the replay
    // Takeover.
    int takeTeam = -1;
    int32_t takeFrame = -1;
    bool takeKeyWanted = false;
    // Rollback test, and the rollbacks of a game played as it was.
    std::vector<TestEvent> events;
    // As played: only the rollbacks numbered [firstEvent, lastEvent] happen;
    // the frames of the others are simulated right the first time.
    int32_t firstEvent = 0, lastEvent = INT32_MAX;
    size_t nextEvent = 0;
    int tested = 0, failed = 0, skipped = 0;
};
Playback g_play;

// What the overlay thread draws from.
struct Status {
    std::atomic<bool> playing{false}, paused{false}, ended{false}, seeking{false},
        mismatch{false}, test{false}, asPlayed{false};
    std::atomic<int32_t> frame{0}, frames{0}, speed{1}, desyncFrame{-1}, crashFrame{-1},
        takeFrame{-1}, takeTeam{-1}, tested{0}, failed{0}, events{0};
};
Status g_status;

ReplayGame* PlayGame()
{
    return Replay_FindGame(g_play.game);
}

void PublishStatus()
{
    const Playback& p = g_play;
    g_status.playing = p.playing;
    g_status.paused = p.paused;
    g_status.ended = p.ended;
    g_status.seeking = p.seekTarget >= 0;
    g_status.mismatch = p.mismatch;
    g_status.test = p.mode != ReplayMode::Watch;
    g_status.asPlayed = p.mode == ReplayMode::AsPlayed;
    g_status.frame = p.shown;
    g_status.frames = p.frames;
    g_status.speed = p.speed;
    g_status.desyncFrame = p.file.header.desyncFrame;
    g_status.crashFrame = p.file.header.crashFrame;
    g_status.takeFrame = p.takeFrame;
    g_status.takeTeam = p.takeTeam;
    g_status.tested = p.tested;
    g_status.failed = p.failed;
    g_status.events = static_cast<int32_t>(p.events.size());
}

void DropKey(size_t index)
{
    Rollback_UnpinFrame(g_play.keys[index]);
    if (g_play.keys[index] == g_play.firstFightKey) g_play.firstFightKey = -1;
    g_play.keys.erase(g_play.keys.begin() + index);
}

// The game from this frame on is no longer what the snapshots after it saw.
void DropKeysAfter(int32_t frame)
{
    while (!g_play.keys.empty() && g_play.keys.back() > frame) DropKey(g_play.keys.size() - 1);
}

void DropAllKeys()
{
    while (!g_play.keys.empty()) DropKey(g_play.keys.size() - 1);
    g_play.keyInterval = kKeyInterval;
    g_play.firstFightKey = -1;
}

bool KeepKey(int32_t frame)
{
    if (std::find(g_play.keys.begin(), g_play.keys.end(), frame) != g_play.keys.end()) return true;
    if (!Rollback_PinFrame(frame)) return false;
    Rollback_SaveSnapshot(frame);
    if (!Rollback_HasSnapshot(frame)) {
        Rollback_UnpinFrame(frame);
        return false;
    }
    g_play.keys.insert(std::upper_bound(g_play.keys.begin(), g_play.keys.end(), frame), frame);
    return true;
}

// One for every stretch of `keyInterval` frames, taken on the first frame of
// it that is played (frames gone through undrawn are not seen here). When the
// slots for these are all taken the stretches double, and each keeps the
// earliest of the two it had.
void KeepRegularKey(int32_t frame)
{
    Playback& p = g_play;
    const auto regular = [&p](int32_t key) {
        return key != p.firstFightKey && key != p.takeFrame;
    };
    const auto taken = [&p, &regular](int32_t stretch) {
        for (int32_t key : p.keys)
            if (regular(key) && key / p.keyInterval == stretch) return true;
        return false;
    };
    if (frame <= 0 || taken(frame / p.keyInterval)) return;
    size_t count = 0;
    for (int32_t key : p.keys) count += regular(key) ? 1 : 0;
    if (count >= kKeySlots) {
        p.keyInterval *= 2;
        int32_t kept = -1; // the stretch the last key that stays is in
        for (size_t i = 0; i < p.keys.size();) {
            if (!regular(p.keys[i])) {
                ++i;
            } else if (p.keys[i] / p.keyInterval == kept) {
                DropKey(i);
            } else {
                kept = p.keys[i++] / p.keyInterval;
            }
        }
        HookLog("Replay: kept snapshots are now %d frames apart\n", p.keyInterval);
        if (taken(frame / p.keyInterval)) return;
    }
    KeepKey(frame);
}

// The newest kept snapshot at or before `frame`, or -1.
int32_t KeyAtOrBefore(int32_t frame)
{
    int32_t best = -1;
    for (int32_t key : g_play.keys)
        if (key <= frame && Rollback_HasSnapshot(key)) best = key;
    return best;
}

void BeginSeek(int32_t target)
{
    Playback& p = g_play;
    const int32_t last = p.takeTeam >= 0 ? target : p.frames - 1;
    p.seekTarget = std::clamp(target, 0, std::max(0, last));
    p.seekBack = p.seekTarget < p.shown;
    p.stepFrames = 0;
    if (p.seekTarget == p.shown) p.seekTarget = -1; // already there
    p.ended = false;
}

// A check may be passed over while frames are not drawn; while one is owed
// after a jump, the frames stop on it.
void StopOnCheck(int32_t frame, int32_t* fastForward)
{
    Playback& p = g_play;
    if (p.verifyFrom < 0) return;
    const ReplayGame* game = PlayGame();
    if (!game) return;
    for (const ReplayCheck& check : game->checks) {
        if (check.frame < frame || check.frame < p.verifyFrom) continue;
        if (frame + *fastForward > check.frame) *fastForward = check.frame - frame;
        return;
    }
    p.verifyFrom = -1; // no check left to ask
}

void BuildTestEvents()
{
    Playback& p = g_play;
    p.events.clear();
    for (const ReplayRollbackEvent& event : p.file.rollbacks) {
        if (!event.misprediction) {
            TestEvent test;
            test.start = event.frame;
            test.live = event.frame + static_cast<int32_t>(event.used);
            p.events.push_back(test);
        } else if (!p.events.empty() && event.frame >= p.events.back().start &&
                   event.frame < p.events.back().live) {
            p.events.back().wrong.push_back({event.frame, event.used, event.actual});
        }
    }
    if (p.firstEvent > 0 || static_cast<size_t>(p.lastEvent) + 1 < p.events.size()) {
        const size_t first = std::min(static_cast<size_t>(p.firstEvent), p.events.size());
        const size_t end = std::min(static_cast<size_t>(p.lastEvent) + 1, p.events.size());
        p.events.erase(p.events.begin() + std::max(first, end), p.events.end());
        p.events.erase(p.events.begin(), p.events.begin() + first);
    }
}

// One of the recorded rollbacks, run again at the frame it happened on.
void RunRollbackTest(const TestEvent& event)
{
    Playback& p = g_play;
    ReplayGame* game = PlayGame();
    if (!game || event.wrong.empty() || event.start < 0 ||
        static_cast<size_t>(event.live) * 2 > game->inputs.size())
        return;
    const int team = 1 - (p.file.header.localSide & 1); // the recorder's opponent
    uint32_t cleanParts[4], parts[4];
    const uint32_t clean = Controller_ChecksumNow(cleanParts);
    std::vector<uint32_t> actual;
    for (const TestEvent::Wrong& wrong : event.wrong) {
        uint32_t& input = game->inputs[static_cast<size_t>(wrong.frame) * 2 + team];
        actual.push_back(input);
        input = wrong.used;
    }
    Rollback_ReSimulate(event.start, event.live); // as the player had simulated them
    for (size_t i = 0; i < event.wrong.size(); ++i)
        game->inputs[static_cast<size_t>(event.wrong[i].frame) * 2 + team] = actual[i];
    Rollback_ReSimulate(event.start, event.live); // and the correction
    Controller_SetFrameCounter(event.live);
    const uint32_t after = Controller_ChecksumNow(parts);
    ++p.tested;
    if (after == clean) return;
    ++p.failed;
    static const char* const names[4] = {"position", "life", "action", "rng"};
    char detail[128] = "";
    size_t used = 0;
    for (int i = 0; i < 4 && used < sizeof(detail); ++i) {
        if (parts[i] == cleanParts[i]) continue;
        const int written = snprintf(detail + used, sizeof(detail) - used, " %s %08X/%08X", names[i],
                                     cleanParts[i], parts[i]);
        if (written > 0) used += static_cast<size_t>(written);
    }
    HookLog("Replay: ROLLBACK TEST FAILED at frame %d: restoring %d and replaying %d frames "
            "(%zu inputs corrected) did not give the state a game without it has "
            "(clean/after:%s)\n", event.live, event.start, event.live - event.start,
            event.wrong.size(), detail);
}

// The log's game as the file has it: undoes a takeover.
void RestoreInputs()
{
    ReplayGame* game = PlayGame();
    if (!game) return;
    game->inputs = g_play.file.inputs;
    game->inputs.insert(game->inputs.end(), g_play.file.tail.begin(), g_play.file.tail.end());
    game->checks = g_play.file.checks;
}

// As played: the opponent's team gets, for each frame, the input the recorder
// first simulated it with. Each rollback then puts in what it replayed the
// frame with (which may be another guess, corrected by a later one).
void SetWrong(const TestEvent& event, bool corrected)
{
    ReplayGame* game = PlayGame();
    if (!game) return;
    const int team = 1 - (g_play.file.header.localSide & 1); // the recorder's opponent
    for (const TestEvent::Wrong& wrong : event.wrong) {
        const size_t at = static_cast<size_t>(wrong.frame) * 2 + team;
        if (wrong.frame >= 0 && at < game->inputs.size())
            game->inputs[at] = corrected ? wrong.actual : wrong.used;
    }
}

void ResetAsPlayedInputs()
{
    Playback& p = g_play;
    p.nextEvent = 0;
    if (p.mode != ReplayMode::AsPlayed) return;
    RestoreInputs();
    // Last to first, so a frame guessed more than once ends on its first guess.
    for (size_t i = p.events.size(); i-- > 0;) SetWrong(p.events[i], false);
}

// Before `frame` is played live: the recorder's rollbacks that happened with
// the game on this frame, as they happened.
void RunAsPlayed(int32_t frame)
{
    Playback& p = g_play;
    while (p.nextEvent < p.events.size() && p.events[p.nextEvent].live <= frame) {
        const TestEvent& event = p.events[p.nextEvent++];
        SetWrong(event, true);
        if (event.live == frame && Rollback_HasSnapshot(event.start)) {
            Replay_TraceRollback(event.start, event.live);
            Rollback_ReSimulate(event.start, event.live);
            Replay_TraceRollbackDone();
            Controller_SetFrameCounter(event.live);
            ++p.tested;
        } else {
            ++p.skipped; // began before the fight did
        }
    }
}

} // namespace

bool Replay_TakeLaunch(uint32_t* gameId)
{
    Playback& p = g_play;
    if (!p.launchPending) return false;
    p.launchPending = false;
    // The game's own number: the intro picks are drawn from it (rollback_rng.cpp).
    p.game = p.file.header.gameId ? p.file.header.gameId : 1;
    Replay_Games().clear();
    ReplayGame& game = Replay_PushGame(p.game, p.file.header.config);
    game.started = true;
    game.seed = p.file.header.seed;
    game.opening[0] = p.file.header.opening[0] <= 2 ? p.file.header.opening[0] : 0;
    game.opening[1] = p.file.header.opening[1] <= 2 ? p.file.header.opening[1] : 0;
    RestoreInputs();
    ResetAsPlayedInputs();
    p.playing = true;
    PublishStatus();
    if (gameId) *gameId = p.game;
    return true;
}

bool Replay_IsPlaying()
{
    // Asked from the overlay thread too.
    return g_status.playing.load(std::memory_order_relaxed);
}

std::atomic<ReplayMenuAction> g_menuAction{ReplayMenuAction::None};

void Replay_RequestMenuAction(ReplayMenuAction action)
{
    g_menuAction.store(action, std::memory_order_release);
}

int Replay_ShownTakeoverTeam()
{
    return g_status.playing.load(std::memory_order_relaxed)
        ? g_status.takeTeam.load(std::memory_order_relaxed) : -1;
}

bool Replay_ShownRollbackTest()
{
    return g_status.test.load(std::memory_order_relaxed);
}

bool Replay_RollsBackInStep(int32_t actionStep)
{
    return actionStep == kFightStep ||
           (g_play.playing && g_play.mode == ReplayMode::AsPlayed && actionStep >= kFirstRollbackStep);
}

const char* Replay_BuildVersion()
{
    return UMVC3HOOK_VERSION;
}

void Replay_Close()
{
    if (g_play.playing) {
        DropAllKeys();
        if (g_play.mode == ReplayMode::RollbackTest)
            HookLog("Replay: rollback test of %s: %d of %zu rollbacks run, %d failed, %d not "
                    "reached in the fight\n", g_play.name, g_play.tested, g_play.events.size(),
                    g_play.failed, g_play.skipped);
        if (g_play.mode == ReplayMode::AsPlayed)
            HookLog("Replay: %s as played: %d of %zu rollbacks run, %d not reached in the "
                    "fight\n", g_play.name, g_play.tested, g_play.events.size(), g_play.skipped);
        HookLog("Replay: closed %s\n", g_play.name);
    }
    g_play = Playback{};
    PublishStatus();
}

bool Replay_GetNames(const char** p1, const char** p2)
{
    if (!g_play.playing) return false;
    if (p1) *p1 = g_play.file.header.names[0];
    if (p2) *p2 = g_play.file.header.names[1];
    return true;
}

ReplayStep Replay_PlayNext(int32_t frame, int32_t actionStep, int32_t* fastForward)
{
    Playback& p = g_play;
    if (fastForward) *fastForward = 0;
    if (!p.playing) return ReplayStep::Hold;
    p.frame = frame;
    p.shown = frame - 1;
    p.inFight = actionStep == kFightStep ||
                (p.mode == ReplayMode::AsPlayed && actionStep >= kFirstRollbackStep);
    switch (g_menuAction.exchange(ReplayMenuAction::None, std::memory_order_acq_rel)) {
    case ReplayMenuAction::Restart: Replay_PlayRestart(); break;
    case ReplayMenuAction::TakeP1: Replay_PlayTakeover(0); break;
    case ReplayMenuAction::TakeP2: Replay_PlayTakeover(1); break;
    case ReplayMenuAction::Retry: Replay_PlayRetry(); break;
    case ReplayMenuAction::Return: Replay_PlayReturn(); break;
    case ReplayMenuAction::None: break;
    }
    const auto restart = [&p]() {
        // The start-up barrier frees every snapshot (Rollback_FreeSnapshots).
        DropAllKeys();
        p.jumpKey = -1;
        p.verifyFrom = -1;
        ResetAsPlayedInputs(); // the rollbacks from the first again
        p.ended = false;
        p.shown = -1;
        PublishStatus();
        return ReplayStep::Restart;
    };
    if (p.restartWanted) {
        p.restartWanted = false;
        return restart();
    }
    // A takeover has no end of its own: it goes on past the recording.
    const int32_t end = p.takeTeam >= 0 ? INT32_MAX : p.frames;
    int32_t ahead = 0;
    bool arriving = false;
    ReplayStep step = ReplayStep::Play;
    if (p.seekTarget >= 0 && p.seekBack) {
        p.seekBack = false;
        const int32_t key = p.inFight && !p.keysBad && p.mode == ReplayMode::Watch
            ? KeyAtOrBefore(p.seekTarget) : -1;
        // From a kept snapshot when there is one; otherwise from the top.
        if (key < 0) return restart();
        p.jumpKey = key; // restored by Replay_PlayBeforeFrame, this tick
    } else if (p.seekTarget >= 0) {
        if (frame > p.seekTarget) {
            p.seekTarget = -1; // there
        } else {
            ahead = std::min(kSeekChunk, p.seekTarget - frame);
            // In the fight the frames ahead are all simulated this tick, and
            // one frame always is: this is the last tick of the way. (Before
            // the fight they may not all be, and the target stays up.)
            if (frame + ahead == p.seekTarget && (p.inFight || ahead == 0)) arriving = true;
        }
    }
    if (p.seekTarget < 0 && p.jumpKey < 0 && !arriving) {
        if (frame >= end) {
            p.ended = true;
            p.paused = true;
        }
        if (p.paused) {
            if (p.stepFrames > 0 && frame < end) --p.stepFrames;
            else step = ReplayStep::Hold;
        } else {
            ahead = p.speed - 1;
        }
    }
    // The rollback test looks at every frame of the fight: none is skipped.
    // As played, every frame is a live one, as it was for the player.
    if (p.mode != ReplayMode::Watch && p.inFight) ahead = 0;
    if (end != INT32_MAX && frame + ahead >= end) ahead = std::max(0, end - 1 - frame);
    if (p.jumpKey >= 0) ahead = 0;
    StopOnCheck(frame, &ahead);
    // Still the last tick of the way with whatever was taken off the count.
    if (arriving && frame + ahead == p.seekTarget) p.seekTarget = -1;
    // As played, a frame that cannot be rolled back to is played right the
    // first time: a guess here would never be corrected.
    if (step == ReplayStep::Play && p.mode == ReplayMode::AsPlayed && !p.inFight) {
        ReplayGame* game = PlayGame();
        const size_t team = 1 - (p.file.header.localSide & 1);
        for (int32_t f = frame; game && f <= frame + ahead; ++f) {
            const size_t at = static_cast<size_t>(f) * 2 + team;
            if (at < game->inputs.size() && at < p.file.inputs.size()) game->inputs[at] = p.file.inputs[at];
        }
    }
    if (step == ReplayStep::Play) {
        if (fastForward) *fastForward = ahead;
        // Before the fight fewer may be simulated than asked; the next tick
        // has the frame it really got to.
        if (p.jumpKey < 0) p.shown = p.inFight ? frame + ahead : frame;
    }
    PublishStatus();
    return step;
}

void Replay_PlayBeforeFrame(int32_t frame, bool inFight)
{
    Playback& p = g_play;
    if (!p.playing) return;
    if (p.jumpKey >= 0) {
        const int32_t key = p.jumpKey;
        p.jumpKey = -1;
        if (!inFight || !Rollback_HasSnapshot(key)) {
            p.restartWanted = true; // the long way, from the next tick
            return;
        }
        // The snapshot is restored and its own frame simulated, and that is
        // this tick's frame; the game is then on the one after it, and goes
        // on from there to the target.
        Rollback_ReSimulate(key, key + 1);
        Controller_SetFrameCounter(key + 1);
        p.shown = key;
        if (p.seekTarget >= 0 && p.seekTarget <= key) p.seekTarget = -1; // and that is the frame wanted
        p.verifyFrom = key + 1;
        // Rollbacks that happened after this frame come up again.
        p.nextEvent = 0;
        HookLog("Replay: went back from frame %d to the snapshot kept at %d\n", frame, key);
        return;
    }
    if (!inFight) return;
    if (p.mode == ReplayMode::AsPlayed) {
        RunAsPlayed(frame);
        // Every frame's snapshot goes to the ring, as in the match itself.
        Rollback_SaveSnapshot(frame);
        return;
    }
    if (p.mode == ReplayMode::RollbackTest) {
        while (p.nextEvent < p.events.size() && p.events[p.nextEvent].live < frame) {
            ++p.nextEvent;
            ++p.skipped;
        }
        while (p.nextEvent < p.events.size() && p.events[p.nextEvent].live == frame) {
            const TestEvent& event = p.events[p.nextEvent++];
            if (Rollback_HasSnapshot(event.start)) RunRollbackTest(event);
            else ++p.skipped; // began before the fight did
        }
        // Every frame's snapshot goes to the ring, as in the match itself.
        Rollback_SaveSnapshot(frame);
        return;
    }
    if (p.keysBad) return;
    if (p.firstFightKey < 0 && KeepKey(frame)) p.firstFightKey = frame;
    if (p.takeKeyWanted && frame == p.takeFrame) {
        p.takeKeyWanted = false;
        KeepKey(frame);
    }
    KeepRegularKey(frame);
}

void Replay_PlayOnCheck(int32_t frame, bool matches)
{
    Playback& p = g_play;
    if (!p.playing) return;
    if (p.verifyFrom >= 0 && frame >= p.verifyFrom) {
        const int32_t from = p.verifyFrom;
        p.verifyFrom = -1;
        if (matches) return;
        // The snapshot did not bring the game back to what it was: no more
        // of them, and this stretch again from the top.
        p.keysBad = true;
        DropAllKeys();
        HookLog("Replay: the game after going back to frame %d does not match the players' at "
                "frame %d; restarting instead, and no more snapshots are used\n", from - 1,
                frame);
        p.seekTarget = frame;
        p.seekBack = true;
        return;
    }
    if (!matches && !p.mismatch) {
        p.mismatch = true;
        if (p.mode == ReplayMode::AsPlayed)
            HookLog("Replay: AS PLAYED, the game differs from the recorder's at frame %d, after "
                    "%d of its rollbacks\n", frame, p.tested);
        HookLog("Replay: this simulation differs from the players' at frame %d (build %s, "
                "replay's %s)\n", frame, UMVC3HOOK_VERSION, p.file.header.build);
    }
}

void Replay_PlayControls(const ReplayControls& controls)
{
    Playback& p = g_play;
    if (!p.playing || p.takeTeam >= 0) return; // a takeover's pad is the player's
    if (controls.pause) {
        const bool again = p.ended;
        if (again) BeginSeek(0); // from the top
        p.paused = again ? false : !p.paused;
        p.stepFrames = 0;
    }
    if (controls.faster) p.speed = p.speed < kMaxSpeed ? p.speed * 2 : 1;
    if (controls.normal) p.speed = 1;
    if (controls.forward) {
        if (p.paused && p.seekTarget < 0) ++p.stepFrames;
        else BeginSeek((p.seekTarget >= 0 ? p.seekTarget : p.shown) + kJumpFrames);
    }
    if (controls.back) {
        if (p.paused && p.seekTarget < 0) BeginSeek(p.shown - 1);
        else BeginSeek((p.seekTarget >= 0 ? p.seekTarget : p.shown) - kJumpFrames);
    }
    PublishStatus();
}

void Replay_PlayRestart()
{
    if (!g_play.playing) return;
    g_play.restartWanted = true;
    g_play.seekTarget = -1;
    g_play.paused = false;
    g_play.stepFrames = 0;
}

void Replay_PlayTakeover(int team)
{
    Playback& p = g_play;
    ReplayGame* game = PlayGame();
    if (!p.playing || !game || p.takeTeam >= 0 || (team != 0 && team != 1) ||
        p.mode != ReplayMode::Watch)
        return;
    p.takeTeam = team;
    p.takeFrame = p.frame;
    // From here on the team does what the pad says, and nothing where the
    // pad was not read; the players' checksums no longer apply.
    for (size_t at = static_cast<size_t>(p.takeFrame) * 2 + team; at < game->inputs.size(); at += 2)
        game->inputs[at] = 0;
    game->checks.erase(std::remove_if(game->checks.begin(), game->checks.end(),
                                      [&p](const ReplayCheck& check) {
                                          return check.frame >= p.takeFrame;
                                      }),
                       game->checks.end());
    DropKeysAfter(p.takeFrame);
    p.takeKeyWanted = true;
    p.verifyFrom = -1;
    p.seekTarget = -1;
    p.paused = false;
    p.ended = false;
    p.stepFrames = 0;
    p.speed = 1;
    HookLog("Replay: player %d taken over at frame %d\n", team + 1, p.takeFrame);
    PublishStatus();
}

void Replay_PlayRetry()
{
    Playback& p = g_play;
    ReplayGame* game = PlayGame();
    if (!p.playing || !game || p.takeTeam < 0) return;
    for (size_t at = static_cast<size_t>(p.takeFrame) * 2 + p.takeTeam; at < game->inputs.size();
         at += 2)
        game->inputs[at] = 0;
    DropKeysAfter(p.takeFrame);
    // To the snapshot kept there; the pad has the team from the frame after.
    p.seekTarget = p.takeFrame;
    p.seekBack = true;
    p.paused = false;
    p.ended = false;
    PublishStatus();
}

void Replay_PlayReturn()
{
    Playback& p = g_play;
    if (!p.playing || p.takeTeam < 0) return;
    const int32_t back = p.takeFrame;
    DropKeysAfter(back);
    RestoreInputs();
    p.takeTeam = -1;
    p.takeFrame = -1;
    p.takeKeyWanted = false;
    p.seekTarget = back;
    p.seekBack = true;
    p.paused = true; // stands on the frame it was taken over at
    p.ended = false;
    HookLog("Replay: back to the recording at frame %d\n", back);
    PublishStatus();
}

int Replay_PlayTakeoverTeam()
{
    return g_play.playing ? g_play.takeTeam : -1;
}

void Replay_PlayRecordInput(int team, int32_t frame, uint32_t input)
{
    Playback& p = g_play;
    ReplayGame* game = PlayGame();
    if (!p.playing || !game || team != p.takeTeam || frame < p.takeFrame || frame < 0 ||
        static_cast<uint32_t>(frame) >= kMaxFileFrames)
        return;
    const size_t at = static_cast<size_t>(frame) * 2 + team;
    if (game->inputs.size() <= at) game->inputs.resize((static_cast<size_t>(frame) + 1) * 2, 0);
    if (game->inputs[at] == input) return;
    game->inputs[at] = input;
    DropKeysAfter(frame); // what was kept past here saw another input
}
// [playback-end]

namespace {
bool LoadFile(const char* name, ReplayFile* out)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\%s", g_directory, name);
    const HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    const DWORD size = GetFileSize(file, nullptr);
    std::vector<uint8_t> bytes(size != INVALID_FILE_SIZE && size <= 16u * 1024 * 1024 ? size : 0);
    DWORD read = 0;
    const bool good = !bytes.empty() && ReadFile(file, bytes.data(), size, &read, nullptr) &&
                      read == size && Replay_Parse(bytes.data(), bytes.size(), out);
    CloseHandle(file);
    return good;
}

} // namespace

namespace {
bool LoadPath(const char* path, ReplayFile* out)
{
    const HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    const DWORD size = GetFileSize(file, nullptr);
    std::vector<uint8_t> bytes(size != INVALID_FILE_SIZE && size <= 16u * 1024 * 1024 ? size : 0);
    DWORD read = 0;
    const bool good = !bytes.empty() && ReadFile(file, bytes.data(), size, &read, nullptr) &&
                      read == size && Replay_Parse(bytes.data(), bytes.size(), out);
    CloseHandle(file);
    return good;
}

const char* ModeName(ReplayMode mode)
{
    return mode == ReplayMode::RollbackTest ? ", rollback test"
         : mode == ReplayMode::AsPlayed ? ", as played" : "";
}

// g_play.file is read: the rest of what playing it needs.
void OpenLoaded(const char* name, ReplayMode mode, int32_t firstRollback, int32_t lastRollback)
{
    Playback& p = g_play;
    snprintf(p.name, sizeof(p.name), "%s", name);
    p.file.header.names[0][sizeof(p.file.header.names[0]) - 1] = '\0';
    p.file.header.names[1][sizeof(p.file.header.names[1]) - 1] = '\0';
    p.file.header.build[sizeof(p.file.header.build) - 1] = '\0';
    p.mode = mode;
    // A crash's last frames were simulated too, on inputs not yet final.
    p.frames = static_cast<int32_t>((p.file.inputs.size() + p.file.tail.size()) / 2);
    if (mode == ReplayMode::AsPlayed) {
        p.firstEvent = std::max(0, firstRollback);
        p.lastEvent = lastRollback;
    }
    if (mode != ReplayMode::Watch) BuildTestEvents();
    p.launchPending = true;
    HookLog("Replay: opened %s (%d frames, %zu checks, %zu rollbacks%s)\n", p.name, p.frames,
            p.file.checks.size(), p.file.rollbacks.size(), ModeName(mode));
    if (mode == ReplayMode::AsPlayed)
        HookLog("Replay: as played by player %d, with %zu of its rollbacks\n",
                (p.file.header.localSide & 1) + 1, p.events.size());
}
} // namespace

bool Replay_Open(int index, ReplayMode mode)
{
    const ReplayEntry* entry = Replay_LibraryEntry(index);
    if (!entry || g_play.playing || g_rec.game) return false;
    Playback& p = g_play;
    p = Playback{};
    if (!LoadFile(entry->name, &p.file) || p.file.inputs.empty()) {
        HookLog("Replay: %s could not be read\n", entry->name);
        return false;
    }
    OpenLoaded(entry->name, mode, 0, INT32_MAX);
    return true;
}

bool Replay_OpenPath(const char* path, ReplayMode mode, int32_t firstRollback,
                     int32_t lastRollback)
{
    if (!path || !path[0] || g_play.playing || g_rec.game) return false;
    Playback& p = g_play;
    p = Playback{};
    if (!LoadPath(path, &p.file) || p.file.inputs.empty()) {
        HookLog("Replay: %s could not be read\n", path);
        p = Playback{};
        return false;
    }
    const char* name = path;
    for (const char* at = path; *at; ++at)
        if (*at == '\\' || *at == '/') name = at + 1;
    OpenLoaded(name, mode, firstRollback, lastRollback);
    return true;
}

// ---------------------------------------------------------------------------
// Reproducing a desync: a replay from the command line and its state trace
// (doc/desync_repro.md, tools/desync_repro.py)
// ---------------------------------------------------------------------------
extern "C" size_t Controller_TraceState(char* out, size_t size);
extern void HookLogFlush();
extern void HookLogSetFile(const char* filename);

namespace {
struct CommandLineReplay {
    bool wanted = false; // not opened yet
    bool exit = false;
    char path[MAX_PATH] = {};
    char name[48] = {};
    ReplayMode mode = ReplayMode::AsPlayed;
    int32_t firstRollback = 0, lastRollback = INT32_MAX;
    int32_t dumpFrame = -1;
    int32_t endFrame = 0; // the replay is cut off here; 0: its own end
    bool catchUp = false; // watched, sought to its end at once
    FILE* trace = nullptr;
    bool closed = false;
};
CommandLineReplay g_commandLine;

// The value of `-option=value` or `-option="value"`. False without the option.
bool Option(const char* commandLine, const char* option, char* value, size_t size)
{
    const char* at = strstr(commandLine, option);
    if (!at) return false;
    at += strlen(option);
    const char end = *at == '"' ? *at++ : ' ';
    size_t length = 0;
    while (at[length] && at[length] != end && at[length] != '"' && length + 1 < size) ++length;
    memcpy(value, at, length);
    value[length] = '\0';
    return true;
}

void CloseTrace()
{
    CommandLineReplay& c = g_commandLine;
    if (!c.trace) return;
    fprintf(c.trace, "E frames=%d rollbacks_run=%d rollbacks_skipped=%d check_mismatch=%d\n",
            g_play.frames, g_play.tested, g_play.skipped, g_play.mismatch ? 1 : 0);
    fclose(c.trace);
    c.trace = nullptr;
}
} // namespace

void Replay_CommandLine(const char* commandLine)
{
    CommandLineReplay& c = g_commandLine;
    if (!commandLine || !Option(commandLine, "-replay=", c.path, sizeof(c.path)) || !c.path[0])
        return;
    c.wanted = true;
    c.exit = strstr(commandLine, "-replay-exit") != nullptr;
    extern bool g_replayNativeFrustum; // rollback_runtime.cpp
    g_replayNativeFrustum = strstr(commandLine, "-replay-native-frustum") != nullptr;
    char value[64] = {};
    const char* modeName = "asplayed";
    if (Option(commandLine, "-replay-mode=", value, sizeof(value))) {
        if (!strcmp(value, "clean")) {
            // As played by a peer that never guessed wrong: no rollbacks.
            c.lastRollback = -1;
            modeName = "clean";
        } else if (!strcmp(value, "test")) {
            c.mode = ReplayMode::RollbackTest;
            modeName = "test";
        } else if (!strcmp(value, "watch")) {
            c.mode = ReplayMode::Watch;
            modeName = "watch";
        } else if (!strcmp(value, "catchup")) {
            // As a spectator who joined late: a drawn frame, then eight
            // re-simulated from its snapshot, to the end.
            c.mode = ReplayMode::Watch;
            c.catchUp = true;
            modeName = "catchup";
        }
    }
    if (c.mode == ReplayMode::AsPlayed && c.lastRollback >= 0 &&
        Option(commandLine, "-replay-rollbacks=", value, sizeof(value))) {
        int first = 0, last = INT32_MAX;
        const int read = sscanf(value, "%d-%d", &first, &last);
        if (read >= 1) {
            c.firstRollback = std::max(0, first);
            c.lastRollback = read == 2 ? std::max(first, last) : first;
        }
    }
    if (!Option(commandLine, "-replay-name=", c.name, sizeof(c.name)) || !c.name[0])
        snprintf(c.name, sizeof(c.name), "%s", modeName);
    for (char& letter : c.name) // a part of a file name
        if (letter && !isalnum(static_cast<unsigned char>(letter)) && letter != '-' && letter != '_')
            letter = '_';
    // Its own log, so runs side by side do not write (or rotate) one file.
    char logName[80];
    snprintf(logName, sizeof(logName), "Timestone_replay_%s.log", c.name);
    HookLogSetFile(logName);
    if (Option(commandLine, "-replay-dump=", value, sizeof(value))) {
        c.dumpFrame = atoi(value);
#if ROLLBACK_SNAPDUMP_ENABLED
        if (c.dumpFrame >= 0) SnapDump_ForceCapture();
#endif
    }
    if (Option(commandLine, "-replay-end=", value, sizeof(value))) c.endFrame = atoi(value);
    HookLog("Replay: command line asks for %s (%s, rollbacks %d-%d, dump %d, end %d%s)\n", c.path,
            c.name, c.firstRollback, c.lastRollback, c.dumpFrame, c.endFrame,
            c.exit ? ", then exit" : "");
}

void Replay_CommandLineOpen()
{
    CommandLineReplay& c = g_commandLine;
    if (!c.wanted) return;
    c.wanted = false;
    if (!Replay_OpenPath(c.path, c.mode, c.firstRollback, c.lastRollback)) {
        if (c.exit) {
            HookLogFlush();
            TerminateProcess(GetCurrentProcess(), 3);
        }
        return;
    }
    if (c.endFrame > 0) g_play.frames = std::min(g_play.frames, c.endFrame);
    if (c.catchUp) BeginSeek(g_play.frames - 1);
    char tracePath[MAX_PATH + 64];
    snprintf(tracePath, sizeof(tracePath), "%s.%s.trace", c.path, c.name);
    c.trace = fopen(tracePath, "wb");
    if (!c.trace) {
        HookLog("Replay: the trace %s could not be written\n", tracePath);
        return;
    }
    static char buffer[1 << 20];
    setvbuf(c.trace, buffer, _IOFBF, sizeof(buffer));
    const ReplayFileHeader& header = g_play.file.header;
    fprintf(c.trace,
            "H name=%s build=%s replay_build=%s frames=%d desync=%d side=%d rollbacks=%zu "
            "first=%d last=%d mode=%d\n",
            c.name, UMVC3HOOK_VERSION, header.build, g_play.frames, header.desyncFrame,
            header.localSide & 1, g_play.events.size(), c.firstRollback, c.lastRollback,
            static_cast<int>(c.mode));
    HookLog("Replay: tracing every frame to %s\n", tracePath);
}

static LARGE_INTEGER g_traceRollbackStart = {};

void Replay_TraceRollback(int32_t start, int32_t live)
{
    if (!g_commandLine.trace) return;
    fprintf(g_commandLine.trace, "R %d %d\n", start, live);
    QueryPerformanceCounter(&g_traceRollbackStart);
}

// "T <microseconds>": the restore and the replayed frames of the rollback
// just traced, as Rollback_ReSimulate took them.
void Replay_TraceRollbackDone()
{
    if (!g_commandLine.trace) return;
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    fprintf(g_commandLine.trace, "T %lld\n",
            (long long)((now.QuadPart - g_traceRollbackStart.QuadPart) * 1000000 / frequency.QuadPart));
}

void Replay_TraceFrame(int32_t frame, bool resimulated)
{
    CommandLineReplay& c = g_commandLine;
    if (!c.trace || !g_play.playing) return;
    static char line[16384];
    uint32_t parts[4];
    const uint32_t checksum = Controller_ChecksumNow(parts);
    int used = snprintf(line, sizeof(line), "F %d %c cs=%08X p=%08X,%08X,%08X,%08X", frame,
                        resimulated ? 'R' : 'L', checksum, parts[0], parts[1], parts[2], parts[3]);
    used += static_cast<int>(Controller_TraceState(line + used, sizeof(line) - used - 2));
    line[used++] = '\n';
    fwrite(line, 1, static_cast<size_t>(used), c.trace);
    if (frame % 60 == 0) fflush(c.trace);
#if ROLLBACK_SNAPDUMP_ENABLED
    if (!resimulated && frame == c.dumpFrame) {
        char relative[200];
        snprintf(relative, sizeof(relative), "repro/%.100s.%s.f%d.usdp", g_play.name, c.name, frame);
        HookLog("Replay: snapdump at frame %d: %s\n", frame,
                SnapDump_WriteHistory(frame, relative) ? relative : "failed");
    }
#endif
}

void Replay_CommandLineTick()
{
    CommandLineReplay& c = g_commandLine;
    if (c.trace && !g_play.playing && !g_play.launchPending) CloseTrace(); // backed out of
    if (c.closed || !g_play.playing || !g_play.ended || (!c.trace && !c.exit)) return;
    c.closed = true;
    CloseTrace();
    HookLog("Replay: %s played to its end (%d rollbacks run)\n", g_play.name, g_play.tested);
    if (!c.exit) return;
    // Nothing of the session is worth a shutdown that may hang.
    HookLogFlush();
    TerminateProcess(GetCurrentProcess(), 0);
}


// ---------------------------------------------------------------------------
// The progress bar (overlay thread: reads g_status only)
// ---------------------------------------------------------------------------
void Replay_DrawOverlay()
{
    if (!g_status.playing.load(std::memory_order_relaxed)) return;
    const ImGuiIO& io = ImGui::GetIO();
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    ImFont* font = ImGui::GetFont();
    const float width = io.DisplaySize.x, height = io.DisplaySize.y;
    const float unit = height / 720.0f; // sizes are for a 720-line picture
    const ImU32 white = IM_COL32(255, 255, 255, 235), dim = IM_COL32(200, 206, 216, 200),
                gold = IM_COL32(255, 214, 58, 255), red = IM_COL32(255, 90, 76, 255),
                shade = IM_COL32(0, 0, 0, 150);
    const auto text = [&](const char* line, float x, float y, float size, ImU32 color, int align) {
        const ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, line);
        const float left = align == 0 ? x : align == 1 ? x - extent.x * 0.5f : x - extent.x;
        draw->AddText(font, size, ImVec2(left + unit, y + unit), IM_COL32(0, 0, 0, 200), line);
        draw->AddText(font, size, ImVec2(left, y), color, line);
    };
    const int32_t frames = std::max(1, g_status.frames.load(std::memory_order_relaxed));
    const int32_t frame = std::max(0, g_status.frame.load(std::memory_order_relaxed));
    const int takeTeam = g_status.takeTeam.load(std::memory_order_relaxed);
    char line[160];
    if (takeTeam >= 0) {
        // The pad is the player's: nothing but a reminder of the way back.
        snprintf(line, sizeof(line), "TAKEOVER  -  PLAYER %d      START: retry / back to the replay",
                 takeTeam + 1);
        text(line, width * 0.5f, 8.0f * unit, 15.0f * unit, gold, 1);
        return;
    }

    const float left = width * 0.14f, right = width * 0.86f, y = height * 0.925f;
    const float thick = 5.0f * unit;
    draw->AddRectFilled(ImVec2(left - 62.0f * unit, y - 24.0f * unit),
                        ImVec2(right + 62.0f * unit, y + 24.0f * unit), shade, 6.0f * unit);
    draw->AddRectFilled(ImVec2(left, y - thick * 0.5f), ImVec2(right, y + thick * 0.5f),
                        IM_COL32(255, 255, 255, 70), thick * 0.5f);
    const auto at = [&](int32_t f) {
        return left + (right - left) * std::clamp(f / static_cast<float>(frames), 0.0f, 1.0f);
    };
    const float here = at(frame);
    draw->AddRectFilled(ImVec2(left, y - thick * 0.5f), ImVec2(here, y + thick * 0.5f), white,
                        thick * 0.5f);
    const auto mark = [&](int32_t f, ImU32 color) {
        if (f < 0) return;
        const float x = at(f);
        draw->AddRectFilled(ImVec2(x - unit, y - 9.0f * unit), ImVec2(x + unit, y + 9.0f * unit),
                            color);
    };
    mark(g_status.desyncFrame.load(std::memory_order_relaxed), red);
    mark(g_status.crashFrame.load(std::memory_order_relaxed), gold);
    draw->AddCircleFilled(ImVec2(here, y), 6.0f * unit, white);

    const auto clock = [](char* out, size_t size, int32_t f) {
        snprintf(out, size, "%d:%02d", f / 3600, f / 60 % 60);
    };
    char time[16];
    clock(time, sizeof(time), frame);
    text(time, left - 12.0f * unit, y - 8.0f * unit, 16.0f * unit, white, 2);
    clock(time, sizeof(time), frames);
    text(time, right + 12.0f * unit, y - 8.0f * unit, 16.0f * unit, white, 0);

    const int speed = g_status.speed.load(std::memory_order_relaxed);
    const bool paused = g_status.paused.load(std::memory_order_relaxed);
    const char* state = g_status.seeking.load(std::memory_order_relaxed) ? "SEEKING"
                      : g_status.ended.load(std::memory_order_relaxed) ? "END OF REPLAY"
                      : paused ? "PAUSED" : nullptr;
    char speedText[8];
    snprintf(speedText, sizeof(speedText), "%dx", speed);
    if (!state && speed > 1) state = speedText;
    if (state) text(state, width * 0.5f, y - 22.0f * unit, 15.0f * unit, gold, 1);
    if (g_status.test.load(std::memory_order_relaxed)) {
        const int failed = g_status.failed.load(std::memory_order_relaxed);
        snprintf(line, sizeof(line), "ROLLBACK TEST   %d / %d run   %d failed",
                 g_status.tested.load(std::memory_order_relaxed),
                 g_status.events.load(std::memory_order_relaxed), failed);
        text(line, width * 0.5f, y - 44.0f * unit, 15.0f * unit, failed ? red : white, 1);
    } else if (g_status.mismatch.load(std::memory_order_relaxed)) {
        text("DOES NOT MATCH THE MATCH AS PLAYED", width * 0.5f, y - 44.0f * unit, 15.0f * unit,
             red, 1);
    }
    text(paused ? "A: play    LEFT / RIGHT: one frame    START: menu"
                : "A: pause    LEFT / RIGHT: 5 seconds    RB: speed    LB: 1x    START: menu",
         width * 0.5f, y + 8.0f * unit, 12.0f * unit, dim, 1);
}
