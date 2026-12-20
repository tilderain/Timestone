#include "../pch.h"

#include "generator_tail_watch.h"
#include "gameplay_hooks.h"
#include "mk10utils.h"
#include "rollback.h"
#include "rollback_unit.h"
#include "rollback_memory.h"

#include <atomic>
#include <cstdarg>
#include <cstring>

extern void HookLog(const char* fmt, ...);

// ============================================================================
// ============================================================================
//
//   TEMPORARY DIAGNOSTIC (added 2026-12-14, extended 2026-12-17).
//
//   REMOVE THIS FILE, generator_tail_watch.h AND THEIR CALLERS ONCE THIS
//   CRASH SIGNATURE IS GONE FROM THE REPORTS:
//
//       fault at umvc3.exe+0x8361D0 (cParticleGenerator::moveCullingDir,
//       reading through generator+218), or at umvc3.exe+0x4CB374 from
//       cParticleGenerator's destructor (freeing generator+210), or the
//       stop "generator tail is not a pointer in the live object at capture",
//       with generator+210 holding the generator's colour pair and
//       generator+218 holding 1, 0xFFFFFFFF or another small number.
//
//   The callers, every one marked TEMPORARY: rollback_runtime.cpp (install),
//   exception.cpp (crash report), rollback_rng.cpp (around the effect's
//   update, in the hook that is already there), rollback_unit.cpp (the note
//   at capture and RollbackUnit_CheckGeneratorTails), rollback_hooks.cpp,
//   rollback_resim.cpp and rollback_snapshot.cpp (the points in the frame:
//   around the snapshot save, around the units' move, after their after-move,
//   after a replayed tick, at the end of the frame), rollback_sound.cpp (after
//   each move line and after-move line, in its sUnit line hooks), and LagMetric
//   GeneratorTailCheck (lag_diagnostics.h/.cpp).
//
//   It is not a fix and guards nothing. It hooks functions that run for every
//   particle generator and every effect on every tick, so it has no business
//   staying in once it has answered.
//
// ============================================================================
// ============================================================================
//
// What is known (seven reports, 0.6.100 to 0.6.104): the last words of a
// generator (+204 to +21B) are written over with a small record that carries
// the generator's own colour. The game keeps two pointers there, +210
// (mpExtendedBuff) and +218 (the culling record), both null or pointing at a
// block. Every generator class has had it (plain, Polygon, Billboard, Line,
// Polyline), on AMD and Intel processors.
//
// Answered on 2026-12-17: the write is NOT inside the generator's own move.
// Two reports came from builds with the checks on that move (0.6.103, the
// destructor fault; 0.6.104, the stop at capture) and neither had a line from
// them: sound on entry, sound at its first particle, sound on return, bad
// later in the same tick or the next.
//
// What this now brackets, from the inside out:
//   1. the generator's move (cParticleGenerator::move): on entry, at its
//      first particle, on return;
//   2. its effect's update (uEffect::moveAfter): on entry and on return. Bad
//      on return with nothing from 1 leaves the rest of that function: the
//      joints, updateConst (a tick with no time step), the +98 update;
//   3. the frame: after the units' after-move (where effects update), at the
//      end of the game's frame (after the draw), after each replayed tick,
//      and at snapshot capture (the first thing of the next frame).
// The first line written says between which two of these the write fell.
// Every line names the effect's resource file and the generator's place in
// it, so that the effect can be played locally and the writer found there
// with a debugger.
//
// It only reads. A watch on the field with the processor's data breakpoints
// was tried here on 2026-12-14 and taken out the same day: setting them is a
// system call, a game opens about three first particles a frame, and under
// Wine 11 that came to 0.15 ms a frame with one call of 6 ms. Do not put it
// back in a build that players run.

