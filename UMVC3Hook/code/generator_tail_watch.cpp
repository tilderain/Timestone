#include "../pch.h"

#include "generator_tail_watch.h"
#include "gameplay_hooks.h"
#include "mk10utils.h"
#include "rollback.h"

#include <atomic>
#include <cstdarg>
#include <cstring>

extern void HookLog(const char* fmt, ...);

// ============================================================================
// ============================================================================
//
//   TEMPORARY DIAGNOSTIC (added 2026-12-14).
//
//   REMOVE THIS FILE, generator_tail_watch.h AND THEIR TWO CALLERS
//   (rollback_runtime.cpp, exception.cpp) ONCE THIS CRASH SIGNATURE IS
//   GONE FROM THE REPORTS:
//
//       fault at umvc3.exe+0x8361D0 (cParticleGenerator::moveCullingDir,
//       reading through generator+218), or at umvc3.exe+0x4CB374 from
//       cParticleGenerator's destructor (freeing generator+210),
//       with generator+210 holding the generator's colour pair and
//       generator+218 holding 1, 0xFFFFFFFF or another small number.
//
//   It is not a fix and guards nothing. It hooks two functions that run for
//   every particle generator on every tick, so it has no business staying in
//   once it has answered.
//
// ============================================================================
// ============================================================================
//
// What is known (four reports, 0.6.100 and 0.6.101): the last words of a
// generator (+204 to +21B) are written over with a small record. The game
// keeps two pointers there, +210 (mpExtendedBuff) and +218 (the culling
// record), both null or pointing at a block. In every report the generator's
// counters read one particle emitted on one emitting tick, so it faults on
// the tick of its first emission. The check at snapshot capture
// (GeneratorTailIsSound, rollback_unit.cpp) saw the tail sound one or two
// ticks before.
//
// What this answers:
//   1. Is the tail already bad when the generator's own move begins? Tested
//      on entry and kept for the crash report, which then says which side of
//      the generator's move the write is on. Tested again as the generator
//      opens its first particle and when the move returns.
//   2. Which effect it is: its resource file and the generator's place in it,
//      on every line, so that the effect can be played locally and the writer
//      found there with a debugger.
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
char g_notes[kNotes][640];
std::atomic<uint32_t> g_noteCount{0};

// Which effect and which of its generators: "effect=0x.. file=<path>
// generator 3 of 8 vtable=0x..". Only for a line that is being written; every
// read is checked, because this also runs on a generator already written over.
void Describe(char* out, size_t size, const void* generator)
{
    const uintptr_t vtable = Readable(generator, 0x240) ? Field<uintptr_t>(generator, 0) : 0;
    void* effect = vtable ? Field<void*>(generator, 0x10) : nullptr; // cParticleManager::mpOwner.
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
}

// At most 32 lines over the session.
void NoteBadTail(const char* when, const void* generator, MoveState& move)
{
    if (move.reported) return;
    move.reported = true;
    static std::atomic<uint32_t> written{0};
    if (written.fetch_add(1, std::memory_order_relaxed) >= 32) return;
    char which[200];
    Describe(which, sizeof(which), generator);
    char line[640];
    std::snprintf(line, sizeof(line),
         "tail is not two pointers %s: generator=0x%llX %s +204=0x%X +208=0x%X +210=0x%llX +218=0x%llX "
         "(on entry 0x%llX 0x%llX) particles=%u ticks=%u resim=%d frame=%d",
         when, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(generator)), which,
         Field<uint32_t>(generator, 0x204), Field<uint32_t>(generator, 0x208),
         static_cast<unsigned long long>(Field<uintptr_t>(generator, 0x210)),
         static_cast<unsigned long long>(Field<uintptr_t>(generator, 0x218)),
         static_cast<unsigned long long>(move.at210), static_cast<unsigned long long>(move.at218),
         Field<uint32_t>(generator, 0x1F4), Field<uint32_t>(generator, 0x1F8),
         g_isResimulating ? 1 : 0, g_resimulateCurrentFrame);
    const uint32_t index = g_noteCount.fetch_add(1, std::memory_order_relaxed);
    std::memcpy(g_notes[index % kNotes], line, sizeof(line));
    HookLog("GeneratorTail: %s\n", line);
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
    if (!move.sound) NoteBadTail("ON ENTRY to the generator's move", generator, move);
    const bool result = g_originalMove(generator);
    if (!TailIsSound(generator))
        NoteBadTail("when the generator's move RETURNS, having been sound on entry", generator, move);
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
        NoteBadTail("as the generator opens its FIRST PARTICLE, having been sound on entry to its move",
                    generator, state->move);
    return particle;
}

} // namespace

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
    for (uint32_t i = count > kNotes ? count - kNotes : 0; i < count; ++i)
        std::fprintf(file, "  generator tail note %u: %.639s\n", i + 1, g_notes[i % kNotes]);
}

void GeneratorTailWatch_Install()
{
    const bool move = GameplayHooks_Create((LPVOID)_addr(FN_GENERATOR_MOVE), (LPVOID)&hkGeneratorMove,
                                           (LPVOID*)&g_originalMove) == MH_OK &&
        GameplayHooks_QueueEnable((LPVOID)_addr(FN_GENERATOR_MOVE)) == MH_OK;
    const bool open = GameplayHooks_Create((LPVOID)_addr(FN_GENERATOR_OPEN_PARTICLE),
                                           (LPVOID)&hkGeneratorOpenParticle,
                                           (LPVOID*)&g_originalOpenParticle) == MH_OK &&
        GameplayHooks_QueueEnable((LPVOID)_addr(FN_GENERATOR_OPEN_PARTICLE)) == MH_OK;
    if (!(move && open))
        HookLog("GeneratorTail: FAILED to install (move %s, first particle %s)\n",
                move ? "hooked" : "failed", open ? "hooked" : "failed");
}