namespace {

using MoveFn = bool(__fastcall*)(void*);
using OpenParticleFn = void*(__fastcall*)(void*, uint32_t);

constexpr uintptr_t FN_GENERATOR_MOVE = 0x140834F30;
constexpr uintptr_t FN_GENERATOR_OPEN_PARTICLE = 0x14083F430;

MoveFn g_originalMove = nullptr;
OpenParticleFn g_originalOpenParticle = nullptr;

template <typename T>
T Field(const void* object, size_t offset)
{
    T value;
    std::memcpy(&value, static_cast<const uint8_t*>(object) + offset, sizeof(value));
    return value;
}

// For memory that may not be what it was taken for.
bool Readable(const void* address, size_t size)
{
    MEMORY_BASIC_INFORMATION memory = {};
    if (!address || !VirtualQuery(address, &memory, sizeof(memory))) return false;
    if (memory.State != MEM_COMMIT || (memory.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
    const uintptr_t end = reinterpret_cast<uintptr_t>(memory.BaseAddress) + memory.RegionSize;
    return reinterpret_cast<uintptr_t>(address) + size <= end;
}

// Null or an aligned address in user space: both fields hold the result of an
// allocation or nothing. Stricter than the capture check, which lets
// 0xFFFFFFFF through; nothing here stops the game on the answer.
bool LooksLikePointer(uintptr_t value)
{
    return !value || (value >= 0x10000 && !(value >> 47) && !(value & 7));
}

bool TailIsSound(const void* generator)
{
    return LooksLikePointer(Field<uintptr_t>(generator, 0x210)) &&
        LooksLikePointer(Field<uintptr_t>(generator, 0x218));
}

// A node of an effect's list that is a cParticleGenerator: its class moves
// with cParticleGenerator::move (vtable +88; the hook changes the function,
// not the table). The list also holds managers of other, smaller classes.
bool IsGenerator(const void* node)
{
    const uintptr_t vtable = Field<uintptr_t>(node, 0);
    const uintptr_t image = static_cast<uintptr_t>(_addr(0x140000000));
    if (vtable < image || vtable >= image + 0xF06000 || (vtable & 7)) return false;
    return Field<uintptr_t>(reinterpret_cast<const void*>(vtable), 0x88) ==
        static_cast<uintptr_t>(_addr(FN_GENERATOR_MOVE));
}

// The first generator of a live effect whose tail is not two pointers.
const void* FirstBadGenerator(const void* effect)
{
    const void* node = Field<void*>(effect, 0x218);
    const uint16_t count = Field<uint16_t>(effect, 0x204);
    for (uint16_t i = 0; node && i < count && i < 64; ++i, node = Field<void*>(node, 0x18))
        if (IsGenerator(node) && !TailIsSound(node)) return node;
    return nullptr;
}

struct MoveState {
    void* generator = nullptr;
    uintptr_t at210 = 0, at218 = 0;
    uint32_t particles = 0, ticks = 0; // +1F4 and +1F8 on entry.
    bool sound = true;
    bool reported = false; // One line for a move, from the first place it shows.
};

// Effects move on the main thread and on the game's job threads.
struct ThreadState {
    std::atomic<DWORD> thread{0};
    MoveState move;
};

ThreadState g_threads[32];

ThreadState* StateForThisThread(bool create)
{
    const DWORD thread = GetCurrentThreadId();
    for (auto& state : g_threads) {
        DWORD owner = state.thread.load(std::memory_order_relaxed);
        if (owner == thread) return &state;
        if (owner) continue;
        if (!create) return nullptr; // Slots are claimed in order and never released.
        if (state.thread.compare_exchange_strong(owner, thread)) return &state;
        if (owner == thread) return &state;
    }
    return nullptr;
}

// Lines kept for the crash report, whatever else the log has scrolled past.
constexpr size_t kNotes = 16;
constexpr size_t kNoteSize = 1100;
char g_notes[kNotes][kNoteSize];
const void* g_noteGenerators[kNotes]; // The generator of each line, for the report.
std::atomic<uint32_t> g_noteCount{0};

// Which effect and which of its generators: "effect=0x.. file=<path>
// generator 3 of 8 vtable=0x..", and the effect itself when it can be read.
// Only for a line that is being written; every read is checked, because this
// also runs on a generator already written over.
const void* Describe(char* out, size_t size, const void* generator)
{
    const uintptr_t vtable = Readable(generator, 0x240) ? Field<uintptr_t>(generator, 0) : 0;
    const void* effect = vtable ? Field<void*>(generator, 0x10) : nullptr; // cParticleManager::mpOwner.
    char path[65] = "?";
    int index = -1, count = -1;
    if (Readable(effect, 0x230)) {
        void* resource = Field<void*>(effect, 0x108); // rEffectList; cResource::mPath at +0C.
        if (Readable(resource, 0x50)) {
            std::memcpy(path, static_cast<const char*>(resource) + 0x0C, 64);
            path[64] = 0;
            for (char& c : path) if (c && (c < 0x20 || c > 0x7E)) c = '?';
        }
        count = Field<uint16_t>(effect, 0x204);
        void* node = Field<void*>(effect, 0x218);
        for (int i = 0; i < 64 && Readable(node, 0x20); ++i, node = Field<void*>(node, 0x18))
            if (node == generator) { index = i; break; }
    } else {
        effect = nullptr;
    }
    std::snprintf(out, size, "effect=0x%llX file=%s generator %d of %d vtable=0x%llX",
                  static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(effect)), path, index, count,
                  static_cast<unsigned long long>(vtable));
    return effect;
}

// At most 32 lines over the session; from the looks, one for a generator
// (its own move and the capture stop excepted): a generator found bad stays
// bad at every look until the game stops on it.
// `onEntry` is the two words as the generator's own move found them, if this
// comes from inside that move.
// A line of text for the log and the crash report, with the generator it is
// about (null: none).
void Keep(const char* line, const void* generator)
{
    const uint32_t index = g_noteCount.fetch_add(1, std::memory_order_relaxed);
    std::snprintf(g_notes[index % kNotes], kNoteSize, "%s", line);
    g_noteGenerators[index % kNotes] = generator;
    HookLog("GeneratorTail: %s\n", line);
}

// Whether a line was already written for this generator (the last kNotes).
bool AlreadyNoted(const void* generator)
{
    for (const void* noted : g_noteGenerators)
        if (noted == generator) return true;
    return false;
}

bool Note(const char* when, const void* generator, const MoveState* onEntry, bool always = false)
{
    static std::atomic<const void*> lastGenerator{nullptr};
    static std::atomic<const char*> lastWhen{nullptr};
    if (lastGenerator.load(std::memory_order_relaxed) == generator &&
        lastWhen.load(std::memory_order_relaxed) == when) return false;
    lastGenerator.store(generator, std::memory_order_relaxed);
    lastWhen.store(when, std::memory_order_relaxed);
    // One line for a generator from the looks between updates: the first
    // place it shows is the answer, and the crash report keeps only the last
    // kNotes lines. Its own move (onEntry) still writes.
    if (!onEntry && !always && AlreadyNoted(generator)) return false;
    static std::atomic<uint32_t> written{0};
    if (written.fetch_add(1, std::memory_order_relaxed) >= 32) return false;
    char which[200];
    const void* effect = Describe(which, sizeof(which), generator);
    if (!Readable(generator, 0x240)) return false;
    char entry[80] = "";
    if (onEntry)
        std::snprintf(entry, sizeof(entry), " (on entry to its move 0x%llX 0x%llX)",
                      static_cast<unsigned long long>(onEntry->at210),
                      static_cast<unsigned long long>(onEntry->at218));
    // The effect's clock: its age in steps, this tick's steps (0 is a tick
    // that only runs updateConst) and its time rate.
    char clock[96] = "";
    if (effect)
        std::snprintf(clock, sizeof(clock), " effect timer=%u steps=%u rate=%.3f/%.3f flags=0x%X",
                      Field<uint32_t>(effect, 0x124), Field<uint16_t>(effect, 0x128),
                      static_cast<double>(Field<float>(effect, 0x118)),
                      static_cast<double>(Field<float>(effect, 0x11C)), Field<uint32_t>(effect, 0x10));
    char line[kNoteSize];
    int length = std::snprintf(line, sizeof(line),
         "tail is not two pointers %s: generator=0x%llX %s%s particles=%u ticks=%u status=0x%X%s "
         "resim=%d last replayed frame=%d thread=%lu; +1C0..+23F:",
         when, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(generator)), which, entry,
         Field<uint32_t>(generator, 0x1F4), Field<uint32_t>(generator, 0x1F8), Field<uint32_t>(generator, 0x20),
         clock, g_isResimulating ? 1 : 0, g_resimulateCurrentFrame, GetCurrentThreadId());
    for (size_t offset = 0x1C0; offset < 0x240 && length > 0 && size_t(length) + 20 < sizeof(line); offset += 8)
        length += std::snprintf(line + length, sizeof(line) - size_t(length), " %016llX",
                                static_cast<unsigned long long>(Field<uint64_t>(generator, offset)));
    Keep(line, generator);
    return true;
}

void NoteInMove(const char* when, const void* generator, MoveState& move)
{
    if (move.reported) return;
    move.reported = true;
    Note(when, generator, &move);
}

bool __fastcall hkGeneratorMove(void* generator)
{
    ThreadState* state = StateForThisThread(true);
    if (!state) return g_originalMove(generator);
    const MoveState outer = state->move; // A generator's move can reach another's.
    MoveState& move = state->move;
    move.generator = generator;
    move.at210 = Field<uintptr_t>(generator, 0x210);
    move.at218 = Field<uintptr_t>(generator, 0x218);
    move.particles = Field<uint32_t>(generator, 0x1F4);
    move.ticks = Field<uint32_t>(generator, 0x1F8);
    move.sound = LooksLikePointer(move.at210) && LooksLikePointer(move.at218);
    move.reported = false;
    if (!move.sound) NoteInMove("ON ENTRY to the generator's move", generator, move);
    const bool result = g_originalMove(generator);
    if (!TailIsSound(generator))
        NoteInMove("when the generator's move RETURNS, having been sound on entry", generator, move);
    state->move = outer;
    return result;
}

// Splits the generator's move in two: before its first particle is set up,
// and from there on.
void* __fastcall hkGeneratorOpenParticle(void* generator, uint32_t setNo)
{
    void* particle = g_originalOpenParticle(generator, setNo);
    if (!particle || Field<uint32_t>(generator, 0x1F4) || TailIsSound(generator)) return particle;
    ThreadState* state = StateForThisThread(false);
    if (state && state->move.generator == generator)
        NoteInMove("as the generator opens its FIRST PARTICLE, having been sound on entry to its move",
                   generator, state->move);
    return particle;
}

} // namespace

// uEffect::moveAfter, every effect's update of a tick: the joints, each
// generator's move (or updateConst when the tick has no time step for the
// effect), then each generator's +98 update. The effect is not freed inside
// its own update; a graph released there leaves +218 null.
bool GeneratorTailWatch_BeforeEffectUpdate(const void* effect)
{
    const void* bad = effect ? FirstBadGenerator(effect) : nullptr;
    if (bad) Note("ON ENTRY to its effect's update (uEffect::moveAfter)", bad, nullptr);
    return bad != nullptr;
}

void GeneratorTailWatch_AfterEffectUpdate(const void* effect, bool badBefore)
{
    // Only this effect's own generators: other effects may be updating on
    // job threads at this moment, and their lists are not to be walked then.
    if (badBefore || !effect) return;
    if (const void* bad = FirstBadGenerator(effect))
        Note("when its effect's update (uEffect::moveAfter) RETURNS, having been sound on entry", bad, nullptr);
}

// A look that could not be taken (the unit lock was held): the first place a
// bad tail shows is then not certain to be the first place it was bad.
std::atomic<uint32_t> g_skippedLooks{0};
void GeneratorTailWatch_LookSkipped() { g_skippedLooks.fetch_add(1, std::memory_order_relaxed); }

void GeneratorTailWatch_CheckEffect(const char* where, const void* effect)
{
    const uintptr_t vtable = Field<uintptr_t>(effect, 0);
    const uintptr_t image = static_cast<uintptr_t>(_addr(0x140000000));
    if (vtable < image || vtable >= image + 0xF06000) return;
    const void* bad = FirstBadGenerator(effect);
    if (bad) Note(where, bad, nullptr);
}

void GeneratorTailWatch_AfterLine(bool afterMove, uint64_t sUnit, uint32_t line)
{
    if (g_isResimulating || line >= 64) return;
    // sUnit::mMoveLine[line]: first unit at +50 + 30*line, next unit at +18.
    const uint64_t first = Field<uint64_t>(reinterpret_cast<const void*>(sUnit), 0x50 + 0x30 * line);
    if (!first) return; // Nothing ran.
    static char where[2][64][72];
    char* text = where[afterMove][line];
    if (!text[0])
        std::snprintf(text, sizeof(where[0][0]), "after %s line %u of the drawn tick (its units are on the next line)",
                      afterMove ? "the units' AFTER-MOVE," : "the units' MOVE,", line);
    const uint32_t before = g_noteCount.load(std::memory_order_relaxed);
    RollbackUnit_CheckGeneratorTails(text);
    if (g_noteCount.load(std::memory_order_relaxed) == before) return;
    char units[kNoteSize];
    int length = std::snprintf(units, sizeof(units), "  units in that line now:");
    int listed = 0;
    for (uint64_t unit = first; unit && listed < 40 && length > 0 && size_t(length) + 48 < sizeof(units);
         unit = Field<uint64_t>(reinterpret_cast<const void*>(unit), 0x18), ++listed) {
        const uint64_t dti = GetObjectDti(unit);
        const char* name = dti ? Field<const char*>(reinterpret_cast<const void*>(dti), 8) : nullptr;
        length += std::snprintf(units + length, sizeof(units) - size_t(length), " %.32s@%llX",
                                name ? name : "?", static_cast<unsigned long long>(unit));
    }
    Keep(units, nullptr);
}

void GeneratorTailWatch_NoteGenerator(const char* where, const void* generator)
{
    Note(where, generator, nullptr, true); // The capture stop: the last word.
}

void GeneratorTailWatch_WriteReport(FILE* file)
{
    const ThreadState* state = StateForThisThread(false);
    if (state && state->move.generator) {
        const MoveState& move = state->move;
        char which[200];
        Describe(which, sizeof(which), move.generator);
        std::fprintf(file,
            "generator tail check (temporary): this thread is inside the move of generator=0x%llX %s; on entry "
            "+210=0x%llX +218=0x%llX (%s), particles=%u ticks=%u\n",
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(move.generator)), which,
            static_cast<unsigned long long>(move.at210), static_cast<unsigned long long>(move.at218),
            move.sound ? "two pointers: sound" : "NOT two pointers: bad before this move began",
            move.particles, move.ticks);
    } else {
        std::fprintf(file, "generator tail check (temporary): this thread is in no generator's move\n");
    }
    const uint32_t count = g_noteCount.load();
    std::fprintf(file, "  generator tail looks skipped this session (unit lock held): %u\n", g_skippedLooks.load());
    const void* described = nullptr;
    for (uint32_t i = count > kNotes ? count - kNotes : 0; i < count; ++i) {
        std::fprintf(file, "  generator tail note %u: %.1099s\n", i + 1, g_notes[i % kNotes]);
        // What the snapshot code holds for the bad words' own addresses: a
        // saved span that covers them is a place a restore writes to. Then
        // for the generator, its effect, and what +210 now points at.
        const void* generator = g_noteGenerators[i % kNotes];
        if (!generator || generator == described || !Readable(generator, 0x240)) continue;
        described = generator;
        const uintptr_t base = reinterpret_cast<uintptr_t>(generator);
        RollbackUnit_DescribeAddress(file, "bad generator +204", base + 0x204);
        RollbackUnit_DescribeAddress(file, "bad generator +210", base + 0x210);
        RollbackUnit_DescribeAddress(file, "bad generator +218", base + 0x218);
        RollbackUnit_DescribeAddress(file, "bad generator", base);
        RollbackUnit_DescribeAddress(file, "bad generator's effect", Field<uintptr_t>(generator, 0x10));
        RollbackUnit_DescribeAddress(file, "value now at +210", Field<uintptr_t>(generator, 0x210));
        std::fprintf(file, "  (no line above for an address: no unit, graph generation or snapshot span holds it)\n");
    }
}

void GeneratorTailWatch_Install()
{
    const auto hook = [](uintptr_t address, void* detour, void* original) {
        return GameplayHooks_Create((LPVOID)_addr(address), (LPVOID)detour, (LPVOID*)original) == MH_OK &&
            GameplayHooks_QueueEnable((LPVOID)_addr(address)) == MH_OK;
    };
    const bool move = hook(FN_GENERATOR_MOVE, (void*)&hkGeneratorMove, (void*)&g_originalMove);
    const bool open = hook(FN_GENERATOR_OPEN_PARTICLE, (void*)&hkGeneratorOpenParticle, (void*)&g_originalOpenParticle);
    if (!(move && open))
        HookLog("GeneratorTail: FAILED to install (move %s, first particle %s)\n",
                move ? "hooked" : "failed", open ? "hooked" : "failed");
}
