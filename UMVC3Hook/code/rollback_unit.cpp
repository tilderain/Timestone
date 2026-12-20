#include "../pch.h"
#include "rollback_unit.h"
#include "gameplay_hooks.h"
#include "mk10utils.h"
#include "rollback.h"
#include "rollback_memory.h"
#include "rollback_sound.h"
#include "rollback_character_restore.h"
#include "rollback_diagnostics.h"
#include "lag_diagnostics.h"
#include "generator_tail_watch.h" // TEMPORARY: see that file.

#include <atomic>
#include <bit>
#include <immintrin.h>
#include <cstring>
#include <cstdlib>
#include <initializer_list>
#include <algorithm>
#include <vector>
#include <functional>
#include <array>
#include <utility>
#include <unordered_map>
#include <unordered_set>
#include <type_traits>

#if defined(_MSC_VER)
#include <intrin.h>
#define LIFE_CALLER() reinterpret_cast<uintptr_t>(_ReturnAddress())
#else
#define LIFE_CALLER() reinterpret_cast<uintptr_t>(__builtin_return_address(0))
#endif

extern void HookLog(const char* fmt, ...);
extern void HookLogTryWriteFatal(const char* text);

namespace {
constexpr size_t RegistrySize = 4096;
constexpr size_t ProbeLimit = 32;
constexpr size_t EventCapacity = ROLLBACK_UNIT_LOG_ENABLED ? 8192 : 1; // The ring exists only with the tracer.
constexpr uint64_t CaptureLimit = 65536;
constexpr uint64_t UnknownSampleLimit = 256;
// Bounds on retained storage, not on what a frame may contain: a multi-shot
// hyper puts well over a hundred effects on screen at once (35 Hyoran shards and
// their effects reached 127 live effects and 575 KB of graph payload).
constexpr size_t QuarantineLimit = 1024; // Detached effects held without an owned graph.
constexpr size_t PayloadCapacity = 16 * 1024 * 1024;
constexpr size_t SpanCapacity = 16384;
constexpr size_t GraphSpanLimit = 97; // Combined block, 32 nodes, and 64 auxiliaries.
constexpr size_t GenerationCapacity = 1024;
struct GeneratorLayout {
    uintptr_t vtable = 0;
    uint32_t size = 0;
    bool ordinary = false;
    bool generator = false; // Any cParticleGenerator class, child-unit ones included.
};
GeneratorLayout g_generatorLayouts[64];
size_t g_generatorLayoutCount = 0;
thread_local uintptr_t g_caller = 0;
// Tracer only: thread-local access is an emulated-TLS call in this toolchain.
struct CallerScope {
    uintptr_t previous = 0;
    explicit CallerScope([[maybe_unused]] uintptr_t caller) {
        if constexpr (ROLLBACK_UNIT_LOG_ENABLED) { previous = g_caller; g_caller = caller; }
    }
    ~CallerScope() { if constexpr (ROLLBACK_UNIT_LOG_ENABLED) g_caller = previous; }
};
enum class Kind : uint8_t { Shot, Effect, Unit };
enum class Occupancy : uint8_t { Empty, Live, Tombstone, Quarantined, Collecting };
using Deleting = void* (__fastcall*)(void*, uint32_t);
struct Identity {
    void* object = nullptr;
    uint64_t id = 0;
    uintptr_t birthVtable = 0;
    Kind kind = Kind::Shot;
    Occupancy occupancy = Occupancy::Empty;
    uint32_t snapshots = 0;
    uint32_t dependencies = 0;
    uint64_t revision = 0;
    int graph = -1;
    int resourceReference = -1;
    uint64_t restoreTag = 0;
    bool restoreOwned = false;
    Deleting deleting = nullptr;
    bool shotLinked = false, shotRegistrationReleased = false;
    bool futureShot = false;
    bool abandonedModel = false; // Driven model, or effect of a withdrawn shot, the restored frame does not contain.
    uint64_t dti = 0;
    uint32_t extent = 0;
};
static_assert(ROLLBACK_WINDOW > 0 && ROLLBACK_SLOTS <= 32);
struct GraphSpan {
    void* address = nullptr;
    uint32_t size = 0, offset = 0;
};
struct GraphGeneration {
    uint64_t id = 0, ownerId = 0;
    void* owner = nullptr;
    void* resource = nullptr;
    uint32_t snapshots = 0;
    bool attached = false, collecting = false;
    int reference = -1;
    size_t spanCount = 0;
};
GraphGeneration g_generations[GenerationCapacity];
// The span list and saved header of each generation, kept apart from the small
// record above. Free-slot searches, lease clears and owner lookups walk the
// records on every save and every effect birth; with 2.3 KB of payload inline
// each step was a cache miss.
struct GraphGenerationBody {
    GraphSpan spans[GraphSpanLimit];
    uint8_t root[0x2C0];
};
GraphGenerationBody g_generationBodies[GenerationCapacity];
GraphGenerationBody& Body(const GraphGeneration& graph) { return g_generationBodies[&graph - g_generations]; }
struct ResourceReference {
    void* resource = nullptr;
    uint64_t ownerId = 0;
    size_t generations = 0;
    bool onOwner = false;
};
ResourceReference g_resourceReferences[GenerationCapacity];
uint64_t g_nextGeneration = 0;
size_t g_generationHighWater = 0;
struct EffectState {
    void* object = nullptr;
    uint64_t id = 0, revision = 0;
    void* resource = nullptr;
    uint32_t category = 0;
    uint8_t control[0x10]{}; // cUnit +08..+17: rno, unitParam, packed flags, drawMode.
    float deltaTime = 0;
    uint64_t groups = 0;
    bool simulation = false;
    uint32_t spanBegin = 0, spanCount = 0;
    int graph = -1;
    uint64_t generation = 0;
    uint8_t root[0x2C0]{};
};
enum class ShotSpanKind : uint8_t { Other, Body, ModelJoints, ModelDepths };
struct ShotSpan {
    const char* name = nullptr; // Dump/diagnostic label only; lookups use kind.
    GraphSpan memory;
    uint64_t ownerSlot = 0, vtable = 0;
    uint16_t group = UINT16_MAX;
    uint32_t element = UINT32_MAX;
    ShotSpanKind kind = ShotSpanKind::Other;
};
ShotSpanKind ShotSpanKindOf(const char* name)
{
    if (!std::strcmp(name, "body")) return ShotSpanKind::Body;
    if (!std::strcmp(name, "model.joints")) return ShotSpanKind::ModelJoints;
    if (!std::strcmp(name, "model.depths")) return ShotSpanKind::ModelDepths;
    return ShotSpanKind::Other;
}
struct ShotState {
    uint64_t id = 0;
    // Omit: spans/payload are absent, not empty history. Generations are always set.
    std::vector<ShotSpan> spans;
    std::vector<uint8_t> payload;
    struct GenerationRef { size_t index; uint64_t id; };
    std::vector<GenerationRef> generations;
};
struct ShotListEntry {
    void* object = nullptr;
    uint64_t id = 0;
};
struct ShotPendingEntry {
    void* object = nullptr;
    uint64_t category = 0, id = 0;
};
struct ShotConstraintState {
    void* object = nullptr;
    uint64_t construction = 0;
    uint8_t image[0x90]{};
};
// uExAtkSpace (the hyper attack space) drives its four child effects through a
// small phase machine: mLocalStep, the child and owner pointers, and the
// uGameEffectModel lifecycle words before them. Its children and the characters
// it watches are rewound; without this state it waits forever for children that
// were restored to "not finishing", or is gone while they were resurrected.
constexpr size_t AttackSpaceStateOffset = 0x1CC0, AttackSpaceStateSize = 0x80;
// uKirigakureScreenEffect (Amaterasu's Veil of Mist) is the same kind of
// controller, owned by a character rather than sAction: its step +0x1D10 and
// child slots +0x1D00/+0x1D08 are the only thing that ever ends its two looping
// mist children (no 0x800, so they outlive their owner). Rewound like an attack
// space, over its whole tail; the object is 0x1D20 bytes.
constexpr uintptr_t KirigakureScreenVtable = 0x140A88350;
constexpr size_t KirigakureScreenStateSize = 0x1D20 - AttackSpaceStateOffset;
constexpr size_t NoActionSlot = ~size_t(0);
struct AttackSpaceState {
    void* object = nullptr;
    uint64_t id = 0;
    uintptr_t vtable = 0;
    size_t actionSlot = 0; // NoActionSlot: not referenced from sAction.
    size_t stateSize = AttackSpaceStateSize;
    uint8_t control[0x10]{}; // cUnit +08..+17, as for effects.
    float deltaTime = 0;
    uint64_t groups = 0;
    uint8_t state[AttackSpaceStateSize]{};
};
// A uGameEffectModel that a shot drives (Frank West's cart is a shot plus a
// separate cart model) is a full actor: its animation gates the shot's phases
// and it retires itself when that animation ends. It is rewound with its shot.
struct ModelSpan {
    size_t field = 0;    // Owning pointer field in the body; 0 for the body itself.
    void* address = nullptr;
    uint32_t size = 0, offset = 0;
};
struct ModelUnitState {
    void* object = nullptr;
    uint64_t id = 0;
    uintptr_t vtable = 0;
    uint32_t extent = 0;
    uint8_t control[0x10]{}; // cUnit +08..+17, as for effects.
    float deltaTime = 0;
    uint64_t groups = 0;
    std::vector<ModelSpan> spans;
    std::vector<uint8_t> payload;
};
} // namespace

// sGameEffect instance pointer; bits 15..29 of +0x1D48 hold the cleanup mode
// queued by sGameEffect::setKillOrderIfUnset (0x140130F50) and applied on the
// next frame by purgeIfPending (0x140130680).
constexpr uintptr_t EffectManagerGlobal = 0x140D46470;
constexpr size_t EffectKillOrderOffset = 0x1D48;
constexpr uint32_t EffectKillOrderMask = 0x3FFF8000;
// sGameEffect's tracked effects: a non-owning MtArray at +0x120 (length +8,
// buffer +0x18). An action script ends everything in it and empties it
// (anmchr level 3 command 0x10, killAndClearTrackedArray 0x140130D00), then
// puts the effect it spawns next in it (command 0x11, addToTrackedArray
// 0x140130510): how a hyper's screen effect is replaced by the next one.
constexpr size_t EffectTrackedArrayOffset = 0x120;
constexpr uintptr_t MtArrayAdd = 0x1407768E0;

struct RollbackUnitSnapshot {
    bool valid = false;
    uint64_t captureId = 0;
    int32_t frame = -1;
    std::vector<Identity> members;
    size_t count() const { return members.size(); }
    void* unitManager = nullptr;
    uint32_t thread = 0;
    uint64_t birthWatermark = 0;
    std::vector<void*> primary[64];
    std::vector<void*> groups[64];
    std::vector<EffectState> effects;
    size_t effectCount() const { return effects.size(); }
    std::vector<GraphSpan> spans;
    std::vector<uint8_t> payload;
    size_t spanCount() const { return spans.size(); }
    size_t payloadBytes() const { return payload.size(); }
    // Shot bodies/spans and constraint images. Omit leaves constraints incomplete.
    std::vector<ShotState> shots;
    // Shot records not in use this frame. Kept, never destroyed, so their
    // buffers survive a volley ending and the next one starting.
    std::vector<ShotState> spareShots;
    void* shotManager = nullptr;
    uint32_t shotCursor = 0;
    void* shotConfig = nullptr;
    uint32_t shotSlotFlags = 0;
    std::array<uint32_t, 256> shotOccupancy{};
    std::array<uint32_t, 3> shotControls{};
    // sGameEffect's queued kill order, the effect counterpart of shotControls[0].
    void* effectManager = nullptr;
    uint32_t effectKillOrder = 0;
    std::vector<void*> effectTracked;
    std::vector<ShotListEntry> shotLists[10];
    std::vector<ShotPendingEntry> shotPending;
    std::vector<ShotConstraintState> constraints;
    bool constraintsComplete = true;
    uint64_t constraintWatermark = 0;
    void* action = nullptr;
    std::vector<AttackSpaceState> attackSpaces;
    std::vector<ModelUnitState> models;
};

namespace {
using SnapshotManifest = RollbackUnitSnapshot;
// Effect buffers are sized ahead of need. Growing one inside a save cost about
// 1 ms the first time 60 effects appeared together (0.7 ms reallocating, 0.35 ms
// first-touch page faults in the benchmark), so storage starts at a floor that
// covers a multi-shot hyper, committed when the storage is created at match
// start, and follows the largest save this session has needed.
constexpr size_t EffectPayloadFloor = 1024 * 1024, EffectCountFloor = 256, EffectSpanFloor = 2048;
size_t g_effectPayloadNeed = EffectPayloadFloor, g_effectCountNeed = EffectCountFloor, g_effectSpanNeed = EffectSpanFloor;
// Every storage is committed up front. Normally that is the 16 rollback slots
// (about 45 MB). With snapdump writes on, each of the 255 history frames owns a
// storage, so the debug setting costs about 750 MB and its first 255 saves each
// pay for one storage's commit; captures taken with it on are then free of
// allocation spikes too.
void PrepareShotGenerationStorage();
// Parked shot records with their buffers already committed, so the first save
// that meets a volley in this storage does not allocate one per shot.
constexpr size_t SpareShotRecords = 32, SpareShotPayload = 48 * 1024;
void PreSizeShotStorage(RollbackUnitSnapshot& storage);
// The 64 category and 64 group lists start empty and were grown one unit at a
// time by the first saves (0.7 ms once, early in a match, in a lag capture).
constexpr size_t SchedulerListReserve = 128;
void PreSizeSchedulerLists(RollbackUnitSnapshot& storage)
{
    for (auto& entries : storage.primary) entries.reserve(SchedulerListReserve);
    for (auto& entries : storage.groups) entries.reserve(SchedulerListReserve);
}
void PreSizeEffectStorage(RollbackUnitSnapshot& storage, bool commit)
{
    if (storage.payload.capacity() < g_effectPayloadNeed) {
        storage.payload.clear();
        storage.payload.reserve(g_effectPayloadNeed + g_effectPayloadNeed / 4);
        if (commit) { storage.payload.resize(storage.payload.capacity()); storage.payload.clear(); }
    }
    if (storage.effects.capacity() < g_effectCountNeed) {
        storage.effects.clear();
        storage.effects.reserve(g_effectCountNeed + g_effectCountNeed / 4);
        if (commit) { storage.effects.resize(storage.effects.capacity()); storage.effects.clear(); }
    }
    if (storage.spans.capacity() < g_effectSpanNeed) {
        storage.spans.clear();
        storage.spans.reserve(g_effectSpanNeed + g_effectSpanNeed / 4);
    }
}
// Non-owning lease index only. Captured state belongs to the snapshot storage.
SnapshotManifest* g_liveSnapshots[ROLLBACK_SLOTS]{};
// Slots whose lease bits were cleared by drop/clear and not set since. Starts
// empty, so a slot's first save always clears conservatively.
uint32_t g_clearedSlots = 0;
std::vector<void*> g_groupScratch[64];
std::vector<void*> g_primaryScratch[64];
std::vector<void*> g_membershipLive, g_membershipSaved, g_membershipOrder;
uint64_t g_restoreTag = 0;
struct Event {
    const char* name = nullptr;
    uint64_t sequence = 0, id = 0, tick = 0, context = 0, epoch = 0;
    uintptr_t object = 0, birthVtable = 0, vtable = 0;
    uintptr_t caller = 0;
    uint64_t a = 0, b = 0, c = 0, d = 0;
    uint32_t thread = 0, flags = 0;
    Kind kind = Kind::Shot;
    bool untracked = false;
    uint32_t snapshots = 0;
    uint64_t revision = 0;
};
SRWLOCK g_lock = SRWLOCK_INIT;
Identity g_registry[RegistrySize];
// Slots whose occupancy is Live, Quarantined or Collecting: the only entries any
// registry loop accepts. Birth is the only way in and TombstoneIdentity the only
// way out; moves among those three states need no update. Iteration visits set
// bits in ascending slot order and re-reads the mask at each step, so it matches
// a full index loop over the entries it accepts, including mid-loop transitions.
uint64_t g_activeSlots[RegistrySize / 64]{};
constexpr bool ActiveOccupancy(Occupancy occupancy)
{
    return occupancy == Occupancy::Live || occupancy == Occupancy::Quarantined ||
        occupancy == Occupancy::Collecting;
}
void ActivateIdentity(const Identity& entry)
{
    const size_t slot = size_t(&entry - g_registry);
    g_activeSlots[slot / 64] |= uint64_t(1) << (slot % 64);
}
// Leaving the active set also drops its lease bits; nothing reads a tombstone's.
void TombstoneIdentity(Identity& entry)
{
    const size_t slot = size_t(&entry - g_registry);
    entry.occupancy = Occupancy::Tombstone;
    entry.snapshots = entry.dependencies = 0;
    g_activeSlots[slot / 64] &= ~(uint64_t(1) << (slot % 64));
}
// Caller holds g_lock. First active slot at or after `from`, or RegistrySize.
size_t NextActiveSlot(size_t from)
{
    for (size_t word = from / 64; word < std::size(g_activeSlots); ++word) {
        uint64_t bits = g_activeSlots[word];
        if (word == from / 64) bits &= ~uint64_t(0) << (from % 64);
        if (bits) return word * 64 + size_t(std::countr_zero(bits));
    }
    return RegistrySize;
}
// Range-for view over active identities, a drop-in for iterating g_registry.
struct ActiveIdentities {
    struct Iterator {
        size_t slot;
        Identity& operator*() const { return g_registry[slot]; }
        Iterator& operator++() { slot = NextActiveSlot(slot + 1); return *this; }
        bool operator!=(const Iterator& other) const { return slot != other.slot; }
    };
    Iterator begin() const { return {NextActiveSlot(0)}; }
    Iterator end() const { return {RegistrySize}; }
};
Event g_events[EventCapacity];
size_t g_read = 0, g_count = 0;
uint64_t g_nextId = 0, g_sequence = 0, g_epoch = 0;
uint64_t g_nextSnapshotCapture = 0;
uint64_t g_dropped = 0, g_registryMisses = 0, g_untracked = 0, g_reusedLive = 0;
uint64_t g_unknownSamples = 0;
uint64_t g_graphSamples = 0;
uint64_t g_reportedDropped = 0, g_reportedMisses = 0, g_reportedUntracked = 0;
uint64_t g_reportedReused = 0;
bool g_reportedStopped = false;
std::atomic<bool> g_recording{false};
std::atomic<bool> g_rollbackUnitEnabled{false};
std::atomic<bool> g_finishRequested{false};
std::atomic<uint64_t> g_context{uint64_t(uint32_t(-1)) << 1};
size_t g_quarantined = 0;
size_t g_reportedQuarantined = 0;
bool g_retentionOpen = false;
void* (__fastcall* oDeleteEffect)(void*, uint32_t) = nullptr;
void CollectQuarantine();
void CollectGraphGenerations();
bool HasGraphGenerations(const Identity& owner);
void (__fastcall* oReleaseGraph)(void*) = nullptr;
void (__fastcall* releaseResourceRef)(void*) = nullptr;
void (__fastcall* oUnlinkShot)(void*, uint32_t, void*) = nullptr;
void (__fastcall* oReleaseShotId)(void*, uint32_t) = nullptr;
void (__fastcall* oRemoveGroups)(void*, void*) = nullptr;
bool (__fastcall* oRemoveUnit)(void*, void*) = nullptr;
bool (__fastcall* oAddUnit)(void*, uint32_t, void*, uint64_t) = nullptr;
void (__fastcall* oEffectOwner)(void*, void*) = nullptr;
thread_local void* g_collectingShot = nullptr;
thread_local void* g_shotBase = nullptr;
void RegisterUnit(void* unit);
Deleting RegisterDeleting(void* object);
void CollectShotGenerations();
bool HasRetiredShotGenerations(uint64_t owner);
void ForgetCurrentShotGenerations(uint64_t owner, void* address);
void CaptureShotGenerations(const Identity& shot, uint32_t bit, ShotState& saved);
void DropShotGenerations(const RollbackUnitSnapshot* saved, uint32_t bit);
size_t ShotKeyframeBytes(const Identity& shot);
void MarkAbandonedModels(int32_t frame);
#include "rollback_unit_failure.inl"
// The capture's single body span: at the owner's address, at least the common
// uShot prefix (0x2140), and inside the payload. Shared by every staging stage.
// Capture writes exactly one body span per shot, first; only its identity with
// the live owner is a question for the caller.
const ShotSpan& ShotBodySpan(const ShotState& saved, const void* owner)
{
    const ShotSpan* body = nullptr;
    for (const auto& span : saved.spans) if (span.kind == ShotSpanKind::Body) { body = &span; break; }
    return *body;
}
void ValidateShotGenerationIndex();
// Test builds check the registry mask and generation index at lifetime entry points.
void ValidateActiveSlots()
{
#if defined(LIFETIME_VALIDATE_INDEXES)
    ValidateShotGenerationIndex();
    for (size_t slot = 0; slot < RegistrySize; ++slot) {
        const Identity& entry = g_registry[slot];
        const bool marked = (g_activeSlots[slot / 64] >> (slot % 64)) & 1;
        if (marked != ActiveOccupancy(entry.occupancy) || (!marked && (entry.snapshots || entry.dependencies)))
            LIFE_FAIL("active registry mask disagrees with registry occupancy", LIFE_VALUE(slot),
                LIFE_VALUE(entry.object), LIFE_VALUE(entry.id), LIFE_VALUE(entry.occupancy),
                LIFE_VALUE(marked), LIFE_VALUE(entry.snapshots), LIFE_VALUE(entry.dependencies));
    }
#endif
}
std::vector<uint64_t> FenceFutureShotCollection();
void FenceRetiredShotCollisions();
void ReleaseTerminalShotReferences(uint64_t owner);

template<class T> T Read(const void* object, size_t offset)
{
    T value;
    std::memcpy(&value, static_cast<const uint8_t*>(object) + offset, sizeof(value));
    return value;
}

template<class T> void Write(void* object, size_t offset, T value)
{
    std::memcpy(static_cast<uint8_t*>(object) + offset, &value, sizeof(value));
}

// A fixed-size copy as unaligned SSE2 moves. GCC lowers a constant-size memcpy
// of a few hundred bytes to rep movsq, whose startup cost dominates at that
// size: 64 effect roots took 3.5 us against 2.4 us this way
// (tools/benchmark_packed_unit_capture.cpp).
template<size_t Bytes> inline void CopyFixed(void* destination, const void* source)
{
    static_assert(Bytes % 16 == 0);
    auto* to = static_cast<uint8_t*>(destination);
    const auto* from = static_cast<const uint8_t*>(source);
    for (size_t at = 0; at < Bytes; at += 16)
        _mm_storeu_si128((__m128i*)(to + at), _mm_loadu_si128((const __m128i*)(from + at)));
}

// Pointer-keyed scratch for one capture or restore pass. Storage is kept between
// passes and clear() is an epoch bump, so a pass allocates nothing once warm;
// the node-based standard containers cost a heap round trip per element. Not
// thread-safe: used only by the fence-owning thread, as function-local statics.
template<class Value> class ScratchMap {
    struct Slot { const void* key = nullptr; uint32_t epoch = 0; Value value{}; };
    std::vector<Slot> slots;
    uint32_t epoch = 0;
    size_t used = 0;
    static size_t Hash(const void* key) { return size_t((uintptr_t(key) >> 3) * 11400714819323198485ull >> 20); }
    Slot* Probe(const void* key) {
        for (size_t at = Hash(key) & (slots.size() - 1);; at = (at + 1) & (slots.size() - 1)) {
            Slot& slot = slots[at];
            if (slot.epoch != epoch || slot.key == key) return &slot;
        }
    }
    void Grow() {
        std::vector<Slot> previous(slots.size() * 2);
        previous.swap(slots);
        for (auto& old : previous) if (old.epoch == epoch) *Probe(old.key) = std::move(old);
    }
public:
    void clear() {
        if (slots.empty()) slots.resize(256);
        if (++epoch == 0) { for (auto& slot : slots) slot.epoch = 0; epoch = 1; }
        used = 0;
    }
    size_t size() const { return used; }
    Value* find(const void* key) {
        if (slots.empty()) return nullptr;
        Slot* slot = Probe(key);
        return slot->epoch == epoch ? &slot->value : nullptr;
    }
    bool contains(const void* key) { return find(key) != nullptr; }
    // The value, and whether this call created it (value-initialized).
    std::pair<Value*, bool> insert(const void* key) {
        if (slots.empty()) clear();
        Slot* slot = Probe(key);
        if (slot->epoch == epoch) return {&slot->value, false};
        if ((used + 1) * 2 > slots.size()) { Grow(); slot = Probe(key); }
        slot->key = key; slot->epoch = epoch; slot->value = Value{};
        ++used;
        return {&slot->value, true};
    }
};
struct ScratchSet {
    ScratchMap<char> map;
    void clear() { map.clear(); }
    size_t size() const { return map.size(); }
    bool contains(const void* key) { return map.contains(key); }
    bool insert(const void* key) { return map.insert(key).second; } // True when newly added.
};

// Typed CPU allocation census only. This is capture, not permission to restore
// ownership-bearing pointers: replacement-generation adapters must precede restore.
// Completed-construction extent, or 0 when it is not a supported uShot body.
// May dispatch native getDTI; call outside the recorder lock.
size_t ShotBodyExtent(const Identity& shot)
{
    const auto dti = shot.dti ? shot.dti : GetObjectDti(uint64_t(shot.object));
    const size_t size = shot.extent ? shot.extent : DecodeDtiSize(dti);
    return size >= 0x2140 && size <= 1024 * 1024 ? size : 0;
}

bool VisitShotMemory(const Identity& shot, RollbackUnitSnapshotVisitor visitor, void* context)
{
    const size_t size = ShotBodyExtent(shot);
    if (!size) return false;
    visitor(context, "body", shot.object, 0, shot.birthVtable, shot.object, size);
    auto buffer = [&](const char* name, size_t offset, size_t bytes) {
        void* address = Read<void*>(shot.object, offset);
        if (address && bytes) visitor(context, name, address,
            uint64_t(shot.object) + offset, 0, address, bytes);
    };
    const auto* joints = Read<uint8_t*>(shot.object, 0x538);
    const size_t count = joints ? Read<uint32_t>(joints - 0x10, 0) : 0;
    if (count && count <= 65536) {
        buffer("model.joints", 0x538, count * 0xC0);
        buffer("model.depths", 0x548, count);
        buffer("model.interpolation", 0x11B0, count * 0x40);
        const size_t workCount = std::min(count, size_t(Read<uint32_t>(shot.object, 0x530)));
        const size_t blends = Read<uint32_t>(shot.object, 0x554);
        static const char* names[] = {
            "model.motion.0.joints", "model.motion.1.joints", "model.motion.2.joints", "model.motion.3.joints",
            "model.motion.4.joints", "model.motion.5.joints", "model.motion.6.joints", "model.motion.7.joints"};
        for (size_t i = 0; i < std::min(blends, size_t(8)); ++i)
            buffer(names[i], 0x6C0 + i * 0x180, workCount * 0x68);
    }
    buffer("model.keyframes", 0x6D8, ShotKeyframeBytes(shot));
    return true;
}

// Native sUnit critical section precedes the trace lock, matching native callbacks.
struct UnitGuard {
    void* manager = nullptr;
    UnitGuard() {
        if constexpr (EFFECT_RESTORE_ENABLED && EMPTY_EFFECT_QUARANTINE_ENABLED) {
            manager = Read<void*>((void*)_addr(0x140E17698), 0);
            if (manager) EnterCriticalSection((LPCRITICAL_SECTION)((uint8_t*)manager + 8));
        }
    }
    ~UnitGuard() {
        if (manager) LeaveCriticalSection((LPCRITICAL_SECTION)((uint8_t*)manager + 8));
    }
};

// Caller holds g_lock. Fixed probe budget even for untracked shared cUnit calls.
Identity* Find(void* object, bool insert)
{
    const size_t start = ((uintptr_t(object) >> 4) * 11400714819323198485ull) & (RegistrySize - 1);
    Identity* vacant = nullptr;
    for (size_t probe = 0; probe < ProbeLimit; ++probe) {
        Identity& entry = g_registry[(start + probe) & (RegistrySize - 1)];
        const bool occupied = entry.occupancy != Occupancy::Empty && entry.occupancy != Occupancy::Tombstone;
        if (occupied && entry.object == object)
            return &entry;
        if (!occupied && !vacant) vacant = &entry;
        if (entry.occupancy == Occupancy::Empty) break;
    }
    return insert ? vacant : nullptr;
}

void Push(const char* name, const Identity* identity, void* object,
          uint64_t a, uint64_t b, uint64_t c, uint64_t d, bool inspect, bool untracked = false)
{
    if constexpr (!ROLLBACK_UNIT_LOG_ENABLED) return;
    if (!g_recording.load(std::memory_order_relaxed)) return;
    const uint64_t sequence = ++g_sequence;
    if (g_count == EventCapacity) {
        ++g_dropped;
    } else {
        Event event{};
        event.name = name;
        event.sequence = sequence;
        event.id = identity ? identity->id : 0;
        event.kind = identity ? identity->kind : Kind::Shot;
        event.birthVtable = identity ? identity->birthVtable : 0;
        event.snapshots = identity ? identity->snapshots : 0;
        event.revision = identity ? identity->revision : 0;
        event.object = uintptr_t(object);
        event.caller = g_caller;
        event.untracked = untracked;
        event.context = g_context.load(std::memory_order_relaxed);
        event.epoch = g_epoch;
        event.thread = GetCurrentThreadId();
        event.tick = GetTickCount64();
        event.a = a; event.b = b; event.c = c; event.d = d;
        if (inspect && object) {
            event.vtable = Read<uintptr_t>(object, 0);
            event.flags = Read<uint32_t>(object, 0x10);
        }
        g_events[(g_read + g_count++) % EventCapacity] = event;
    }
    if (sequence >= CaptureLimit) g_recording.store(false, std::memory_order_relaxed);
}

void Birth(void* object, Kind kind)
{
    if (!g_rollbackUnitEnabled.load(std::memory_order_relaxed)) return;
    AcquireSRWLockExclusive(&g_lock);
    if (!object) {
        Push("birth_null", nullptr, nullptr, uint64_t(kind), 0, 0, 0, false);
    } else {
        Identity* entry = Find(object, true);
        if (entry) {
            // The old object was freed while graphs of it are still retained:
            // a restore of those would write into this new unit's memory.
            if (HasGraphGenerations(*entry)) LIFE_FAIL("birth would replace an identity with retained effect generations",
                LIFE_VALUE(object), LIFE_VALUE(entry->object), LIFE_VALUE(entry->id), LIFE_VALUE(entry->graph),
                LIFE_VALUE(entry->snapshots), LIFE_VALUE(entry->dependencies));
            if (entry->occupancy == Occupancy::Live) ++g_reusedLive;
            *entry = {object, ++g_nextId, Read<uintptr_t>(object, 0), kind, Occupancy::Live};
            ActivateIdentity(*entry);
        } else {
            ++g_registryMisses;
        }
        Push("birth", entry, object, uint64_t(kind), 0, 0, 0, true);
    }
    ReleaseSRWLockExclusive(&g_lock);
}

uint64_t Record(const char* name, void* object, uint64_t a = 0, uint64_t b = 0,
                uint64_t c = 0, uint64_t d = 0, bool reportUnknown = true)
{
    if constexpr (!ROLLBACK_UNIT_LOG_ENABLED) return 0;
    if (!g_rollbackUnitEnabled.load(std::memory_order_relaxed)) return 0;
    AcquireSRWLockExclusive(&g_lock);
    Identity* entry = Find(object, false);
    const uint64_t id = entry ? entry->id : 0;
    if (entry) Push(name, entry, object, a, b, c, d, true);
    else if (reportUnknown) {
        // Verified uUiEffectBase, outside gameplay lifetime coverage. Do not
        // classify other unknown effect subclasses as UI by category or address.
        if (object && Read<uintptr_t>(object, 0) == uintptr_t(_addr(0x140B213D0))) {
            ReleaseSRWLockExclusive(&g_lock);
            return 0;
        }
        ++g_untracked;
        if (g_unknownSamples < UnknownSampleLimit) {
            ++g_unknownSamples;
            // Only typed shot/effect boundaries opt in. Never adopt an unknown identity.
            Push(name, nullptr, object, a, b, c, d, true, true);
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    return id;
}

// Identity of a tracked object, or 0. The teardown hooks need it whether or not
// events are recorded.
uint64_t TrackedId(void* object)
{
    if (!g_rollbackUnitEnabled.load(std::memory_order_relaxed)) return 0;
    AcquireSRWLockExclusive(&g_lock);
    const Identity* entry = Find(object, false);
    const uint64_t id = entry ? entry->id : 0;
    ReleaseSRWLockExclusive(&g_lock);
    return id;
}

void Destroyed(const char* name, void* object, uint64_t id)
{
    if (!id) return;
    AcquireSRWLockExclusive(&g_lock);
    Identity* entry = Find(object, false);
    if (entry && entry->id == id && entry->kind == Kind::Shot) {
        ReleaseSRWLockExclusive(&g_lock);
        ForgetCurrentShotGenerations(id, object);
        AcquireSRWLockExclusive(&g_lock);
        entry = Find(object, false);
    }
    if (entry && entry->id == id) {
        // Never read object storage after native teardown or attribute a reused address.
        Push(name, entry, object, 0, 0, 0, 0, false);
        TombstoneIdentity(*entry);
    }
    ReleaseSRWLockExclusive(&g_lock);
}

// Potentially destructive boundaries, not a claim that every call frees storage.
// 1=base teardown, 2=graph release, 3=collision release, 4=resource bind, 5=graph create.
void Mutation(void* object, uint64_t reason)
{
    if constexpr (!ROLLBACK_UNIT_LOG_ENABLED) return; // Revisions are a trace diagnostic.
    if (!g_rollbackUnitEnabled.load(std::memory_order_relaxed)) return;
    AcquireSRWLockExclusive(&g_lock);
    Identity* entry = Find(object, false);
    if (entry) {
        if (entry->snapshots)
            Push("snapshot_hazard", entry, object, reason, entry->snapshots, entry->revision, 0, false);
        ++entry->revision;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void* (__fastcall* oCreateShot)(void*) = nullptr;
void* __fastcall CreateShot(void* resource)
{
    const CallerScope caller(LIFE_CALLER());
    void* result = oCreateShot(resource);
    Birth(result, Kind::Shot);
    if constexpr (EMPTY_EFFECT_QUARANTINE_ENABLED) {
        if (result && g_rollbackUnitEnabled.load(std::memory_order_relaxed)) RegisterUnit(result);
    }
    return result;
}

void __fastcall UnlinkShot(void* manager, uint32_t team, void* shot)
{
    if (g_collectingShot && shot == g_collectingShot) return;
    oUnlinkShot(manager, team, shot);
    AcquireSRWLockExclusive(&g_lock);
    if (Identity* identity = Find(shot, false)) identity->shotLinked = false;
    ReleaseSRWLockExclusive(&g_lock);
}

void __fastcall ReleaseShotId(void* manager, uint32_t id)
{
    // The ID alone cannot identify an allocation. Scope suppression to the
    // exact collecting shot's base destructor, including nested destruction.
    if (g_collectingShot && g_shotBase == g_collectingShot) return;
    oReleaseShotId(manager, id);
}

// Every unit vtable that has been seen, with the native deleting destructor its
// slot 0 named. The slot is replaced, never the destructor's code: installing an
// inline detour suspends every thread, which cost a 60 ms stall the first time
// each class appeared in a match. Keyed by vtable with no fixed capacity: the
// game has over 2000 unit classes, 306 of them shots, and the table lives for
// the whole process.
std::unordered_map<void*, Deleting> g_unitDeleteVtables;
SRWLOCK g_unitDeleteLock = SRWLOCK_INIT;

void* DeleteUnit(void* shot, uint32_t flags, Deleting original, uintptr_t nativeCaller)
{
    const CallerScope caller(nativeCaller);
    UnitGuard unitGuard;
    AcquireSRWLockExclusive(&g_lock);
    Identity* identity = Find(shot, false);
    RollbackUnitFailureScope failureScope("unit.delete", shot, identity ? identity->id : 0);
    if (identity && identity->occupancy == Occupancy::Quarantined) {
        Push("quarantine_duplicate_delete", identity, shot, flags, 0, 0, 0, false);
        ReleaseSRWLockExclusive(&g_lock);
        return shot;
    }
    if (identity && identity->occupancy == Occupancy::Live &&
        (identity->snapshots || (identity->kind == Kind::Shot && HasRetiredShotGenerations(identity->id))) &&
        g_retentionOpen && flags == 1) {
        identity->occupancy = Occupancy::Quarantined;
        ++g_quarantined;
        const bool linked = identity->shotLinked;
        identity->shotLinked = false;
        ReleaseSRWLockExclusive(&g_lock);
        // Normal sUnit teardown already detached the shot. Direct deleting
        // calls must produce the same non-simulating postimage without kill.
        if (Read<uint64_t>(shot, 0x30)) oRemoveGroups(unitGuard.manager, shot);
        if (((Read<uint32_t>(shot, 0x10) >> 3) & 0x7F) != 0x7F)
            oRemoveUnit(unitGuard.manager, shot);
        Write(shot, 0x10, (Read<uint32_t>(shot, 0x10) & ~0x3FFu) | 0x3F8u);
        void* manager = Read<void*>((void*)_addr(0x140D47F40), 0);
        if (manager && identity->kind == Kind::Shot) {
            if (linked) oUnlinkShot(manager, Read<uint32_t>(shot, 0x1F54), shot);
            oReleaseShotId(manager, Read<uint32_t>(shot, 0x1F50));
        }
        if (identity->kind == Kind::Shot) {
            Write(shot, 0x1458, (void*)nullptr);
            Write(shot, 0x1460, (void*)nullptr);
        }
        AcquireSRWLockExclusive(&g_lock);
        identity->shotRegistrationReleased = identity->kind == Kind::Shot && manager != nullptr;
        Push("quarantine_hold", identity, shot, identity->snapshots, g_quarantined, 0, 0, true);
        ReleaseSRWLockExclusive(&g_lock);
        return shot;
    }
    const uint64_t id = identity ? identity->id : 0;
    const bool generic = identity && identity->kind == Kind::Unit;
    const bool shotOwner = identity && identity->kind == Kind::Shot;
    if (generic) Push("unit_dispose_begin", identity, shot, flags, 0, 0, 0, false);
    ReleaseSRWLockExclusive(&g_lock);
    if (identity && identity->kind == Kind::Shot) {
        ForgetCurrentShotGenerations(id, shot);
    }
    Rollback_ForgetSoundTarget(shot);
    void* result = original(shot, flags);
    if (shotOwner) ReleaseTerminalShotReferences(id);
    if (generic) Destroyed("unit_dispose_end", shot, id);
    return result;
}

void* __fastcall UnitDeleting(void* shot, uint32_t flags)
{
    const uintptr_t caller = LIFE_CALLER();
    // A virtual call reached this through the object's own vtable.
    AcquireSRWLockShared(&g_unitDeleteLock);
    const auto known = g_unitDeleteVtables.find(Read<void*>(shot, 0));
    const Deleting original = known != g_unitDeleteVtables.end() ? known->second : nullptr;
    ReleaseSRWLockShared(&g_unitDeleteLock);
    if (!original) LIFE_FAIL("deleting detour reached through an unregistered vtable", LIFE_VALUE(shot));
    return DeleteUnit(shot, flags, original, caller);
}

Deleting RegisterDeleting(void* shot)
{
    RollbackUnitFailureScope failureScope("unit.deleting_hook", shot);
    // The live allocation has its final vtable. Share the factory/adoption path
    // and register once per vtable, not per allocation or whitelist.
    void* vtable = Read<void*>(shot, 0);
    AcquireSRWLockExclusive(&g_unitDeleteLock);
    auto known = g_unitDeleteVtables.find(vtable);
    if (known == g_unitDeleteVtables.end()) {
        void* target = Read<void*>(vtable, 0);
        // Recorded before the slot changes, so the detour always finds it.
        known = g_unitDeleteVtables.emplace(vtable, (Deleting)target).first;
        if (!GameplayHooks_PatchPointer(static_cast<void**>(vtable), (void*)&UnitDeleting))
            LIFE_FAIL("could not patch native unit deleting slot",
                LIFE_VALUE(shot), LIFE_VALUE(vtable), LIFE_VALUE(target));
    }
    const Deleting original = known->second;
    ReleaseSRWLockExclusive(&g_unitDeleteLock);
    return original;
}

void RegisterUnit(void* shot)
{
    RollbackUnitFailureScope failureScope("unit.register", shot);
    const auto deleting = RegisterDeleting(shot);
    const auto dti = GetObjectDti(uint64_t(shot));
    const auto extent = DecodeDtiSize(dti);
    AcquireSRWLockExclusive(&g_lock);
    Identity* identity = Find(shot, false);
    if (!identity) LIFE_FAIL("native unit registration has no recorded lifetime identity",
        LIFE_VALUE(shot), LIFE_VALUE(dti), LIFE_VALUE(extent), LIFE_VALUE(deleting), LIFE_VALUE(g_registryMisses));
    identity->deleting = deleting;
    identity->dti = dti;
    identity->extent = extent;
    ReleaseSRWLockExclusive(&g_lock);
}

#include "rollback_unit_shot_generations.inl"
#include "rollback_unit_shot_cpu.inl"
#include "rollback_unit_shot_constraints.inl"
#include "rollback_unit_shot_world.inl"
#include "rollback_unit_shot_restore.inl"

bool __fastcall AddUnit(void* manager, uint32_t line, void* unit, uint64_t groups)
{
    AcquireSRWLockExclusive(&g_lock);
    const Identity* identity = Find(unit, false);
    const uint64_t retired = identity && identity->occupancy == Occupancy::Quarantined ? identity->id : 0;
    const uint32_t before = retired ? Read<uint32_t>(unit, 0x10) : 0;
    ReleaseSRWLockExclusive(&g_lock);
    const bool result = oAddUnit(manager, line, unit, groups);
    if (retired)
        HookLog("RollbackUnit: retired unit registered id=%llu obj=%p line=%u flags_before=0x%X flags_after=0x%X\n",
                retired, unit, line, before, Read<uint32_t>(unit, 0x10));
    return result;
}

void __fastcall EffectOwner(void* effect, void* owner)
{
    oEffectOwner(effect, owner);
    AcquireSRWLockExclusive(&g_lock);
    const Identity* identity = Find(effect, false);
    const bool retired = identity && identity->occupancy == Occupancy::Quarantined;
    const uint64_t id = identity ? identity->id : 0;
    if (identity) Push("effect_owner_bind", identity, effect, uintptr_t(owner), 0, 0, 0, true);
    ReleaseSRWLockExclusive(&g_lock);
    if (retired)
        HookLog("RollbackUnit: retired effect owner rebound id=%llu obj=%p owner=%p flags=0x%X\n",
                id, effect, owner, Read<uint32_t>(effect, 0x10));
}

void* (__fastcall* oConstructEffect)(void*) = nullptr;
void* __fastcall ConstructEffect(void* effect)
{
    const CallerScope caller(LIFE_CALLER());
    void* result = oConstructEffect(effect);
    // Includes direct new+ctor paths. Do not also trace the factory as a birth.
    Birth(result, Kind::Effect);
    return result;
}

// No destructor body has executed here. Native normal/headless sUnit have already
// detached the object; reset and other direct deleting calls are not normalized.
bool EmptyEffectGraph(void* effect)
{
    return Read<uintptr_t>(effect, 0) == uintptr_t(_addr(0x140A8E180)) &&
        Read<uint64_t>(effect, 0x204) == 0 &&
        Read<uintptr_t>(effect, 0x218) == 0 && Read<uintptr_t>(effect, 0x220) == 0 &&
        Read<uintptr_t>(effect, 0x228) == 0 &&
        (Read<uint32_t>(effect, 0x130) & 0x01000000u) == 0;
}

const GeneratorLayout* GeneratorLayoutFor(void* node)
{
    const uintptr_t vtable = Read<uintptr_t>(node, 0);
    for (size_t i = 0; i < g_generatorLayoutCount; ++i)
        if (g_generatorLayouts[i].vtable == vtable) return &g_generatorLayouts[i];
    return nullptr;
}

void RegisterGeneratorLayouts(void* effect)
{
    void* node = Read<void*>(effect, 0x218);
    const uint16_t count = Read<uint16_t>(effect, 0x204);
    for (uint16_t i = 0; node && i < count; ++i, node = Read<void*>(node, 0x18)) {
        AcquireSRWLockExclusive(&g_lock);
        const bool known = GeneratorLayoutFor(node) != nullptr;
        ReleaseSRWLockExclusive(&g_lock);
        if (known) continue;
        // Native getDTI is called once per concrete class, outside the recorder
        // lock. Capture then uses cached native extent and base ancestry.
        const uint64_t dti = GetObjectDti(uintptr_t(node));
        GeneratorLayout layout{Read<uintptr_t>(node, 0), DecodeDtiSize(dti), false};
        bool aggregate = false;
        uint64_t parent = dti;
        for (unsigned depth = 0; parent && depth < 128; ++depth) {
            aggregate |= parent == _addr(0x140E1E168); // Child-unit generator, not an ordinary pool.
            if (parent == _addr(0x140E1E120)) { layout.generator = true; layout.ordinary = !aggregate; break; }
            parent = Read<uint64_t>((void*)parent, 0x20);
        }
        AcquireSRWLockExclusive(&g_lock);
        if (!GeneratorLayoutFor(node)) {
            LIFE_REQUIRE(g_generatorLayoutCount != std::size(g_generatorLayouts));
            g_generatorLayouts[g_generatorLayoutCount++] = layout;
        }
        ReleaseSRWLockExclusive(&g_lock);
    }
}

// Allocation-ownership descriptor shared by active and retiring snapshots.
// GPU contexts, child ownership, and pending external requests need other adapters.
bool OwnedEffectGraph(void* effect)
{
    if (EmptyEffectGraph(effect)) return true;
    if constexpr (!ORDINARY_CPU_EFFECT_GRAPHS_ENABLED) return false;
    if (Read<uintptr_t>(effect, 0) != uintptr_t(_addr(0x140A8E180)) ||
        !(Read<uint32_t>(effect, 0x130) & 0x01000000u) ||
        (Read<uint32_t>(effect, 0x100) & 0x0F080000u) ||
        Read<void*>(effect, 0x1F0) || Read<void*>(effect, 0x228)) return false;
    const size_t nodes = Read<uint16_t>(effect, 0x204);
    const size_t joints = Read<uint16_t>(effect, 0x208);
    void* storage = Read<void*>(effect, 0x220);
    // 32 of each is what a graph's span list (GraphSpanLimit) can describe.
    if (!nodes || nodes > 32 || !joints || joints > 32 || !storage) return false;
    // The game's own layout (pool slices, record addresses, back-pointers) is
    // taken as given. What is tested is what makes a graph one this snapshot
    // can own, and what the copy in DescribeOwnedGraph relies on.
    size_t bytes = joints * 0x150; // +210 is aggregate accounting, not this extent.
    void* node = Read<void*>(effect, 0x218);
    for (size_t i = 0; i < nodes; ++i) {
        if (!node) return false;
        const auto* layout = GeneratorLayoutFor(node);
        if (!layout || !layout->ordinary || Read<void*>(node, 0x48) ||
            (Read<uint32_t>(node, 0x20) & 0x70u) ||
            Read<int32_t>(node, 0xD4) != -1 ||
            (Read<uint32_t>(node, 0x12C) & 0x400u)) return false;
        // Only initialized active records may contain meaningful child pointers.
        // Bounded by the pool's capacity so a bad list cannot hang the save.
        size_t left = Read<uint16_t>(node, 0x110);
        for (void* particle = Read<void*>(node, 0xE0); particle; particle = Read<void*>(particle, 8))
            if (!left-- || Read<void*>(particle, 0x60)) return false;
        const size_t extra = Read<uint32_t>(node, 0xC4);
        if (extra && !Read<void*>(node, 0x210)) return false; // Copied through this pointer.
        bytes += layout->size + Read<uint32_t>(node, 0x34) + extra;
        node = Read<void*>(node, 0x18);
    }
    if (node) return false; // More nodes than counted: the span list is sized by the count.
    for (size_t i = 0; i < joints; ++i) {
        void* joint = static_cast<uint8_t*>(storage) + i * 0x150;
        const size_t extra = Read<uint32_t>(joint, 0x128);
        if (extra && !Read<void*>(joint, 0x130)) return false;
        bytes += extra;
    }
    return bytes + 0x2C0 <= 256 * 1024;
}

bool RetainableDetachedEffect(void* effect)
{
    return OwnedEffectGraph(effect) &&
        (Read<uint32_t>(effect, 0x10) & 0x3FFu) == 0x3F8u &&
        Read<uintptr_t>(effect, 0x18) == 0 && Read<uintptr_t>(effect, 0x20) == 0 &&
        Read<uint64_t>(effect, 0x30) == 0;
}

size_t DescribeOwnedGraph(void* effect, GraphSpan (&spans)[GraphSpanLimit])
{
    size_t count = 0;
    const auto append = [&](void* address, size_t size) {
        if (size) spans[count++] = {address, uint32_t(size), 0};
    };
    size_t combined = size_t(Read<uint16_t>(effect, 0x208)) * 0x150;
    for (void* node = Read<void*>(effect, 0x218); node; node = Read<void*>(node, 0x18)) {
        append(node, GeneratorLayoutFor(node)->size);
        append(Read<void*>(node, 0x210), Read<uint32_t>(node, 0xC4));
        combined += Read<uint32_t>(node, 0x34);
    }
    void* storage = Read<void*>(effect, 0x220);
    for (size_t i = 0; i < Read<uint16_t>(effect, 0x208); ++i) {
        void* joint = static_cast<uint8_t*>(storage) + i * 0x150;
        append(Read<void*>(joint, 0x130), Read<uint32_t>(joint, 0x128));
    }
    append(storage, combined);
    return count;
}

// DIAGNOSTIC (added 2026-12-14; remove once the crash is explained). Three
// reports ended on a generator of a snapshot-owned graph whose last words were
// not what the game keeps there: +210 (mpExtendedBuff, freed by the destructor)
// held a colour pair, +218 (the culling record, read on every move) held 1 or
// 0xFFFFFFFF (umvc3.exe+0x8361D0 twice, +0x4CB374 once). The game leaves both
// null or pointing at a block. This names the first place the bad words are
// seen: in the live generator when it is captured, in the saved copy when it
// is put back, or in the live generator a restore is about to replace.
bool GeneratorTailIsSound(const void* image)
{
    for (size_t field : {size_t(0x210), size_t(0x218)}) {
        const uintptr_t value = Read<uintptr_t>(image, field);
        if (value && (value < 0x10000 || value >> 47)) return false;
    }
    return true;
}

[[noreturn]] __attribute__((noinline, cold)) void GeneratorTailFailed(
    const char* what, const void* image, void* node, void* effect, uint64_t effectId, int32_t frame,
    uint64_t generation, size_t span)
{
    RollbackUnitFailureScope failureScope("effect.generator_tail", effect, effectId, frame);
    const uintptr_t vtable = Read<uintptr_t>(image, 0);
    const uintptr_t at1C0 = Read<uintptr_t>(image, 0x1C0), at1D0 = Read<uintptr_t>(image, 0x1D0);
    const uintptr_t at1E8 = Read<uintptr_t>(image, 0x1E8), at200 = Read<uintptr_t>(image, 0x200);
    const uintptr_t at208 = Read<uintptr_t>(image, 0x208), at210 = Read<uintptr_t>(image, 0x210);
    const uintptr_t at218 = Read<uintptr_t>(image, 0x218), at220 = Read<uintptr_t>(image, 0x220);
    const uintptr_t at228 = Read<uintptr_t>(image, 0x228), at230 = Read<uintptr_t>(image, 0x230);
    const uintptr_t at238 = Read<uintptr_t>(image, 0x238);
    const uint32_t extra = Read<uint32_t>(image, 0xC4);
    // TEMPORARY, with generator_tail_watch.cpp: the effect's file, the
    // generator's counters and its last words, for the report this ends in.
    GeneratorTailWatch_NoteGenerator(what, image);
    LIFE_FAIL(what, LIFE_VALUE(node), LIFE_VALUE(image), LIFE_VALUE(vtable), LIFE_VALUE(effect),
        LIFE_VALUE(effectId), LIFE_VALUE(generation), LIFE_VALUE(span), LIFE_VALUE(extra), LIFE_VALUE(at1C0),
        LIFE_VALUE(at1D0), LIFE_VALUE(at1E8), LIFE_VALUE(at200), LIFE_VALUE(at208), LIFE_VALUE(at210),
        LIFE_VALUE(at218), LIFE_VALUE(at220), LIFE_VALUE(at228), LIFE_VALUE(at230), LIFE_VALUE(at238));
}

uint32_t EmptyEffectRejections(void* effect)
{
    return (Read<uintptr_t>(effect, 0) != uintptr_t(_addr(0x140A8E180)) ? 1u : 0u) |
        (Read<uint64_t>(effect, 0x204) ? 2u : 0u) |
        ((Read<uintptr_t>(effect, 0x218) || Read<uintptr_t>(effect, 0x220) ||
          Read<uintptr_t>(effect, 0x228)) ? 4u : 0u) |
        ((Read<uint32_t>(effect, 0x130) & 0x01000000u) ? 8u : 0u) |
        ((Read<uint32_t>(effect, 0x10) & 0x3FFu) != 0x3F8u ? 16u : 0u) |
        ((Read<uintptr_t>(effect, 0x18) || Read<uintptr_t>(effect, 0x20)) ? 32u : 0u) |
        (Read<uint64_t>(effect, 0x30) ? 64u : 0u);
}

// Slots at or above the high-water mark are unused ({}) and hold no lease bits.
void ClearGraphLeases(uint32_t bits)
{
    for (size_t i = 0; i < g_generationHighWater; ++i) g_generations[i].snapshots &= ~bits;
}

bool HasGraphGenerations(const Identity& owner)
{
    for (size_t i = 0; i < g_generationHighWater; ++i)
        if (g_generations[i].id && g_generations[i].ownerId == owner.id) return true;
    return false;
}

// Caller holds the recorder lock and the native simulation is quiescent.
int OwnCurrentGraph(Identity& owner, const GraphSpan* spans, size_t count)
{
    owner.restoreOwned = true;
    if (owner.graph >= 0) return owner.graph;
    size_t slot = 0;
    while (slot < GenerationCapacity && g_generations[slot].id) ++slot;
    if (slot == GenerationCapacity) return -1;
    if (slot >= g_generationHighWater) g_generationHighWater = slot + 1;
    auto& graph = g_generations[slot];
    graph.id = ++g_nextGeneration;
    graph.ownerId = owner.id;
    graph.owner = owner.object;
    graph.resource = Read<void*>(owner.object, 0x108);
    graph.snapshots = 0;
    graph.attached = true;
    graph.collecting = false;
    graph.spanCount = count;
    auto& body = Body(graph);
    for (size_t i = 0; i < count; ++i) body.spans[i] = spans[i];
    std::memcpy(body.root, owner.object, sizeof(body.root));
    owner.graph = int(slot);
    // The object already owns this reference. Snapshot leases do not add refs.
    if (graph.resource) {
        if (owner.resourceReference < 0) {
            size_t reference = 0;
            while (reference < GenerationCapacity && g_resourceReferences[reference].resource) ++reference;
            LIFE_REQUIRE(reference != GenerationCapacity);
            g_resourceReferences[reference] = {graph.resource, owner.id, 0, true};
            owner.resourceReference = int(reference);
        }
        auto& reference = g_resourceReferences[owner.resourceReference];
        ++reference.generations;
        graph.reference = owner.resourceReference;
    }
    Push("graph_owned", &owner, owner.object, graph.id, count, uintptr_t(graph.resource), 0, false);
    return int(slot);
}

void TransferOwnerResource(Identity& owner)
{
    if (owner.resourceReference < 0) return;
    auto& reference = g_resourceReferences[owner.resourceReference];
    reference.onOwner = false;
    Push("graph_resource_transfer", &owner, owner.object, owner.resourceReference, 0, 0, 0, false);
    owner.resourceReference = -1;
}

void DetachGraph(Identity& owner)
{
    auto& graph = g_generations[owner.graph];
    std::memcpy(Body(graph).root, owner.object, sizeof(Body(graph).root));
    graph.attached = false;
    owner.graph = -1;
    // Exact postimage of uEffect::releaseGenerator, without destroying storage.
    Write(owner.object, 0x218, (void*)nullptr);
    Write(owner.object, 0x220, (void*)nullptr);
    Write(owner.object, 0x228, (void*)nullptr);
    Write(owner.object, 0x204, uint64_t(0));
    Write(owner.object, 0x130, Read<uint32_t>(owner.object, 0x130) & ~0x01000000u);
    Write(owner.object, 0x1E0, uint32_t(0));
    Write(owner.object, 0x12C, uint16_t(0));
    Push("graph_detached", &owner, owner.object, graph.id, graph.snapshots, 0, 0, false);
}

void CollectGraphGenerations()
{
    AcquireSRWLockExclusive(&g_lock);
    const size_t highWater = g_generationHighWater;
    ReleaseSRWLockExclusive(&g_lock);
    if (!highWater) return;
    UnitGuard unitGuard;
    for (size_t slot = 0; slot < highWater; ++slot) {
        auto& graph = g_generations[slot];
        AcquireSRWLockExclusive(&g_lock);
        if (!graph.id || graph.snapshots || graph.collecting) {
            ReleaseSRWLockExclusive(&g_lock);
            continue;
        }
        RollbackUnitFailureScope failureScope("effect.graph.collect", graph.owner, graph.ownerId);
        Identity* owner = Find(graph.owner, false);
        // The release below runs through this object: it must still be the owner.
        if (!owner || owner->id != graph.ownerId) LIFE_FAIL("effect graph lost its owning allocation identity",
            LIFE_VALUE(slot), LIFE_VALUE(graph.id), LIFE_VALUE(graph.owner), LIFE_VALUE(graph.ownerId),
            LIFE_VALUE(owner ? owner->id : 0), LIFE_VALUE(graph.snapshots), LIFE_VALUE(graph.attached));
        graph.collecting = true;
        const bool detached = !graph.attached;
        if (graph.attached) owner->graph = -1;
        Push("graph_collect", owner, graph.owner, graph.id, detached, 0, 0, false);
        ReleaseSRWLockExclusive(&g_lock);
        if (detached) {
            // Nodes retain the original owner address. Dispose using that owner,
            // then put its current generation back; never use a surrogate owner.
            uint8_t current[0x280];
            std::memcpy(current, static_cast<uint8_t*>(graph.owner) + 0x40, sizeof(current));
            std::memcpy(static_cast<uint8_t*>(graph.owner) + 0x40, Body(graph).root + 0x40, sizeof(current));
            oReleaseGraph(graph.owner);
            std::memcpy(static_cast<uint8_t*>(graph.owner) + 0x40, current, sizeof(current));
        }
        AcquireSRWLockExclusive(&g_lock);
        void* release = nullptr;
        if (graph.reference >= 0) {
            auto& reference = g_resourceReferences[graph.reference];
            if (--reference.generations == 0) {
                if (reference.onOwner) owner->resourceReference = -1;
                else release = reference.resource;
                reference = {};
            }
        }
        graph = {};
        ReleaseSRWLockExclusive(&g_lock);
        if (release) releaseResourceRef(release);
    }
    AcquireSRWLockExclusive(&g_lock);
    while (g_generationHighWater && !g_generations[g_generationHighWater - 1].id) --g_generationHighWater;
    ReleaseSRWLockExclusive(&g_lock);
}

// ===========================================================================
// TRIPWIRE (diagnostic, added 2026-12-07; remove once the crash is explained).
// It changes nothing the function does: it only tells two failures apart.
//
// Crash reports from several players end in LeaseLinkedUnit with a small number
// where a pointer belongs. In the 0.6.5 report the pointer to the identity was
// 1 two instructions after it was copied from a register that held a valid
// address, with nothing in between that writes it: the register changed, not
// memory. Other reports cannot say which of the two it was.
//
// The linked object and the identity found for it are therefore also kept in
// memory (volatile, so they really are stored and read back) and compared with
// the values in use just before each use:
//   - they differ: a register changed while memory stayed as written
//     ("TRIPWIRE: ... register and memory copy differ");
//   - they agree and the value still faults afterwards: the data was bad.
// A changed instruction pointer (the 0.6.69 report) cannot be caught this way.
// ===========================================================================
[[noreturn]] __attribute__((noinline, cold)) void LeaseTripwireFailed(
    const char* what, uintptr_t inUse, uintptr_t kept, uintptr_t keptReadAgain, void* owner, uint64_t ownerId,
    size_t offset)
{
    // keptReadAgain is the same memory copy read a second time after the
    // mismatch (report of 2026-12-12: the copy read back as 0 beside a valid
    // register). Equal to inUse: memory was right and the first read was not.
    // Equal to kept: the stored copy itself was overwritten.
    LIFE_FAIL(what, LIFE_VALUE(inUse), LIFE_VALUE(kept), LIFE_VALUE(keptReadAgain), LIFE_VALUE(owner),
        LIFE_VALUE(ownerId), LIFE_VALUE(offset));
}
#define LEASE_TRIPWIRE(value, kept, what) do { \
        const uintptr_t tripwireKept = uintptr_t(kept); \
        if (uintptr_t(value) != tripwireKept) \
            LeaseTripwireFailed(what, uintptr_t(value), tripwireKept, uintptr_t(kept), owner, ownerId, offset); \
    } while (false)

// Caller holds g_lock at the quiescent capture fence. These are typed borrowed
// cUnit links, not ownership inferred by scanning address-looking byte values.
void LeaseLinkedUnit(SnapshotManifest& manifest, void* object, void* owner,
                     uint64_t ownerId, size_t offset, uint32_t bit, bool requireUnit)
{
    void* volatile tripwireObject = object; // TRIPWIRE: memory copy, see above.
    RollbackUnitFailureScope failureScope("snapshot.unit_dependency", owner, ownerId, manifest.frame);
    LEASE_TRIPWIRE(object, tripwireObject, "TRIPWIRE: linked object, register and memory copy differ at entry");
    Identity* identity = Find(object, false);
    Identity* volatile tripwireIdentity = identity; // TRIPWIRE: memory copy, see above.
    if (!identity) {
        ReleaseSRWLockExclusive(&g_lock);
        LEASE_TRIPWIRE(object, tripwireObject, "TRIPWIRE: linked object, register and memory copy differ before its class is read");
        const uint64_t dti = GetObjectDti(uintptr_t(object));
        bool unit = false, shot = false;
        uint64_t parent = dti;
        for (unsigned depth = 0; parent && depth < 128; ++depth) {
            shot |= parent == uintptr_t(_addr(0x140D4D960));
            if (parent == uintptr_t(_addr(0x140E173D0))) { unit = true; break; }
            parent = Read<uint64_t>((void*)parent, 0x20);
        }
        bool linked = false;
        if (unit) {
            const bool effectDeleting = Read<uintptr_t>(Read<void*>(object, 0), 0) ==
                uintptr_t(_addr(0x140139E80));
            Birth(object, effectDeleting ? Kind::Effect : (shot ? Kind::Shot : Kind::Unit));
            if (!effectDeleting) RegisterUnit(object);
            if (shot) {
                // Adoption can discover shots outside the normal factory
                // hook. Their stale own links do not establish membership.
                void* head = (void*)(_addr(0x140D47F90) + 0x28 * Read<uint32_t>(object, 0x1F54) + 8);
                for (void* node = Read<void*>(head, 8); node && node != head; node = Read<void*>(node, 8)) {
                    if (node == static_cast<uint8_t*>(object) + 0x1450) { linked = true; break; }
                }
            }
        }
        AcquireSRWLockExclusive(&g_lock);
        if (!unit) {
            return; // Existing effect graph links may belong to a non-cUnit owner.
        }
        identity = Find(object, false);
        if (!identity) LIFE_FAIL("dependency adoption did not produce a recorded unit identity",
            LIFE_VALUE(object), LIFE_VALUE(owner), LIFE_VALUE(ownerId), LIFE_VALUE(offset), LIFE_VALUE(bit),
            LIFE_VALUE(dti), LIFE_VALUE(g_registryMisses));
        tripwireIdentity = identity;
        if (shot) identity->shotLinked = linked;
    }
    LEASE_TRIPWIRE(object, tripwireObject, "TRIPWIRE: linked object, register and memory copy differ before the lease");
    LEASE_TRIPWIRE(identity, tripwireIdentity, "TRIPWIRE: identity, register and memory copy differ before the lease");
    const bool first = identity->dependencies == 0;
    identity->dependencies |= bit;
    if (!(identity->snapshots & bit)) {
        identity->snapshots |= bit;
        manifest.members.push_back(*identity);
    }
    if (first) Push("snapshot_dependency", identity, object,
                    ownerId, offset, bit, identity->occupancy == Occupancy::Quarantined, false);
}
#undef LEASE_TRIPWIRE

// Most typed link fields are null: reject those inline, before the call and its
// failure scope (thread-local state is an emulated-TLS call in this toolchain).
inline void LeaseUnitDependency(SnapshotManifest& manifest, void* object, void* owner,
                                uint64_t ownerId, size_t offset, uint32_t bit, bool requireUnit)
{
    if (object && object != owner) LeaseLinkedUnit(manifest, object, owner, ownerId, offset, bit, requireUnit);
}

void LeaseEffectDependencies(SnapshotManifest& manifest, const EffectState& effect, uint32_t bit)
{
    for (size_t offset : {size_t(0x40), size_t(0x138), size_t(0x1F0),
                          size_t(0x278), size_t(0x280), size_t(0x288)}) {
        // A link that cannot be an address stops here with what tells the two
        // possible causes apart: the live object holding the same value (the
        // game's field is not a unit link for this effect) or holding another
        // (this record was written over after the copy). In the crash of
        // 2026-12-08 the link at +288 was the effect's own identity number,
        // and all the report had was the read fault that followed.
        const uintptr_t link = Read<uintptr_t>(effect.root, offset);
        if (link && (link < 0x10000 || link >> 47)) {
            RollbackUnitFailureScope failureScope("effect.link", effect.object, effect.id, manifest.frame);
            const uintptr_t live = Read<uintptr_t>(effect.object, offset);
            const uintptr_t vtable = Read<uintptr_t>(effect.object, 0);
            const size_t index = size_t(&effect - manifest.effects.data());
            LIFE_FAIL("saved effect link is not an address", LIFE_VALUE(offset), LIFE_VALUE(link),
                LIFE_VALUE(live), LIFE_VALUE(vtable), LIFE_VALUE(effect.object), LIFE_VALUE(effect.id),
                LIFE_VALUE(effect.revision), LIFE_VALUE(effect.generation), LIFE_VALUE(index),
                LIFE_VALUE(manifest.effects.data()), LIFE_VALUE(manifest.effects.size()),
                LIFE_VALUE(manifest.effects.capacity()), LIFE_VALUE(manifest.captureId), LIFE_VALUE(g_nextId));
        }
        LeaseUnitDependency(manifest, Read<void*>(effect.root, offset), effect.object, effect.id, offset, bit, false);
    }
}

void CaptureEffects(SnapshotManifest& manifest, void* manager)
{
    RollbackUnitFailureScope failureScope("effects.capture", manager, 0, manifest.frame);
    manifest.unitManager = manager;
    manifest.thread = GetCurrentThreadId();
    manifest.effectManager = Read<void*>((void*)_addr(EffectManagerGlobal), 0);
    manifest.effectKillOrder = manifest.effectManager
        ? Read<uint32_t>(manifest.effectManager, EffectKillOrderOffset) & EffectKillOrderMask : 0;
    manifest.effectTracked.clear();
    if (manifest.effectManager) {
        void* tracked = static_cast<uint8_t*>(manifest.effectManager) + EffectTrackedArrayOffset;
        const uint32_t length = Read<uint32_t>(tracked, 8);
        void* entries = Read<void*>(tracked, 0x18);
        for (uint32_t i = 0; entries && i < length && i < 256; ++i)
            manifest.effectTracked.push_back(Read<void*>(entries, size_t(i) * sizeof(void*)));
    }
    manifest.effects.clear();
    manifest.spans.clear();
    manifest.payload.clear();
    // An older storage catches up with the session's largest save in one step.
    PreSizeEffectStorage(manifest, false);
    for (auto& entries : manifest.primary) entries.clear();
    for (auto& entries : manifest.groups) entries.clear();
    if (!manager) return;
    // Nested inside save_lifetime, which reports only its own remainder as self time.
    LagDiagnosticScope stage(LagMetric::SaveUnitLists);
    const uint32_t categories = Read<uint32_t>(manager, 0xC38);
    for (uint32_t category = 0; category < categories; ++category) {
        auto& entries = manifest.primary[category];
        entries.clear();
        for (void* unit = Read<void*>(manager, 0x50 + 0x30 * category); unit;
             unit = Read<void*>(unit, 0x18)) entries.push_back(unit);
    }
    const uint32_t groups = Read<uint32_t>(manager, 0x1840);
    for (uint32_t group = 0; group < groups; ++group) {
        void* descriptor = static_cast<uint8_t*>(manager) + 0xC40 + group * 0x30;
        const uint32_t size = Read<uint32_t>(descriptor, 0x18);
        auto& entries = manifest.groups[group];
        entries.clear();
        if (size) {
            void** data = Read<void**>(descriptor, 0x28);
            entries.assign(data, data + size);
        }
    }
    size_t activeSeen = 0, activeSaved = 0;
    uint32_t rejectionMask = 0;
    stage.Next(LagMetric::SaveUnitEffects);
    // The validation walk, timed apart from the copies around it.
    const auto ownedGraph = [](void* effect) {
        LagDiagnosticScope check(LagMetric::SaveUnitEffectCheck);
        return OwnedEffectGraph(effect);
    };
    for (auto& identity : ActiveIdentities()) {
        if (identity.occupancy != Occupancy::Live || identity.kind != Kind::Effect) continue;
        void* object = identity.object;
        // Stage-owned effects stay on live time (not replayed in resim).
        if (IsStageOwnedEffect((uint64_t)object)) continue;
        RollbackUnitFailureScope effectScope("effect.capture", object, identity.id, manifest.frame);
        const uint32_t flags = Read<uint32_t>(object, 0x10);
        const uint32_t state = flags & 7;
        GraphSpan spans[GraphSpanLimit]; // Only the first spanCount entries are read.
        size_t spanCount = 0;
        const bool simulation = state == 2 && EFFECT_SIMULATION_SNAPSHOTS_ENABLED;
        if (simulation) {
            ++activeSeen;
            if (!ownedGraph(object)) {
                rejectionMask |= 2;
                continue;
            }
        } else if (!ownedGraph(object)) continue;
        if (Read<void*>(object, 0x218)) spanCount = DescribeOwnedGraph(object, spans);
        // DIAGNOSTIC: see GeneratorTailIsSound. DescribeOwnedGraph lists the
        // generators in node order, so the next node's address finds its span.
        {
            void* node = Read<void*>(object, 0x218);
            for (size_t i = 0; node && i < spanCount; ++i) {
                if (spans[i].address != node) continue;
                if (!GeneratorTailIsSound(node))
                    GeneratorTailFailed("generator tail is not a pointer in the live object at capture",
                        node, node, object, identity.id, manifest.frame, 0, i);
                node = Read<void*>(node, 0x18);
            }
        }
        const uint32_t category = (flags >> 3) & 0x7F;
        // Filled in place; every field is assigned below (root is copied whole).
        EffectState& saved = manifest.effects.emplace_back();
        saved.object = object; saved.id = identity.id; saved.revision = identity.revision;
        saved.resource = Read<void*>(object, 0x108);
        saved.category = category;
        saved.groups = Read<uint64_t>(object, 0x30);
        saved.simulation = simulation;
        std::memcpy(saved.control, static_cast<uint8_t*>(object) + 8, sizeof(saved.control));
        saved.deltaTime = Read<float>(object, 0x28);
        {
            size_t bytes = 0;
            for (size_t i = 0; i < spanCount; ++i) bytes += spans[i].size;
            if (spanCount > SpanCapacity - manifest.spanCount() ||
                bytes > PayloadCapacity - manifest.payloadBytes()) {
                Push("effect_capture_overflow", nullptr, nullptr, manifest.effectCount(),
                     manifest.payloadBytes(), spanCount, bytes, false);
                LIFE_FAIL("effect snapshot graph exceeds capture capacity", LIFE_VALUE(spanCount), LIFE_VALUE(bytes),
                    LIFE_VALUE(manifest.spanCount()), LIFE_VALUE(manifest.payloadBytes()), LIFE_VALUE(manifest.effectCount()));
            }
            saved.graph = OwnCurrentGraph(identity, spans, spanCount);
            LIFE_REQUIRE(saved.graph >= 0);
            auto& graph = g_generations[saved.graph];
            saved.generation = graph.id;
            graph.snapshots |= uint32_t(1) << unsigned(Rollback_SlotIndex(manifest.frame));
            saved.spanBegin = uint32_t(manifest.spanCount());
            saved.spanCount = uint32_t(spanCount);
            CopyFixed<sizeof(saved.root)>(saved.root, object);
            for (size_t i = 0; i < spanCount; ++i) {
                spans[i].offset = uint32_t(manifest.payloadBytes());
                const auto* data = static_cast<const uint8_t*>(spans[i].address);
                manifest.payload.insert(manifest.payload.end(), data, data + spans[i].size);
                manifest.spans.push_back(spans[i]);
            }
            activeSaved += simulation;
        }
    }
    const uint32_t bit = uint32_t(1) << unsigned(Rollback_SlotIndex(manifest.frame));
    stage.Next(LagMetric::SaveUnitEffectLeases);
    g_effectPayloadNeed = std::max(g_effectPayloadNeed, manifest.payloadBytes());
    g_effectCountNeed = std::max(g_effectCountNeed, manifest.effectCount());
    g_effectSpanNeed = std::max(g_effectSpanNeed, manifest.spanCount());
    for (size_t i = 0; i < manifest.effectCount(); ++i)
        LeaseEffectDependencies(manifest, manifest.effects[i], bit);
    if (activeSeen)
        Push("effect_capture", nullptr, nullptr, activeSeen, activeSaved, rejectionMask,
             manifest.payloadBytes(), false);
}

// sAction's current, pending and superseded attack-space references.
constexpr size_t ActionAttackSpaceFields[] = {0x148, 0x158, 0x160};
// The nine concrete attack-space vtables share one layout and phase machine.
bool IsAttackSpace(void* object)
{
    const uintptr_t vtable = Read<uintptr_t>(object, 0), first = uintptr_t(_addr(0x140A8B400));
    return vtable >= first && vtable - first < 9 * 0x270 && !((vtable - first) % 0x270);
}

bool IsKirigakureScreen(void* object)
{
    return Read<uintptr_t>(object, 0) == uintptr_t(_addr(KirigakureScreenVtable));
}

// Caller holds g_lock at the capture fence. Leasing keeps the allocation through
// native deletion, so a later restore can bring the same object back.
void CaptureAttackSpaces(SnapshotManifest& manifest, uint32_t bit)
{
    manifest.attackSpaces.clear();
    manifest.action = manifest.unitManager ? Read<void*>((void*)_addr(0x140D47E68), 0) : nullptr;
    if (!manifest.action) return;
    const auto capture = [&](void* object, size_t slot, size_t stateSize) {
        RollbackUnitFailureScope failureScope("attack_space.capture", object, 0, manifest.frame);
        const bool action = slot != NoActionSlot;
        LeaseUnitDependency(manifest, object, action ? manifest.action : nullptr, 0,
                            action ? ActionAttackSpaceFields[slot] : 0, bit, true);
        const Identity* identity = Find(object, false);
        if (identity->occupancy != Occupancy::Live) return; // Already dead and merely held.
        AttackSpaceState saved;
        saved.object = object; saved.id = identity->id; saved.vtable = Read<uintptr_t>(object, 0);
        saved.actionSlot = slot;
        saved.stateSize = stateSize;
        std::memcpy(saved.control, static_cast<uint8_t*>(object) + 8, sizeof(saved.control));
        saved.deltaTime = Read<float>(object, 0x28);
        saved.groups = Read<uint64_t>(object, 0x30);
        std::memcpy(saved.state, static_cast<uint8_t*>(object) + AttackSpaceStateOffset, stateSize);
        manifest.attackSpaces.push_back(saved);
    };
    for (size_t slot = 0; slot < std::size(ActionAttackSpaceFields); ++slot) {
        void* object = Read<void*>(manifest.action, ActionAttackSpaceFields[slot]);
        if (object && IsAttackSpace(object)) capture(object, slot, AttackSpaceStateSize);
    }
    // Veil of Mist controllers sit in the scheduler lists CaptureEffects just copied.
    for (const auto& entries : manifest.primary)
        for (void* object : entries)
            if (IsKirigakureScreen(object)) capture(object, NoActionSlot, KirigakureScreenStateSize);
}

#include "rollback_unit_shot_models.inl"

// Native ParticleRecord__requestChildRetirement: kills a particle's child unit
// if it is still running and clears the slot; a child in any other state is
// left in the slot.
void (__fastcall* retireParticleChild)(void*) = nullptr;

// Caller holds g_lock. Active particles of the effect's generators that name a
// child unit, added to `particles` (a restore reuses one list for every effect
// it withdraws, so nothing is allocated per effect). Every generator of the
// list is visited, as the destructor does (uEffect__releaseGenerator follows
// the links, whatever the count): an effect held here is any effect, not only
// one a snapshot owns, and those have up to 32 generators. Stopping at 32 left
// the child of generator 41 in its slot, freed by the time the effect was
// collected (crash of 2026-12-10, 0x140972809). A child-unit generator is
// included when the destructor would retire its children (flag 0x400).
void AppendParticlesWithChildren(void* effect, std::vector<void*>& particles)
{
    void* node = Read<void*>(effect, 0x218);
    for (size_t nodes = 0; node && nodes < 65536; ++nodes, node = Read<void*>(node, 0x18)) {
        const auto* layout = GeneratorLayoutFor(node);
        if (!layout || !(layout->ordinary ||
            (layout->generator && (Read<uint32_t>(node, 0x12C) & 0x400u)))) continue;
        void* particle = Read<void*>(node, 0xE0);
        for (size_t guard = 0; particle && guard < 65536; ++guard, particle = Read<void*>(particle, 8))
            if (Read<void*>(particle, 0x60)) particles.push_back(particle);
    }
}

std::vector<void*> ParticlesWithChildren(void* effect)
{
    std::vector<void*> particles;
    AppendParticlesWithChildren(effect, particles);
    return particles;
}

// A graph held past native deletion keeps its particles' child pointers, but the
// children are borrowed: each dies and is freed on its own schedule, and the
// destructor that finally runs at collection would call through the stale slot
// (closeParticleAll, 0x140827720). Native deletion retires the children at this
// point, so do the same now and leave no child slot behind.
void RetireHeldParticleChildren(const std::vector<void*>& particles)
{
    for (void* particle : particles) {
        retireParticleChild(particle);
        Write(particle, 0x60, (void*)nullptr);
    }
}

void* __fastcall DeleteEffect(void* effect, uint32_t flags)
{
    const CallerScope caller(LIFE_CALLER());
    if constexpr (EMPTY_EFFECT_QUARANTINE_ENABLED) {
        AcquireSRWLockExclusive(&g_lock);
        Identity* entry = Find(effect, false);
        if (entry && entry->occupancy == Occupancy::Quarantined) {
            Push("quarantine_duplicate_delete", entry, effect, flags, 0, 0, 0, false);
            ReleaseSRWLockExclusive(&g_lock);
            return effect;
        }
        if (entry && (HasGraphGenerations(*entry) || entry->dependencies)) {
            // A leased generation also owns its original outer object. Capacity
            // pressure or trace exhaustion can never turn this into native free.
            const bool disposeUnownedGraph = entry->graph < 0 && !entry->dependencies;
            entry->occupancy = Occupancy::Quarantined;
            ++g_quarantined;
            Push("quarantine_hold", entry, effect, entry->snapshots, g_quarantined,
                 Read<uint16_t>(effect, 0x204), 0, true);
            // The kept graph was leased when no particle had a child; one may have
            // spawned since. (The other hold path below admits no children.)
            std::vector<void*> children;
            if (!disposeUnownedGraph) children = ParticlesWithChildren(effect);
            if (!children.empty())
                Push("quarantine_children", entry, effect, uint32_t(children.size()), 0, 0, 0, true);
            ReleaseSRWLockExclusive(&g_lock);
            // A newer, unreferenced graph still receives native logical cleanup
            // now. The old leased graphs and the outer object remain untouched.
            if (disposeUnownedGraph) oReleaseGraph(effect);
            RetireHeldParticleChildren(children);
            return effect;
        }
        if (entry && entry->occupancy == Occupancy::Live && entry->snapshots &&
            g_retentionOpen && g_rollbackUnitEnabled.load(std::memory_order_relaxed) && flags == 1) {
            if (g_quarantined < QuarantineLimit && RetainableDetachedEffect(effect)) {
                entry->occupancy = Occupancy::Quarantined;
                ++g_quarantined;
                Push("quarantine_hold", entry, effect, entry->snapshots, g_quarantined,
                     Read<uint16_t>(effect, 0x204), 0, true);
                ReleaseSRWLockExclusive(&g_lock);
                return effect;
            }
            Push("quarantine_skip", entry, effect, g_quarantined >= QuarantineLimit ? 2 : 1,
                 flags, EmptyEffectRejections(effect), Read<uint32_t>(effect, 0x130), true);
            if (ROLLBACK_UNIT_LOG_ENABLED && g_graphSamples < 64) {
                void* node = Read<void*>(effect, 0x218);
                // Sample native live nodes before any destructor runs, never historical pointers.
                for (unsigned i = 0; node && i < 8 && g_graphSamples < 64; ++i) {
                    ++g_graphSamples;
                    Push("quarantine_graph", entry, effect, Read<uintptr_t>(node, 0),
                         Read<uintptr_t>(node, 0x48), Read<uint32_t>(node, 0x20),
                         uintptr_t(node), false);
                    node = Read<void*>(node, 0x18);
                }
            }
        }
        ReleaseSRWLockExclusive(&g_lock);
    }
    Rollback_ForgetSoundTarget(effect);
    return oDeleteEffect(effect, flags);
}

void CollectQuarantine()
{
    if constexpr (!EMPTY_EFFECT_QUARANTINE_ENABLED) return;
    AcquireSRWLockExclusive(&g_lock);
    const bool empty = g_quarantined == 0;
    ReleaseSRWLockExclusive(&g_lock);
    if (empty) return;
    UnitGuard unitGuard;
    // Only future shots fenced here may be collected this tick: their collision
    // roots were detached and no unit or character referenced them at the fence.
    const auto fenced = FenceFutureShotCollection();
    // Only called at main-tick entry or an explicit history/epoch-close boundary.
    // Originals run outside the trace lock; base teardown re-enters the tracer.
    // Effect teardown may still consult its borrowed model/shot owner. Dispose
    // eligible effects before those outer owners at the same collection fence.
    for (bool effects : {true, false}) for (size_t i = 0;; ++i) {
        AcquireSRWLockExclusive(&g_lock);
        i = NextActiveSlot(i); // Under the lock; skipped slots fail the predicate below.
        if (i == RegistrySize) { ReleaseSRWLockExclusive(&g_lock); break; }
        Identity& entry = g_registry[i];
        if ((entry.kind == Kind::Effect) != effects ||
            entry.occupancy != Occupancy::Quarantined || entry.snapshots ||
            (entry.futureShot && std::find(fenced.begin(), fenced.end(), entry.id) == fenced.end()) ||
            (entry.kind == Kind::Shot && HasRetiredShotGenerations(entry.id)) ||
            (entry.kind == Kind::Effect && HasGraphGenerations(entry))) {
            ReleaseSRWLockExclusive(&g_lock);
            continue;
        }
        const uint64_t id = entry.id;
        void* object = entry.object;
        const bool shotOwner = entry.kind == Kind::Shot;
        entry.occupancy = Occupancy::Collecting;
        --g_quarantined;
        Push("quarantine_collect", &entry, object, 0, 0, 0, 0, false);
        if (entry.kind == Kind::Unit) Push("unit_dispose_begin", &entry, object, 0, 0, 0, 0, false);
        ReleaseSRWLockExclusive(&g_lock);
        Rollback_ForgetSoundTarget(object);
        if (entry.kind != Kind::Effect) {
            if (entry.kind == Kind::Shot) ForgetCurrentShotGenerations(entry.id, object);
            void* previous = g_collectingShot;
            g_collectingShot = entry.shotRegistrationReleased ? object : nullptr;
            entry.deleting(object, 1);
            if (shotOwner) ReleaseTerminalShotReferences(id);
            g_collectingShot = previous;
        } else oDeleteEffect(object, 1);
        AcquireSRWLockExclusive(&g_lock);
        if (entry.id == id && entry.occupancy == Occupancy::Collecting)
            TombstoneIdentity(entry); // Also works after trace capture stops.
        ReleaseSRWLockExclusive(&g_lock);
    }
    AcquireSRWLockExclusive(&g_lock);
    ValidateActiveSlots();
    ReleaseSRWLockExclusive(&g_lock);
}

void (__fastcall* oActionFinal)(void*) = nullptr;
void __fastcall ActionFinal(void* action)
{
    const CallerScope caller(LIFE_CALLER());
    RollbackUnit_ClearSnapshots();
    oActionFinal(action);
}
void (__fastcall* oMainDtor)(void*) = nullptr;
void __fastcall MainDtor(void* main)
{
    const CallerScope caller(LIFE_CALLER());
    RollbackUnit_ClearSnapshots();
    oMainDtor(main);
}
void (__fastcall* oUnitReset)(void*) = nullptr;
void __fastcall UnitReset(void* manager)
{
    RollbackUnit_ClearSnapshots();
    oUnitReset(manager);
}
void (__fastcall* oManagerDtor)(void*) = nullptr;
void __fastcall ManagerDtor(void* manager)
{
    const CallerScope caller(LIFE_CALLER());
    RollbackUnit_ClearSnapshots();
    // sMvc3Main's destructor (0x140257D80) deletes this manager, and with it
    // sGameUI and the other game systems, before it deletes sUnit and the units.
    // A unit destructor that reads one of those systems then reads through null:
    // uMenuGallery's (0x14037C400) reads sGameUI+0x5B68, the fault at
    // umvc3.exe+0x37CCB0 when the game is closed with the Gallery open. Delete
    // the units first, while what they refer to still exists, as a scene change
    // does. sUnit's own destructor then finds its lists empty.
    if (void* units = Read<void*>((void*)_addr(0x140E17698), 0)) UnitReset(units);
    oManagerDtor(manager);
}
void (__fastcall* oPublishShot)(void*, uint32_t, void*) = nullptr;
void __fastcall PublishShot(void* manager, uint32_t team, void* shot)
{
    const CallerScope caller(LIFE_CALLER());
    Record("shot_publish_begin", shot, team);
    oPublishShot(manager, team, shot);
    AcquireSRWLockExclusive(&g_lock);
    if (Identity* identity = Find(shot, false)) identity->shotLinked = true;
    ReleaseSRWLockExclusive(&g_lock);
    Record("shot_publish_end", shot, team);
}
void (__fastcall* oKill)(void*) = nullptr;
void __fastcall Kill(void* unit)
{
    const CallerScope caller(LIFE_CALLER());
    const uint64_t id = Record("kill_begin", unit, 0, 0, 0, 0, false);
    oKill(unit);
    if (id) Record("kill_end", unit, id, 0, 0, 0, false);
}
bool __fastcall RemoveUnit(void* manager, void* unit)
{
    const CallerScope caller(LIFE_CALLER());
    const uint64_t id = Record("unlink_begin", unit, 0, 0, 0, 0, false);
    const bool result = oRemoveUnit(manager, unit);
    if (id) Record("unlink_end", unit, result, 0, 0, 0, false);
    return result;
}
void (__fastcall* oShotDtor)(void*) = nullptr;
void __fastcall ShotDtor(void* shot)
{
    const CallerScope caller(LIFE_CALLER());
    AcquireSRWLockExclusive(&g_lock);
    const auto* owner = Find(shot, false);
    const uint64_t ownerId = owner ? owner->id : 0;
    ReleaseSRWLockExclusive(&g_lock);
    Record("shot_base_begin", shot);
    const uint64_t id = TrackedId(shot);
    Mutation(shot, 1);
    void* previous = g_shotBase;
    g_shotBase = shot;
    oShotDtor(shot);
    g_shotBase = previous;
    Destroyed("shot_base_end", shot, id);
}
void (__fastcall* oEffectDtor)(void*) = nullptr;
void __fastcall EffectDtor(void* effect)
{
    const CallerScope caller(LIFE_CALLER());
    Record("game_effect_base_begin", effect);
    const uint64_t id = TrackedId(effect);
    Mutation(effect, 1);
    oEffectDtor(effect);
    Destroyed("game_effect_base_end", effect, id);
}
void (__fastcall* oShotResource)(void*, void*) = nullptr;
void __fastcall ShotResource(void* shot, void* resource)
{
    const CallerScope caller(LIFE_CALLER());
    GenerationResourceMove transfer(shot, ShotDomain::ShotResource, true);
    Mutation(shot, 4);
    if (g_recording.load(std::memory_order_relaxed))
        Record("shot_resource_begin", shot, Read<uintptr_t>(shot, 0x1F68), uintptr_t(resource));
    oShotResource(shot, resource);
    Record("shot_resource_end", shot, uintptr_t(resource));
}
void (__fastcall* oReleaseCollision)(void*, uint32_t, uint8_t) = nullptr;
void __fastcall ReleaseCollision(void* shot, uint32_t slot, uint8_t full)
{
    UnitGuard fence;
    const CallerScope caller(LIFE_CALLER());
    Mutation(shot, 3);
    Record("collision_release_begin", shot, slot, full);
    if (g_recording.load(std::memory_order_relaxed))
        Record("collision_roots", shot, Read<uintptr_t>(shot, 0x2058),
               Read<uintptr_t>(shot, 0x2060), Read<uintptr_t>(shot, 0x2068), Read<uintptr_t>(shot, 0x2070));
    AcquireSRWLockExclusive(&g_lock);
    const Identity* tracked = Find(shot, false);
    const Identity owner = tracked ? *tracked : Identity{};
    ReleaseSRWLockExclusive(&g_lock);
    if (!tracked || !RetireAttack(owner, slot, full != 0)) oReleaseCollision(shot, slot, full);
    Record("collision_release_end", shot, slot, full);
}
void (__fastcall* oEffectResource)(void*, void*) = nullptr;
void (__fastcall* oBaseEffectResource)(void*, void*) = nullptr;
void __fastcall BaseEffectResource(void* effect, void* resource)
{
    AcquireSRWLockExclusive(&g_lock);
    Identity* owner = Find(effect, false);
    if (owner && owner->resourceReference >= 0) {
        // uEffect::setEffectList releases the graph before this base setter.
        // Suppress only its old-reference decrement, transferring that existing
        // reference to the retained graph. Native code still acquires the new one.
        TransferOwnerResource(*owner);
        Write(effect, 0x108, (void*)nullptr);
    }
    ReleaseSRWLockExclusive(&g_lock);
    oBaseEffectResource(effect, resource);
}

void __fastcall EffectResource(void* effect, void* resource)
{
    const CallerScope caller(LIFE_CALLER());
    Mutation(effect, 4);
    if (g_recording.load(std::memory_order_relaxed))
        Record("effect_resource_begin", effect, Read<uintptr_t>(effect, 0x108), uintptr_t(resource));
    oEffectResource(effect, resource);
    Record("effect_resource_end", effect, uintptr_t(resource));
}
void __fastcall ReleaseGraph(void* effect)
{
    const CallerScope caller(LIFE_CALLER());
    Mutation(effect, 2);
    AcquireSRWLockExclusive(&g_lock);
    Identity* owner = Find(effect, false);
    if (owner && owner->graph >= 0) {
        DetachGraph(*owner);
        ReleaseSRWLockExclusive(&g_lock);
        return;
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (g_recording.load(std::memory_order_relaxed))
        Record("graph_release_begin", effect, Read<uintptr_t>(effect, 0x218),
               Read<uintptr_t>(effect, 0x220), Read<uintptr_t>(effect, 0x108), Read<uint32_t>(effect, 0x204));
    oReleaseGraph(effect);
    Record("graph_release_end", effect);
}
bool (__fastcall* oCreateGraph)(void*) = nullptr;
void (__fastcall* oRestartGraph)(void*) = nullptr;
void __fastcall RestartGraph(void* effect)
{
    const CallerScope caller(LIFE_CALLER());
    Mutation(effect, 6); // Restart can rebind parameters without replacing allocations.
    oRestartGraph(effect);
}

bool __fastcall CreateGraph(void* effect)
{
    const CallerScope caller(LIFE_CALLER());
    Mutation(effect, 5);
    AcquireSRWLockExclusive(&g_lock);
    if (Identity* owner = Find(effect, false); owner && owner->graph >= 0) DetachGraph(*owner);
    ReleaseSRWLockExclusive(&g_lock);
    if (g_recording.load(std::memory_order_relaxed)) {
        void* resource = Read<void*>(effect, 0x108);
        Record("graph_create_begin", effect, uintptr_t(resource),
               resource ? Read<uint32_t>(resource, 0x54) : 0,
               Read<uint32_t>(effect, 0x130), Read<uintptr_t>(effect, 0x218));
    }
    const bool result = oCreateGraph(effect);
    if (result) RegisterGeneratorLayouts(effect);
    if (g_recording.load(std::memory_order_relaxed))
        Record("graph_create_end", effect, result, Read<uintptr_t>(effect, 0x218),
               Read<uintptr_t>(effect, 0x220), Read<uint32_t>(effect, 0x204));
    return result;
}
void (__fastcall* oMainReset)(void*) = nullptr;
void __fastcall MainReset(void* main)
{
    const CallerScope caller(LIFE_CALLER());
    RollbackUnit_ClearSnapshots();
    if constexpr (ROLLBACK_UNIT_LOG_ENABLED) {
        AcquireSRWLockExclusive(&g_lock);
        ++g_epoch;
        Push("main_reset_begin", nullptr, nullptr, uintptr_t(main), 0, 0, 0, false);
        ReleaseSRWLockExclusive(&g_lock);
    }
    oMainReset(main);
    RollbackUnit_Marker("main_reset_end", -1);
}
void PreSizeShotStorage(RollbackUnitSnapshot& storage)
{
    storage.shots.reserve(SpareShotRecords * 2);
    storage.spareShots.reserve(SpareShotRecords * 2);
    while (storage.spareShots.size() < SpareShotRecords) {
        ShotState& record = storage.spareShots.emplace_back();
        record.payload.resize(SpareShotPayload); // Zero-filled, so committed.
        record.payload.clear();
        record.spans.reserve(32);
        record.generations.reserve(ShotDomainCount);
    }
}
} // namespace

void RollbackUnit_DropSnapshot(int32_t frame)
{
    if constexpr (!ROLLBACK_UNIT_ENABLED) return;
    const unsigned slot = unsigned(Rollback_SlotIndex(frame));
    AcquireSRWLockExclusive(&g_lock);
    const auto* manifest = g_liveSnapshots[slot];
    DropShotGenerations(manifest, uint32_t(1) << slot);
    if (manifest && manifest->valid)
        Push("snapshot_drop", nullptr, nullptr, uint32_t(manifest->frame), slot, manifest->count(), 0, false);
    g_liveSnapshots[slot] = nullptr;
    for (auto& identity : ActiveIdentities()) {
        identity.snapshots &= ~(uint32_t(1) << slot);
        identity.dependencies &= ~(uint32_t(1) << slot);
    }
    ClearGraphLeases(uint32_t(1) << slot);
    g_clearedSlots |= uint32_t(1) << slot;
    ValidateActiveSlots();
    ReleaseSRWLockExclusive(&g_lock);
}

void RollbackUnit_SaveSnapshot(int32_t frame, std::shared_ptr<RollbackUnitSnapshot>& storage)
{
    RollbackUnitFailureScope failureScope("snapshot.capture", nullptr, 0, frame);
    if constexpr (!ROLLBACK_UNIT_ENABLED) return;
    if (!g_rollbackUnitEnabled.load(std::memory_order_relaxed)) return;
    const unsigned slot = unsigned(Rollback_SlotIndex(frame));
    // Stages nest inside save_lifetime, which reports only its own remainder.
    LagDiagnosticScope stage(LagMetric::SaveUnitMembers);
    UnitGuard unitGuard;
    ShotWorldGuard shotGuard;
    // Allocation/capacity is reused by the owning snapshot/history bank. A
    // frame jump must not overwrite a capture still indexed by another lease.
    if (!storage || std::any_of(std::begin(g_liveSnapshots), std::end(g_liveSnapshots),
        [&](auto* saved) { return saved == storage.get() && saved != g_liveSnapshots[slot]; }))
    {
        storage = std::make_shared<RollbackUnitSnapshot>();
        PreSizeEffectStorage(*storage, true);
        PreSizeShotStorage(*storage);
        PreSizeSchedulerLists(*storage);
        PrepareShotGenerationStorage();
    }
    AcquireSRWLockExclusive(&g_lock);
    const auto* previous = g_liveSnapshots[slot];
    DropShotGenerations(previous, uint32_t(1) << slot);
    auto& manifest = *storage;
    // Also supports replacing an already-saved same-frame observation atomically.
    if (previous && previous->valid)
        Push("snapshot_drop", nullptr, nullptr, uint32_t(previous->frame), slot, previous->count(), 0, false);
    g_liveSnapshots[slot] = storage.get();
    manifest.valid = false;
    manifest.captureId = ++g_nextSnapshotCapture;
    manifest.frame = frame;
    manifest.birthWatermark = g_nextId;
    manifest.members.clear();
    g_retentionOpen = true;
    // Production drops the slot first; then no lease bit for it remains, because
    // only this function sets them. Direct saves, same-frame replacement and ring
    // reuse still have a previous capture or uncleared bits, so they clear here.
    const bool cleared = !previous && (g_clearedSlots & (uint32_t(1) << slot));
    g_clearedSlots &= ~(uint32_t(1) << slot);
    if (!cleared) ClearGraphLeases(uint32_t(1) << slot);
    for (auto& identity : ActiveIdentities()) {
        if (!cleared) {
            identity.snapshots &= ~(uint32_t(1) << slot);
            identity.dependencies &= ~(uint32_t(1) << slot);
        }
        if (identity.occupancy != Occupancy::Live) continue;
        identity.snapshots |= uint32_t(1) << slot;
        manifest.members.push_back(identity);
    }
    stage.Finish(); // CaptureEffects times its own stages.
    CaptureEffects(manifest, unitGuard.manager);
    stage.Next(LagMetric::SaveUnitShotLeases);
    CaptureAttackSpaces(manifest, uint32_t(1) << slot);
    // Index iteration tolerates adoption appending members. Copy the identity
    // before leasing; native DTI/deleting dispatch runs outside the recorder lock.
    // Each shot finds its inline constraints by range in the sorted address list,
    // fetched at the first shot (including one adopted during this loop): most
    // frames have none, and the list covers every constraint in the game.
    const std::vector<void*>* constraintAddresses = nullptr;
    std::vector<Identity> drivenModels;
    for (size_t i = 0; unitGuard.manager && i < manifest.members.size(); ++i) {
        const Identity owner = manifest.members[i];
        if (owner.kind != Kind::Shot || owner.extent < ShotCpuCommonSize) continue;
        RollbackUnitFailureScope shotScope("shot.dependencies.capture", owner.object, owner.id, frame);
        if (!constraintAddresses) constraintAddresses = &SortedConstraints();
        VisitShotUnitReferences(owner.object, [&](size_t field, void* object) {
            // +13D8 is the unit the shot's last animation command created. The
            // game reads it straight after writing it and never clears it, so
            // it can name a unit freed since, and its memory can hold anything
            // now (a particle generator, 2026-12-17): adoption would read a
            // class out of it. Known units only, as in CollectDrivenModels.
            // The hit history targets (+14C0.. records, target at +8) are the
            // same: the game only compares them, owns none, and keeps a target
            // after it dies (a Vulcan Arrow record naming a freed unit whose
            // memory held vertex data, 0.6.106 report of 2026-12-18).
            const bool hitTarget = field >= 0x14C0 && field < 0x1DC0 && (field - 0x14C0) % 0x18 == 8;
            if ((field == 0x13D8 || hitTarget) && object && !Find(object, false)) return;
            LeaseUnitDependency(manifest, object, owner.object, owner.id, field, uint32_t(1) << slot, true);
        });
        VisitShotConstraintModels(owner, *constraintAddresses, [&](void* model) {
            LeaseUnitDependency(manifest, model, owner.object, owner.id, 0x78, uint32_t(1) << slot, true);
        });
        // The concrete tail is restored as bytes; retain every unit it names.
        if constexpr (SAVED_SHOT_RESTORE_ENABLED) VisitShotTailUnits(owner, [&](size_t field, void* object) {
            LeaseUnitDependency(manifest, object, owner.object, owner.id, field, uint32_t(1) << slot, true);
        });
        if constexpr (SAVED_SHOT_RESTORE_ENABLED) CollectDrivenModels(manifest, owner, uint32_t(1) << slot, drivenModels);
    }
    stage.Next(LagMetric::SaveUnitWorld);
    CaptureShotWorld(manifest, shotGuard.manager);
    const size_t shotCount = unitGuard.manager ? std::count_if(manifest.members.begin(), manifest.members.end(),
        [](const auto& saved) { return saved.kind == Kind::Shot; }) : 0;
    // Park records beyond this frame's count and bring parked ones back:
    // resize() would free and then regrow their buffers.
    while (manifest.shots.size() > shotCount) {
        manifest.spareShots.push_back(std::move(manifest.shots.back()));
        manifest.shots.pop_back();
    }
    while (manifest.shots.size() < shotCount) {
        if (manifest.spareShots.empty()) manifest.shots.emplace_back();
        else {
            manifest.shots.push_back(std::move(manifest.spareShots.back()));
            manifest.spareShots.pop_back();
        }
    }
    manifest.models.resize(drivenModels.size()); // Keeps each kept element's storage.
    ReleaseSRWLockExclusive(&g_lock);
    for (size_t i = 0; i < drivenModels.size(); ++i) CaptureDrivenModel(drivenModels[i], manifest.models[i]);
    // Reuse the snapshot-owned storage and copy each native CPU span once.
    // Dynamic DTI dispatch, when needed, stays outside the recorder lock.
    // Generation leases are taken whether or not the payload bytes are copied.
    size_t shotIndex = 0;
    for (const auto& identity : manifest.members) {
        if (!unitGuard.manager || identity.kind != Kind::Shot) continue;
        RollbackUnitFailureScope shotScope("shot.capture", identity.object, identity.id, frame);
        auto& saved = manifest.shots[shotIndex++];
        saved.id = identity.id;
        saved.spans.clear(); saved.payload.clear();
        saved.generations.clear();
        stage.Next(LagMetric::SaveUnitShotCopy); // One sample per shot from here.
        // A new record: one allocation for the body and its model buffers
        // instead of regrowing through every append.
        if (!saved.payload.capacity()) {
            saved.payload.reserve(size_t(identity.extent) * 3 + 0x4000);
            saved.spans.reserve(32);
        }
        const bool body = VisitShotMemory(identity,
            [](void* context, const char* name, const void* address, uint64_t ownerSlot,
               uint64_t vtable, const void* bytes, size_t size) {
                auto& saved = *static_cast<ShotState*>(context);
                saved.spans.push_back({name,
                    {const_cast<void*>(address), uint32_t(size), uint32_t(saved.payload.size())}, ownerSlot, vtable});
                saved.spans.back().kind = ShotSpanKindOf(name);
                const auto* data = static_cast<const uint8_t*>(bytes);
                saved.payload.insert(saved.payload.end(), data, data + size);
            }, &saved);
        stage.Next(LagMetric::SaveUnitGenerations);
        if (body) CaptureShotGenerations(identity, uint32_t(1) << slot, saved);
    }
    stage.Next(LagMetric::SaveUnitConstraints);
    if (g_lagDiagnosticsMayBeEnabled.load(std::memory_order_relaxed)) {
        uint64_t shotBytes = 0, modelBytes = 0;
        for (size_t i = 0; i < shotIndex; ++i) shotBytes += manifest.shots[i].payload.size();
        for (const auto& model : manifest.models) modelBytes += model.payload.size();
        LagDiagnostics_Count(LagEvent::ShotPayloadBytes, shotBytes);
        LagDiagnostics_Count(LagEvent::ModelPayloadBytes, modelBytes);
        // Graph spans plus the fixed root image of each saved effect.
        LagDiagnostics_Count(LagEvent::EffectPayloadBytes,
            manifest.payloadBytes() + manifest.effectCount() * sizeof(EffectState::root));
    }
    CaptureShotConstraints(manifest);
    stage.Finish();
    AcquireSRWLockExclusive(&g_lock);
    manifest.birthWatermark = g_nextId; // Include pre-existing owners adopted during capture.
    manifest.valid = true;
    ValidateActiveSlots();
    Push("snapshot_manifest", nullptr, nullptr, uint32_t(frame), slot, manifest.count(),
         g_registryMisses || g_untracked || g_reusedLive || g_dropped, false);
    ReleaseSRWLockExclusive(&g_lock);
}

RollbackUnitSnapshotCounts RollbackUnit_VisitSnapshot(int32_t frame, const RollbackUnitSnapshot* snapshot,
    bool observeShots, RollbackUnitSnapshotVisitor visitor, void* context)
{
    RollbackUnitSnapshotCounts counts;
    if (!visitor || frame < 0) return counts;
    UnitGuard unitGuard;
    std::vector<Identity> shots;
    AcquireSRWLockExclusive(&g_lock);
    const bool available = snapshot && snapshot->valid && snapshot->frame == frame;
    const int64_t capture[] = {frame, available ? 1 : 0,
        observeShots ? int64_t(int32_t(g_context.load(std::memory_order_relaxed) >> 1)) : -1};
    visitor(context, "diagnostic.lifetime", nullptr, 0, 0, capture, sizeof(capture));
    std::vector<const EffectState*> effects;
    for (size_t i = 0; available && i < snapshot->effectCount(); ++i) effects.push_back(&snapshot->effects[i]);
    std::sort(effects.begin(), effects.end(), [](auto a, auto b) { return a->id < b->id; });
    for (const auto* saved : effects) {
        char name[64];
        std::snprintf(name, sizeof(name), "lifetime.effect.%llu.root", (unsigned long long)saved->id);
        visitor(context, name, saved->object, 0, Read<uint64_t>(saved->root, 0),
                saved->root, sizeof(saved->root));
        for (size_t i = 0; i < saved->spanCount; ++i) {
            const auto& span = snapshot->spans[saved->spanBegin + i];
            std::snprintf(name, sizeof(name), "lifetime.effect.%llu.graph.%zu",
                          (unsigned long long)saved->id, i);
            visitor(context, name, span.address, 0, 0,
                    snapshot->payload.data() + span.offset, span.size);
        }
        ++counts.effects;
    }
    for (size_t i = 0; available && i < snapshot->count(); ++i) {
        const auto& saved = snapshot->members[i];
        if (saved.kind != Kind::Shot) continue;
        char name[64];
        std::snprintf(name, sizeof(name), "lifetime.shot.%llu.identity", (unsigned long long)saved.id);
        const uint64_t metadata[] = {saved.id, saved.revision, uint64_t(saved.occupancy), saved.birthVtable};
        visitor(context, name, nullptr, 0, saved.birthVtable, metadata, sizeof(metadata));
        ++counts.shots;
    }
    if (available) for (const auto& shot : snapshot->shots) {
        for (const auto& span : shot.spans) {
            char name[64];
            if (span.element != UINT32_MAX)
                std::snprintf(name, sizeof(name), "lifetime.shot.%llu.%s.%u.%u",
                    (unsigned long long)shot.id, span.name, unsigned(span.group), span.element);
            else if (span.group != UINT16_MAX)
                std::snprintf(name, sizeof(name), "lifetime.shot.%llu.%s.%u",
                    (unsigned long long)shot.id, span.name, unsigned(span.group));
            else std::snprintf(name, sizeof(name), "lifetime.shot.%llu.%s",
                    (unsigned long long)shot.id, span.name);
            visitor(context, name, span.memory.address, span.ownerSlot, span.vtable,
                    shot.payload.data() + span.memory.offset, span.memory.size);
        }
    }
    if (available && (!snapshot->constraints.empty() || !snapshot->constraintsComplete)) {
        const uint64_t metadata[] = {uint64_t(snapshot->constraintsComplete), snapshot->constraints.size()};
        visitor(context, "diagnostic.lifetime.constraints", nullptr, 0, 0, metadata, sizeof(metadata));
    }
    if (available) for (const auto& node : snapshot->constraints) {
        char name[64];
        std::snprintf(name, sizeof(name), "lifetime.constraint.%llu.common", (unsigned long long)node.construction);
        visitor(context, name, node.object, 0, Read<uintptr_t>(node.image, 0), node.image, sizeof(node.image));
    }
    if (observeShots)
        for (const auto& saved : ActiveIdentities())
            if (saved.kind == Kind::Shot && (saved.occupancy == Occupancy::Live ||
                saved.occupancy == Occupancy::Quarantined)) shots.push_back(saved);
    ReleaseSRWLockExclusive(&g_lock);

    // Native DTI virtual dispatch must be outside the recorder lock. The unit
    // fence keeps the observed owners intact during this dump-time copy.
    std::sort(shots.begin(), shots.end(), [](const auto& a, const auto& b) { return a.id < b.id; });
    for (const auto& shot : shots) {
        const auto dti = shot.dti ? shot.dti : GetObjectDti(uint64_t(shot.object));
        const size_t size = shot.extent ? shot.extent : DecodeDtiSize(dti);
        const uint64_t metadata[] = {shot.id, shot.revision, uint64_t(shot.occupancy), dti, size};
        char name[64];
        std::snprintf(name, sizeof(name), "observed.shot.%llu.identity", (unsigned long long)shot.id);
        visitor(context, name, nullptr, 0, shot.birthVtable, metadata, sizeof(metadata));
        struct Observation {
            uint64_t id;
            RollbackUnitSnapshotVisitor visitor;
            void* context;
        } observation{shot.id, visitor, context};
        if (VisitShotMemory(shot,
            [](void* context, const char* suffix, const void* address, uint64_t ownerSlot,
               uint64_t vtable, const void* bytes, size_t size) {
                const auto& out = *static_cast<const Observation*>(context);
                char name[64];
                std::snprintf(name, sizeof(name), "observed.shot.%llu.%s",
                              (unsigned long long)out.id, suffix);
                out.visitor(out.context, name, address, ownerSlot, vtable, bytes, size);
            }, &observation)) ++counts.shotModels;
    }
    return counts;
}

void RollbackUnit_WaitForRenderWorker()
{
    void* render = Read<void*>((void*)_addr(0x140E179A8), 0);
    // A paced endFrame can carry a render worker into the next input hook.
    // Only the latched threaded path is passive; inline sync plays draw lists.
    if (render && Read<uint8_t>(render, 0x38) && Read<uint8_t>(render, 0x3E))
        ((void(__fastcall*)(void*))_addr(0x140541030))(render);
}

// TEMPORARY (2026-12-17): remove with generator_tail_watch.cpp.
// Every live effect, owned by a snapshot or not: the report of 2026-12-17
// (0.6.106, a spectator catching up) had the bad tail in an effect no snapshot
// held, which is not rewound and not ticked in replayed frames, and the walk
// that took only owned graphs never looked at it.
void RollbackUnit_CheckGeneratorTails(const char* where)
{
    if constexpr (!ROLLBACK_UNIT_ENABLED) return;
    if (!g_rollbackUnitEnabled.load(std::memory_order_relaxed)) return;
    LagDiagnosticScope diagnostic(LagMetric::GeneratorTailCheck);
    if (!TryAcquireSRWLockExclusive(&g_lock)) { GeneratorTailWatch_LookSkipped(); return; }
    for (auto& identity : ActiveIdentities()) {
        if (identity.occupancy != Occupancy::Live || identity.kind != Kind::Effect) continue;
        GeneratorTailWatch_CheckEffect(where, identity.object);
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void RollbackUnit_CheckSnapshot(int32_t frame)
{
    if constexpr (!ROLLBACK_UNIT_ENABLED || !ROLLBACK_UNIT_LOG_ENABLED) return;
    if (!g_recording.load(std::memory_order_relaxed)) return;
    const unsigned slot = unsigned(Rollback_SlotIndex(frame));
    AcquireSRWLockExclusive(&g_lock);
    const auto* snapshot = g_liveSnapshots[slot];
    if (!snapshot || !snapshot->valid || snapshot->frame != frame) {
        Push("snapshot_manifest_absent", nullptr, nullptr, uint32_t(frame), slot, 0, 0, false);
    } else {
        const auto& manifest = *snapshot;
        size_t missing = 0, changed = 0, held = 0, samples = 0;
        for (size_t i = 0; i < manifest.count(); ++i) {
            const Identity& saved = manifest.members[i];
            const Identity* current = Find(saved.object, false);
            const bool gone = !current || current->id != saved.id;
            const bool revised = !gone && current->revision != saved.revision;
            held += !gone && current->occupancy == Occupancy::Quarantined;
            missing += gone;
            changed += revised;
            if ((gone || revised) && samples++ < 16)
                Push(gone ? "snapshot_identity_missing" : "snapshot_identity_changed", &saved,
                     saved.object, uint32_t(frame), current ? current->id : 0,
                     saved.revision, current ? current->revision : 0, false);
        }
        Push("snapshot_manifest_check", nullptr, nullptr, uint32_t(frame), manifest.count(), missing, changed, false);
        if (held)
            Push("quarantine_restore_pending", nullptr, nullptr, uint32_t(frame), held, 0, 0, false);
    }
    ReleaseSRWLockExclusive(&g_lock);
}

// Effects left on live time by the last restore: alive before its snapshot and
// not in it. Game thread only.
static std::vector<void*> g_liveTimeEffects;

bool RollbackUnit_IsLiveTimeEffect(void* effect)
{
    for (void* entry : g_liveTimeEffects)
        if (entry == effect) return true;
    return false;
}

void RollbackUnit_RestoreEffects(int32_t frame)
{
    g_liveTimeEffects.clear();
    RollbackUnitFailureScope failureScope("effects.restore", nullptr, 0, frame);
    if constexpr (!ROLLBACK_UNIT_ENABLED || !EMPTY_EFFECT_QUARANTINE_ENABLED ||
                  !EFFECT_RESTORE_ENABLED) return;
    if (!g_rollbackUnitEnabled.load(std::memory_order_relaxed)) return;
    UnitGuard unitGuard;
    AcquireSRWLockExclusive(&g_lock);
    const unsigned slot = unsigned(Rollback_SlotIndex(frame));
    const auto* snapshot = g_liveSnapshots[slot];
    const auto& manifest = *snapshot;
    const size_t count = manifest.effectCount();
    // Sized by the snapshot: the effect count is whatever the frame held.
    // Restore-fence scratch, reused across restores.
    static std::vector<Identity*> identities, spaces, models;
    static std::vector<uint8_t> wasHeld;
    static std::vector<void*> releasedResources;
    identities.assign(count, nullptr); wasHeld.assign(count, 0); releasedResources.assign(count, nullptr);
    size_t held = 0;
    const uint64_t tag = ++g_restoreTag;
    const uint32_t categories = Read<uint32_t>(unitGuard.manager, 0xC38);
    for (size_t i = 0; i < count; ++i) {
        const auto& saved = manifest.effects[i];
        Identity* current = Find(saved.object, false);
        LIFE_REQUIRE(current && current->id == saved.id &&
            (current->snapshots & (uint32_t(1) << slot)) &&
            !(current->occupancy != Occupancy::Live && current->occupancy != Occupancy::Quarantined));
        if (saved.graph >= 0) {
            // Ownership, checked before anything is written: the generation this
            // snapshot leased has not expired or been replaced in its slot, and
            // every span to be copied is one of that generation's allocations.
            LIFE_REQUIRE(size_t(saved.graph) < GenerationCapacity);
            const auto& graph = g_generations[saved.graph];
            LIFE_REQUIRE(graph.id == saved.generation && graph.ownerId == saved.id &&
                (graph.snapshots & (uint32_t(1) << slot)) &&
                graph.spanCount == saved.spanCount && saved.spanBegin <= manifest.spanCount() &&
                saved.spanCount <= manifest.spanCount() - saved.spanBegin);
            for (size_t j = 0; j < saved.spanCount; ++j) {
                const auto& span = manifest.spans[saved.spanBegin + j];
                LIFE_REQUIRE(Body(graph).spans[j].address == span.address && Body(graph).spans[j].size == span.size &&
                    span.offset <= manifest.payloadBytes() && span.size <= manifest.payloadBytes() - span.offset);
            }
            if (current->graph < 0 && (Read<void*>(saved.object, 0x218) ||
                Read<void*>(saved.object, 0x220) || Read<void*>(saved.object, 0x228))) {
                // No generation owns this newer graph. Dispose it normally,
                // rather than allocating a generation merely to throw it away.
                ReleaseSRWLockExclusive(&g_lock);
                oReleaseGraph(saved.object);
                AcquireSRWLockExclusive(&g_lock);
            }
        }
        identities[i] = current;
        current->restoreTag = tag;
        wasHeld[i] = current->occupancy == Occupancy::Quarantined;
        held += wasHeld[i];
    }
    // Attack spaces join the same transaction: tagged as captured, they regain
    // their saved scheduler position below, including one that died since.
    spaces.assign(manifest.attackSpaces.size(), nullptr);
    for (size_t i = 0; i < spaces.size(); ++i) {
        const auto& saved = manifest.attackSpaces[i];
        Identity* current = Find(saved.object, false);
        // The saved state goes to this address: it must still be the unit that
        // was saved, held by this snapshot, as for the effects above.
        LIFE_REQUIRE(current && current->id == saved.id && (current->snapshots & (uint32_t(1) << slot)) &&
            !(current->occupancy != Occupancy::Live && current->occupancy != Occupancy::Quarantined) &&
            Read<uintptr_t>(saved.object, 0) == saved.vtable && manifest.action &&
            Read<void*>((void*)_addr(0x140D47E68), 0) == manifest.action);
        spaces[i] = current;
        current->restoreTag = tag;
    }
    models.assign(manifest.models.size(), nullptr);
    for (size_t i = 0; i < models.size(); ++i) {
        const auto& saved = manifest.models[i];
        Identity* current = Find(saved.object, false);
        LIFE_REQUIRE(current && current->id == saved.id && (current->snapshots & (uint32_t(1) << slot)) &&
            !(current->occupancy != Occupancy::Live && current->occupancy != Occupancy::Quarantined) &&
            Read<uintptr_t>(saved.object, 0) == saved.vtable && current->extent == saved.extent);
        models[i] = current;
        current->restoreTag = tag;
        current->abandonedModel = false;
    }
    // Membership is state to restore, not a requirement that live masks match.
    // Keep native array storage, retain non-participating units, and restore the
    // captured members in their saved group order without registration callbacks.
    uint64_t affectedGroups = 0;
    for (size_t i = 0; i < count; ++i)
        affectedGroups |= manifest.effects[i].groups | Read<uint64_t>(manifest.effects[i].object, 0x30);
    for (const auto& saved : manifest.attackSpaces)
        affectedGroups |= saved.groups | Read<uint64_t>(saved.object, 0x30);
    for (const auto& saved : manifest.models)
        affectedGroups |= saved.groups | Read<uint64_t>(saved.object, 0x30);
    const auto isCaptured = [&](void* object) {
        const Identity* identity = Find(object, false);
        return identity && identity->restoreTag == tag;
    };
    static std::vector<void*> abandonedChildren;
    abandonedChildren.clear();
    // Remove the abandoned branch without running kill callbacks against the
    // restored characters. Other snapshots may still own these exact objects.
    for (auto& identity : ActiveIdentities()) {
        if (identity.occupancy != Occupancy::Live || identity.restoreTag == tag) continue;
        // Stage-owned effects are not captured or replayed; the stage, which
        // does not run in resim either, still owns them.
        if (identity.kind == Kind::Effect && IsStageOwnedEffect((uint64_t)identity.object)) continue;
        // An attack space first seen after this snapshot belongs to the abandoned
        // branch too; the replay creates its own. Its children are retired here.
        const bool futureSpace = identity.kind == Kind::Unit && (identity.abandonedModel ||
            (identity.id > manifest.birthWatermark &&
             (IsAttackSpace(identity.object) || IsKirigakureScreen(identity.object))));
        // An effect born after this snapshot belongs to the abandoned branch as
        // well, whatever its graph: the replay creates its own. Whether a
        // snapshot could rewind the graph does not matter for one that is only
        // removed, and asking that left every effect with a light, a model or
        // another child unit on screen (a hit mark has a light: after a
        // mispredicted hit it played on next to the block mark of the replay).
        // The exact uGameEffect class, which collection destroys through that
        // class's deleting destructor, or one driven by a shot withdrawn here.
        const bool futureEffect = identity.kind == Kind::Effect && identity.id > manifest.birthWatermark &&
            (identity.abandonedModel || Read<uintptr_t>(identity.object, 0) == uintptr_t(_addr(0x140A8E180)));
        identity.abandonedModel = false;
        if (!futureSpace && !futureEffect && (identity.kind != Kind::Effect || !identity.restoreOwned)) {
            // An effect the snapshot could not take (OwnedEffectGraph) that was
            // there before it: it is not rewound, so the replay must not age
            // it again (RollbackUnit_IsLiveTimeEffect).
            if (identity.kind == Kind::Effect && identity.id <= manifest.birthWatermark)
                g_liveTimeEffects.push_back(identity.object);
            continue;
        }
        // It is destroyed at collection, after its particles' children are gone:
        // they are retired below, as native deletion would do now.
        if (identity.kind == Kind::Effect) AppendParticlesWithChildren(identity.object, abandonedChildren);
        affectedGroups |= Read<uint64_t>(identity.object, 0x30);
        identity.occupancy = Occupancy::Quarantined;
        ++g_quarantined;
        Write(identity.object, 0x30, uint64_t(0));
        Write(identity.object, 0x10, (Read<uint32_t>(identity.object, 0x10) & ~0x3FFu) | 0x3F8u);
        Push("quarantine_hold", &identity, identity.object, identity.snapshots, g_quarantined,
             Read<uint16_t>(identity.object, 0x204), 1, false);
    }
    const auto omitted = [&](void* object) {
        const Identity* identity = Find(object, false);
        return identity && (identity->restoreTag == tag || identity->occupancy == Occupancy::Quarantined);
    };
    const auto reconcile = [&](const std::vector<void*>& saved, std::vector<void*>& entries) {
        entries.clear();
        // Unchanged list (every foreign-only category and group): each saved
        // entry is still live and nothing else is, so the result is that list.
        if (saved == g_membershipLive) { entries = saved; return; }
        g_membershipOrder = g_membershipLive;
        std::sort(g_membershipLive.begin(), g_membershipLive.end(), std::less<void*>{});
        for (void* unit : saved) {
            if (isCaptured(unit) || std::binary_search(g_membershipLive.begin(), g_membershipLive.end(),
                                                      unit, std::less<void*>{})) entries.push_back(unit);
        }
        // Only current foreign addresses are safe to use. Preserve new foreign
        // entries in their native order, following the restored saved cohort.
        g_membershipSaved = entries;
        std::sort(g_membershipSaved.begin(), g_membershipSaved.end(), std::less<void*>{});
        for (void* unit : g_membershipOrder)
            if (!std::binary_search(g_membershipSaved.begin(), g_membershipSaved.end(), unit,
                                    std::less<void*>{})) entries.push_back(unit);
    };
    for (uint32_t category = 0; category < categories; ++category) {
        auto& entries = g_primaryScratch[category];
        entries.clear();
        g_membershipLive.clear();
        for (void* unit = Read<void*>(unitGuard.manager, 0x50 + category * 0x30); unit;) {
            void* next = Read<void*>(unit, 0x18);
            if (!omitted(unit)) g_membershipLive.push_back(unit);
            else { Write(unit, 0x18, (void*)nullptr); Write(unit, 0x20, (void*)nullptr); }
            unit = next;
        }
        reconcile(manifest.primary[category], entries);
    }
    if (affectedGroups) {
        const uint32_t groups = Read<uint32_t>(unitGuard.manager, 0x1840);
        // Native allocation preparation precedes commit, outside the recorder lock.
        for (uint32_t group = 0; group < groups; ++group) {
            if (!(affectedGroups & (uint64_t(1) << group))) continue;
            void* descriptor = static_cast<uint8_t*>(unitGuard.manager) + 0xC40 + group * 0x30;
            const uint32_t size = Read<uint32_t>(descriptor, 0x18);
            void* data = Read<void*>(descriptor, 0x28);
            auto& entries = g_groupScratch[group];
            g_membershipLive.clear();
            for (uint32_t j = 0; j < size; ++j) {
                void* unit = Read<void*>(data, size_t(j) * 8);
                if (!omitted(unit)) g_membershipLive.push_back(unit);
            }
            reconcile(manifest.groups[group], entries);
            if (entries.size() > Read<uint32_t>(descriptor, 0x1C)) {
                using ExtendArray = void(__fastcall*)(void*, uint32_t);
                ReleaseSRWLockExclusive(&g_lock);
                ((ExtendArray)_addr(0x140011660))(static_cast<uint8_t*>(descriptor) + 0x10,
                    (uint32_t(entries.size()) + 31) & ~31u);
                AcquireSRWLockExclusive(&g_lock);
            }
        }
    }
    // No native callback, allocator or destructor is invoked in the commit phase.
    for (size_t i = 0; i < count; ++i) {
        const auto& saved = manifest.effects[i];
        if (saved.graph >= 0) {
            auto& graph = g_generations[saved.graph];
            if (identities[i]->resourceReference != graph.reference ||
                (graph.reference < 0 && Read<void*>(saved.object, 0x108) != graph.resource)) {
                if (identities[i]->resourceReference >= 0) TransferOwnerResource(*identities[i]);
                else releasedResources[i] = Read<void*>(saved.object, 0x108);
                if (graph.reference >= 0) {
                    auto& reference = g_resourceReferences[graph.reference];
                    reference.onOwner = true;
                }
                identities[i]->resourceReference = graph.reference;
                Push("graph_resource_transfer", identities[i], saved.object, graph.reference, 1, 0, 0, false);
            }
            if (identities[i]->graph != saved.graph) {
                if (identities[i]->graph >= 0) DetachGraph(*identities[i]);
                g_generations[saved.graph].attached = true;
                identities[i]->graph = saved.graph;
            }
            // The same payload commit runs for linked and quarantined identities.
            // DIAGNOSTIC: see GeneratorTailIsSound. Generators are found as
            // at capture, following the saved copies' own next-node links.
            void* generator = Read<void*>(saved.root, 0x218);
            for (size_t j = 0; j < saved.spanCount; ++j) {
                const auto& span = manifest.spans[saved.spanBegin + j];
                // The saved copy was sound when captured, so a bad one was
                // written over since. A bad live generator is only logged:
                // this copy replaces it.
                const uint8_t* image = manifest.payload.data() + span.offset;
                if (generator && span.address == generator) {
                    generator = Read<void*>(image, 0x18);
                    if (!GeneratorTailIsSound(image))
                        GeneratorTailFailed("generator tail is not a pointer in the saved copy at restore",
                            image, span.address, saved.object, saved.id, manifest.frame, saved.generation, j);
                    static uint32_t logged = 0;
                    if (!GeneratorTailIsSound(span.address) && logged < 16) {
                        ++logged;
                        HookLog("RollbackUnit: generator %p of effect %p id=%llu had +210=%llX +218=%llX before "
                                "the restore of frame %d replaced it (vtable %llX, saved +210=%llX +218=%llX)\n",
                                span.address, saved.object, (unsigned long long)saved.id,
                                (unsigned long long)Read<uintptr_t>(span.address, 0x210),
                                (unsigned long long)Read<uintptr_t>(span.address, 0x218), manifest.frame,
                                (unsigned long long)Read<uintptr_t>(span.address, 0),
                                (unsigned long long)Read<uintptr_t>(image, 0x210),
                                (unsigned long long)Read<uintptr_t>(image, 0x218));
                    }
                }
                std::memcpy(span.address, manifest.payload.data() + span.offset, span.size);
            }
            CopyFixed<0x280>(static_cast<uint8_t*>(saved.object) + 0x40, saved.root + 0x40);
        }
        std::memcpy(static_cast<uint8_t*>(saved.object) + 8, saved.control, sizeof(saved.control));
        Write(saved.object, 0x28, saved.deltaTime);
        Write(saved.object, 0x30, saved.groups);
        if (wasHeld[i]) {
            --g_quarantined; identities[i]->occupancy = Occupancy::Live;
        }
    }
    // A kill order queued on the abandoned branch must not fire on this one,
    // and one pending at the snapshot must still fire. The other bits are live.
    if (manifest.effectManager && Read<void*>((void*)_addr(EffectManagerGlobal), 0) == manifest.effectManager) {
        const uint32_t live = Read<uint32_t>(manifest.effectManager, EffectKillOrderOffset);
        Write(manifest.effectManager, EffectKillOrderOffset, (live & ~EffectKillOrderMask) | manifest.effectKillOrder);
    }
    for (size_t i = 0; i < spaces.size(); ++i) {
        const auto& saved = manifest.attackSpaces[i];
        const bool revived = spaces[i]->occupancy == Occupancy::Quarantined;
        std::memcpy(static_cast<uint8_t*>(saved.object) + 8, saved.control, sizeof(saved.control));
        Write(saved.object, 0x28, saved.deltaTime);
        Write(saved.object, 0x30, saved.groups);
        std::memcpy(static_cast<uint8_t*>(saved.object) + AttackSpaceStateOffset, saved.state, saved.stateSize);
        // sAction's phase flags came back with its region; give it the same object.
        if (saved.actionSlot != NoActionSlot)
            Write(manifest.action, ActionAttackSpaceFields[saved.actionSlot], saved.object);
        if (revived) { --g_quarantined; spaces[i]->occupancy = Occupancy::Live; }
        Push("attack_space_restored", spaces[i], saved.object, uint32_t(frame), revived,
             Read<uint32_t>(saved.state, 0x1D0C - AttackSpaceStateOffset), 0, false);
    }
    for (size_t i = 0; i < models.size(); ++i) {
        const auto& saved = manifest.models[i];
        const bool revived = models[i]->occupancy == Occupancy::Quarantined;
        const bool animation = RestoreDrivenModel(saved, uint32_t(1) << slot);
        if (revived) { --g_quarantined; models[i]->occupancy = Occupancy::Live; }
        Push("model_restored", models[i], saved.object, uint32_t(frame), revived, animation,
             Read<uint32_t>(saved.object, 0x1CF8), false);
    }
    if constexpr (ROLLBACK_UNIT_LOG_ENABLED) for (size_t i = 0; i < count; ++i) {
        const auto& saved = manifest.effects[i];
        Push("retiring_state_restored", identities[i], saved.object, uint32_t(frame), wasHeld[i],
              saved.category, Read<uint32_t>(saved.object, 0x10) & 7, true);
        if (saved.graph >= 0) {
            size_t bytes = 0;
            for (size_t j = 0; j < saved.spanCount; ++j) {
                const auto& span = manifest.spans[saved.spanBegin + j];
                bytes += span.size;
            }
            Push("effect_payload_restored", identities[i], saved.object,
                 uint32_t(frame), bytes, wasHeld[i], 1, false);
        }
    }
    for (uint32_t category = 0; category < categories; ++category) {
        const auto& entries = g_primaryScratch[category];
        void* line = static_cast<uint8_t*>(unitGuard.manager) + 0x50 + category * 0x30;
        Write(line, 0, entries.empty() ? nullptr : entries.front());
        Write(line, 8, entries.empty() ? nullptr : entries.back());
        for (size_t i = 0; i < entries.size(); ++i) {
            Write(entries[i], 0x20, i ? entries[i - 1] : nullptr);
            Write(entries[i], 0x18, i + 1 < entries.size() ? entries[i + 1] : nullptr);
        }
    }
    for (uint32_t group = 0; group < 64; ++group) {
        if (!(affectedGroups & (uint64_t(1) << group))) continue;
        void* descriptor = static_cast<uint8_t*>(unitGuard.manager) + 0xC40 + group * 0x30;
        const auto& entries = g_groupScratch[group];
        if (!entries.empty()) std::memcpy(Read<void*>(descriptor, 0x28), entries.data(), entries.size() * sizeof(void*));
        Write(descriptor, 0x18, uint32_t(entries.size()));
    }
    Push("retiring_restore_applied", nullptr, nullptr, uint32_t(frame), count, held, 0, false);
    ValidateActiveSlots();
    ReleaseSRWLockExclusive(&g_lock);
    // The tracked effects as the snapshot had them. Left as the abandoned
    // frames made it, an effect a script there had ended and replaced came
    // back with this restore but not into the array: the same script, played
    // again, then ended nothing, and that effect stayed for good, frozen with
    // the hyper (seen 2026-12-16, doc/desync_repro.md). Only what this restore
    // brought back goes in; the array owns nothing, so emptying it frees nothing.
    if (manifest.effectManager && Read<void*>((void*)_addr(EffectManagerGlobal), 0) == manifest.effectManager) {
        void* tracked = static_cast<uint8_t*>(manifest.effectManager) + EffectTrackedArrayOffset;
        Write(tracked, 8, uint32_t(0));
        for (void* wanted : manifest.effectTracked) {
            bool restored = false;
            for (size_t i = 0; i < count && !restored; ++i) restored = manifest.effects[i].object == wanted;
            for (size_t i = 0; i < manifest.models.size() && !restored; ++i)
                restored = manifest.models[i].object == wanted;
            if (restored) ((void(__fastcall*)(void*, void*))_addr(MtArrayAdd))(tracked, wanted);
        }
    }
    for (size_t i = 0; i < count; ++i)
        if (releasedResources[i]) releaseResourceRef(releasedResources[i]);
    RetireHeldParticleChildren(abandonedChildren);
}

void* RollbackUnit_ResolveUnitReference(int32_t frame, void* saved, void* live)
{
    if constexpr (!ROLLBACK_UNIT_ENABLED) return live;
    if (saved == live || !g_rollbackUnitEnabled.load(std::memory_order_relaxed)) return live;
    const unsigned slot = unsigned(Rollback_SlotIndex(frame));
    void* result = live;
    AcquireSRWLockExclusive(&g_lock);
    const auto* manifest = g_liveSnapshots[slot];
    // A unit of that snapshot that is live again, rewound in place.
    const auto rewound = [&](void* unit) {
        if (!unit || !manifest || !manifest->valid || manifest->frame != frame) return false;
        const Identity* current = Find(unit, false);
        return current && current->occupancy == Occupancy::Live &&
            std::any_of(manifest->members.begin(), manifest->members.end(), [&](const Identity& member) {
                return member.object == unit && member.id == current->id;
            });
    };
    if (rewound(saved)) result = saved;
    else if (live) {
        // The abandoned branch's unit: withdrawn or held, no longer simulating.
        const Identity* current = Find(live, false);
        if (current && current->occupancy != Occupancy::Live) result = nullptr;
        // The slot was empty in the snapshot and the abandoned branch filled it
        // with a unit that is rewound too. The replay fills it again; left set,
        // a shot whose setup retires the slot's occupant before taking it
        // (Rocket's ground oil, +6920) retires itself (desync of 2026-12-04).
        else if (!saved && rewound(live)) result = nullptr;
    }
    ReleaseSRWLockExclusive(&g_lock);
    return result;
}

void RollbackUnit_ClearSnapshots()
{
    if constexpr (!ROLLBACK_UNIT_ENABLED) return;
    AcquireSRWLockExclusive(&g_lock);
    g_retentionOpen = false;
    for (const auto* saved : g_liveSnapshots) DropShotGenerations(saved, UINT32_MAX);
    std::fill(std::begin(g_liveSnapshots), std::end(g_liveSnapshots), nullptr);
    for (auto& identity : ActiveIdentities()) identity.snapshots = identity.dependencies = 0;
    ClearGraphLeases(UINT32_MAX);
    g_clearedSlots = UINT32_MAX >> (32 - ROLLBACK_SLOTS);
    ValidateActiveSlots();
    Push("snapshot_manifests_clear", nullptr, nullptr, 0, 0, 0, 0, false);
    ReleaseSRWLockExclusive(&g_lock);
    CollectGraphGenerations();
    CollectShotGenerations();
    CollectQuarantine();
}

void RollbackUnit_SetFrame(int32_t frame, bool resimulating)
{
    if constexpr (ROLLBACK_UNIT_ENABLED)
        g_context.store((uint64_t(uint32_t(frame)) << 1) | uint64_t(resimulating), std::memory_order_relaxed);
}

void RollbackUnit_Marker(const char* event, int32_t frame)
{
    if constexpr (!ROLLBACK_UNIT_ENABLED || !ROLLBACK_UNIT_LOG_ENABLED) return;
    if (!g_recording.load(std::memory_order_relaxed)) return;
    AcquireSRWLockExclusive(&g_lock);
    Push(event, nullptr, nullptr, uint32_t(frame), 0, 0, 0, false);
    ReleaseSRWLockExclusive(&g_lock);
}

bool RollbackUnit_FinishCapture()
{
    if constexpr (!ROLLBACK_UNIT_ENABLED) return true;
    AcquireSRWLockExclusive(&g_lock);
    const bool complete = !g_rollbackUnitEnabled.load(std::memory_order_relaxed) &&
        g_quarantined == 0 && g_count == 0;
    ReleaseSRWLockExclusive(&g_lock);
    if (!complete) g_finishRequested.store(true, std::memory_order_release);
    return complete;
}

void RollbackUnit_WritePending(FILE* file)
{
    if constexpr (!ROLLBACK_UNIT_ENABLED || !ROLLBACK_UNIT_LOG_ENABLED) return;
    if (!file) return;
    if (!TryAcquireSRWLockExclusive(&g_lock)) {
        std::fprintf(file, "lifetime pending: trace lock busy\n");
        return;
    }
    Event events[64];
    const size_t pending = g_count;
    const size_t count = std::min(pending, std::size(events));
    for (size_t i = 0; i < count; ++i)
        events[i] = g_events[(g_read + pending - count + i) % EventCapacity];
    ReleaseSRWLockExclusive(&g_lock);
    std::fprintf(file, "lifetime pending: total=%zu shown=%zu\n", pending, count);
    const auto u = [](uint64_t value) { return static_cast<unsigned long long>(value); };
    for (size_t i = 0; i < count; ++i) {
        const Event& e = events[i];
        std::fprintf(file, "LIFE_PENDING seq=%llu frame=%d resim=%u event=%s id=%llu kind=%s "
                     "obj=0x%llX birthvt=0x%llX flags=0x%X caller=0x%llX snapshots=0x%X "
                     "a=0x%llX b=0x%llX c=0x%llX d=0x%llX\n",
                     u(e.sequence), int32_t(e.context >> 1), unsigned(e.context & 1), e.name, u(e.id),
                     e.id ? (e.kind == Kind::Shot ? "shot" : (e.kind == Kind::Effect ? "effect" : "unit")) : "none",
                     u(e.object), u(e.birthVtable), e.flags, u(e.caller), e.snapshots,
                     u(e.a), u(e.b), u(e.c), u(e.d));
    }
}

bool RollbackUnit_GetFailureScope(const char** phase, uintptr_t* object, uint64_t* id, int32_t* frame)
{
    const RollbackUnitFailureContext& context = g_failureContext;
    if (!std::strcmp(context.phase, "none")) return false;
    *phase = context.phase;
    *object = uintptr_t(context.object);
    *id = context.id;
    *frame = context.targetFrame;
    return true;
}

void RollbackUnit_DescribeAddress(FILE* file, const char* label, uintptr_t address)
{
    if constexpr (!ROLLBACK_UNIT_ENABLED) return;
    if (!file || !g_rollbackUnitEnabled.load(std::memory_order_relaxed)) return;
    if (!TryAcquireSRWLockExclusive(&g_lock)) {
        std::fprintf(file, "  %s lifetime: lock busy\n", label);
        return;
    }
    const auto u = [](uint64_t value) { return static_cast<unsigned long long>(value); };
    const auto inside = [&](const GraphSpan& span) {
        return span.size && address - uintptr_t(span.address) < span.size;
    };
    if (const Identity* identity = Find((void*)address, false)) {
        static const char* const occupancy[] = {"empty", "live", "tombstone", "quarantined", "collecting"};
        std::fprintf(file, "  %s lifetime: unit id=%llu kind=%s occupancy=%s snapshots=0x%X dependencies=0x%X "
                     "graph=%d restoreOwned=%d next_id=%llu\n", label, u(identity->id),
                     identity->kind == Kind::Shot ? "shot" : (identity->kind == Kind::Effect ? "effect" : "unit"),
                     occupancy[size_t(identity->occupancy)], identity->snapshots, identity->dependencies,
                     identity->graph, identity->restoreOwned, u(g_nextId));
    }
    // Spans as first captured: a graph's allocations do not move while it exists.
    for (size_t slot = 0; slot < g_generationHighWater; ++slot) {
        const auto& graph = g_generations[slot];
        if (!graph.id) continue;
        const auto& body = Body(graph);
        for (size_t i = 0; i < graph.spanCount; ++i) {
            if (!inside(body.spans[i])) continue;
            std::fprintf(file, "  %s lifetime: +0x%llX into span %zu (0x%llX size 0x%X) of generation %llu slot %zu "
                         "owner=0x%llX owner_id=%llu attached=%d collecting=%d leases=0x%X\n", label,
                         u(address - uintptr_t(body.spans[i].address)), i, u(uintptr_t(body.spans[i].address)),
                         body.spans[i].size, u(graph.id), slot, u(uintptr_t(graph.owner)), u(graph.ownerId),
                         graph.attached, graph.collecting, graph.snapshots);
        }
    }
    for (size_t slot = 0; slot < ROLLBACK_SLOTS; ++slot) {
        const auto* manifest = g_liveSnapshots[slot];
        if (!manifest || !manifest->valid) continue;
        for (const auto& effect : manifest->effects) {
            for (size_t i = 0; i < effect.spanCount; ++i) {
                const auto& span = manifest->spans[effect.spanBegin + i];
                if (!inside(span)) continue;
                std::fprintf(file, "  %s lifetime: +0x%llX into span %zu (0x%llX size 0x%X) of snapshot frame %d "
                             "slot %zu effect=0x%llX id=%llu generation %llu slot %d\n", label,
                             u(address - uintptr_t(span.address)), i, u(uintptr_t(span.address)), span.size,
                             manifest->frame, slot, u(uintptr_t(effect.object)), u(effect.id),
                             u(effect.generation), effect.graph);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void RollbackUnit_Flush()
{
    if constexpr (!ROLLBACK_UNIT_ENABLED) return;
    if (g_finishRequested.exchange(false, std::memory_order_acq_rel)) {
        RollbackUnit_ClearSnapshots();
        RollbackUnit_Marker("capture_finish", int32_t(g_context.load(std::memory_order_relaxed) >> 1));
        g_recording.store(false, std::memory_order_relaxed);
        g_rollbackUnitEnabled.store(false, std::memory_order_relaxed);
    }
    // Trace exhaustion must not revoke snapshot ownership. Only slot expiry or
    // explicit history/session close can release a generation's leases.
    if constexpr (EMPTY_EFFECT_QUARANTINE_ENABLED) {
        CollectGraphGenerations();
        CollectShotGenerations();
        CollectQuarantine();
    }
    if constexpr (!ROLLBACK_UNIT_LOG_ENABLED) return; // No events exist to drain.
    // Fixed output budget. Native callbacks only append; no logging while holding g_lock.
    Event batch[256];
    AcquireSRWLockExclusive(&g_lock);
    const size_t count = g_count < 256 ? g_count : 256;
    for (size_t i = 0; i < count; ++i) batch[i] = g_events[(g_read + i) % EventCapacity];
    g_read = (g_read + count) % EventCapacity;
    g_count -= count;
    const auto dropped = g_dropped, misses = g_registryMisses, unknown = g_untracked, reused = g_reusedLive;
    const auto samples = g_unknownSamples;
    const auto quarantined = g_quarantined;
    const bool stopped = !g_recording.load(std::memory_order_relaxed) && g_sequence >= CaptureLimit;
    ValidateActiveSlots();
    ReleaseSRWLockExclusive(&g_lock);
    for (size_t i = 0; i < count; ++i) {
        const Event& e = batch[i];
        HookLog("LIFE seq=%llu ms=%llu thread=%u frame=%d resim=%u epoch=%llu event=%s id=%llu kind=%s obj=0x%llX birthvt=0x%llX vt=0x%llX flags=0x%X a=0x%llX b=0x%llX c=0x%llX d=0x%llX untracked=%u caller=0x%llX snapshots=0x%X revision=%llu\n",
                e.sequence, e.tick, e.thread, int32_t(e.context >> 1), unsigned(e.context & 1), e.epoch,
                e.name, e.id, e.id ? (e.kind == Kind::Shot ? "shot" : (e.kind == Kind::Effect ? "effect" : "unit")) : "none",
                uint64_t(e.object), uint64_t(e.birthVtable), uint64_t(e.vtable), e.flags, e.a, e.b, e.c, e.d,
                unsigned(e.untracked), uint64_t(e.caller), e.snapshots, e.revision);
    }
    if (dropped != g_reportedDropped || misses != g_reportedMisses || unknown != g_reportedUntracked ||
        reused != g_reportedReused || stopped != g_reportedStopped || quarantined != g_reportedQuarantined) {
        HookLog("LIFESTATS dropped=%llu registry_misses=%llu untracked=%llu reused_live=%llu stopped=%d unknown_samples=%llu quarantined=%zu\n",
                dropped, misses, unknown, reused, stopped, samples, quarantined);
        g_reportedDropped = dropped; g_reportedMisses = misses; g_reportedUntracked = unknown;
        g_reportedReused = reused; g_reportedStopped = stopped;
        g_reportedQuarantined = quarantined;
    }
}

void RollbackUnit_Install()
{
    if constexpr (!ROLLBACK_UNIT_ENABLED) return;
    const struct { uintptr_t address; void* detour; void** original; } hooks[] = {
        {0x14029F7F0, (void*)&CreateShot, (void**)&oCreateShot},
        {0x140139D30, (void*)&ConstructEffect, (void**)&oConstructEffect},
        {0x140150AD0, (void*)&PublishShot, (void**)&oPublishShot},
        {0x140016F20, (void*)&Kill, (void**)&oKill},
        {0x14051B9F0, (void*)&RemoveUnit, (void**)&oRemoveUnit},
        {0x1401C9FD0, (void*)&ShotDtor, (void**)&oShotDtor},
        {0x140139DF0, (void*)&EffectDtor, (void**)&oEffectDtor},
        {0x1401CDAE0, (void*)&ShotResource, (void**)&oShotResource},
        {0x1401C6870, (void*)&ReleaseCollision, (void**)&oReleaseCollision},
        {0x1405E6C40, (void*)&EffectResource, (void**)&oEffectResource},
        {0x1405F0980, (void*)&BaseEffectResource, (void**)&oBaseEffectResource},
        {0x1405E6890, (void*)&ReleaseGraph, (void**)&oReleaseGraph},
        {0x1405E27C0, (void*)&CreateGraph, (void**)&oCreateGraph},
        {0x1405E4DB0, (void*)&RestartGraph, (void**)&oRestartGraph},
        {0x140259990, (void*)&MainReset, (void**)&oMainReset},
        {0x140568670, (void*)&GenerationModel, (void**)&oGenerationModel},
        {0x1405291E0, (void*)&GenerationBlend, (void**)&oGenerationBlend},
        {0x140561CE0, (void*)&GenerationBaseModel, (void**)&oGenerationBaseModel},
        {0x14050D5A0, (void*)&GenerationResourceRelease, (void**)&oGenerationResourceRelease},
        {0x140011660, (void*)&GenerationExtendArray, (void**)&oGenerationExtendArray},
        {0x1405A4420, (void*)&GenerationAddChild, (void**)&oGenerationAddChild},
    };
    // Detours that only record events (and two cold diagnostics): kill, unlink,
    // effect resource bind, graph restart, scheduler add, effect owner bind.
    const auto installed = [](uintptr_t address) {
        constexpr uintptr_t traceOnly[] = {0x140016F20, 0x14051B9F0, 0x1405E6C40, 0x1405E4DB0,
                                           0x14051A6B0, 0x1400604E0};
        return ROLLBACK_UNIT_LOG_ENABLED ||
            std::find(std::begin(traceOnly), std::end(traceOnly), address) == std::end(traceOnly);
    };
    bool complete = true;
    const struct { uintptr_t address; void* detour; void** original; } retentionHooks[] = {
        {0x140139E80, (void*)&DeleteEffect, (void**)&oDeleteEffect},
        {0x140202DE0, (void*)&ActionFinal, (void**)&oActionFinal},
        {0x140257D80, (void*)&MainDtor, (void**)&oMainDtor},
        {0x14025A070, (void*)&ManagerDtor, (void**)&oManagerDtor},
        {0x140151420, (void*)&UnlinkShot, (void**)&oUnlinkShot},
        {0x140151490, (void*)&ReleaseShotId, (void**)&oReleaseShotId},
        {0x14051BBB0, (void*)&UnitReset, (void**)&oUnitReset},
        {0x14051A6B0, (void*)&AddUnit, (void**)&oAddUnit},
        {0x1400604E0, (void*)&EffectOwner, (void**)&oEffectOwner},
        {0x1405EC000, (void*)&InitializeConstraint, (void**)&oInitializeConstraint},
        {0x1409BFE90, (void*)&ForgetConstraintObject, (void**)&oConstraintObjectDtor},
        {0x140529730, (void*)&GenerationMotionList, (void**)&oSetShotMotionList},
        {0x140200D10, (void*)&GenerationCommandResource, (void**)&oSetShotCommandResource},
        {0x14013B330, (void*)&ConstructModel, (void**)&oConstructModel},
        {0x14013B480, (void*)&DestroyModel, (void**)&oDestroyModel},
    };
    if constexpr (EMPTY_EFFECT_QUARANTINE_ENABLED) {
        // Deleting-hook enable is deferred until ALL trace/epoch hooks exist below.
        for (const auto& hook : retentionHooks) {
            if (!installed(hook.address)) continue;
            const auto status = GameplayHooks_Create((void*)_addr(hook.address), hook.detour, hook.original);
            if (status != MH_OK) {
                complete = false;
                HookLog("RollbackUnit: retention hook creation failed va=0x%llX status=%d\n",
                        uint64_t(hook.address), int(status));
            }
        }
    }
    for (const auto& hook : hooks) {
        if (!installed(hook.address)) continue;
        const auto status = GameplayHooks_Create((void*)_addr(hook.address), hook.detour, hook.original);
        if (status != MH_OK) {
            complete = false;
            HookLog("RollbackUnit: hook creation failed va=0x%llX status=%d\n", uint64_t(hook.address), int(status));
        }
    }
    if (!complete) return; // No partial trace is enabled when creation failed.
    if constexpr (EMPTY_EFFECT_QUARANTINE_ENABLED) {
        for (const auto& hook : retentionHooks)
            if (installed(hook.address)) complete &= GameplayHooks_QueueEnable((void*)_addr(hook.address)) == MH_OK;
    }
    for (const auto& hook : hooks)
        if (installed(hook.address)) complete &= GameplayHooks_QueueEnable((void*)_addr(hook.address)) == MH_OK;
    // sUnit::remove is called directly by withdrawal and deferred deletion.
    if constexpr (!ROLLBACK_UNIT_LOG_ENABLED) oRemoveUnit = (bool (__fastcall*)(void*, void*))_addr(0x14051B9F0);
    releaseResourceRef = (void (__fastcall*)(void*))_addr(0x14050D5A0);
    collectModelGeneration = (void (__fastcall*)(void*))_addr(0x1401FF6B0);
    logicallyRetireJoints = (Deleting)_addr(0x140564900);
    retireParticleChild = (void (__fastcall*)(void*))_addr(0x1409727E0);
    oRemoveGroups = (void (__fastcall*)(void*, void*))_addr(0x14051BAF0);
    g_rollbackUnitEnabled.store(complete, std::memory_order_relaxed);
    g_recording.store(complete && ROLLBACK_UNIT_LOG_ENABLED, std::memory_order_relaxed);
    HookLog("RollbackUnit: queued=%d image_base=0x%llX limit=%llu ring=%zu registry=%zu empty_effect_quarantine=%d quarantine_limit=%zu effect_restore=%d ordinary_cpu_graphs=%d simulation_snapshots=%d shot_model_retention=%d future_shot_withdrawal=%d shot_presentation_live=1 shot_reference_leases=1 restore_render_drain=1 constraint_init_registry=1 constraint_graph_capture=1 lifetime_failure_log=1 saved_shot_restore=%d trace_log=%d; partial graph coverage\n",
            complete, uint64_t(_addr(0x140000000)), CaptureLimit, EventCapacity, RegistrySize,
            EMPTY_EFFECT_QUARANTINE_ENABLED, QuarantineLimit, EFFECT_RESTORE_ENABLED,
            ORDINARY_CPU_EFFECT_GRAPHS_ENABLED, EFFECT_SIMULATION_SNAPSHOTS_ENABLED,
            EMPTY_EFFECT_QUARANTINE_ENABLED, EMPTY_EFFECT_QUARANTINE_ENABLED && EFFECT_RESTORE_ENABLED,
            SAVED_SHOT_RESTORE_ENABLED, ROLLBACK_UNIT_LOG_ENABLED);
}

namespace {
template<class T> size_t HeldBytes(const std::vector<T>& list) { return list.capacity() * sizeof(T); }
size_t HeldBytes(const ShotState& shot)
{
    return HeldBytes(shot.spans) + HeldBytes(shot.payload) + HeldBytes(shot.generations);
}
} // namespace

RollbackUnitHeldBytes RollbackUnit_SnapshotHeldBytes(const RollbackUnitSnapshot* snapshot)
{
    RollbackUnitHeldBytes held;
    if (!snapshot) return held;
    const RollbackUnitSnapshot& s = *snapshot;
    held.storage = sizeof(s) + HeldBytes(s.members) + HeldBytes(s.effects) + HeldBytes(s.spans) +
        HeldBytes(s.payload) + HeldBytes(s.shotPending) + HeldBytes(s.constraints) +
        HeldBytes(s.attackSpaces) + HeldBytes(s.models);
    for (const auto& list : s.primary) held.storage += HeldBytes(list);
    for (const auto& list : s.groups) held.storage += HeldBytes(list);
    for (const auto& list : s.shotLists) held.storage += HeldBytes(list);
    for (const ModelUnitState& model : s.models) held.storage += HeldBytes(model.spans) + HeldBytes(model.payload);
    held.shotRecords = HeldBytes(s.shots) + HeldBytes(s.spareShots);
    for (const ShotState& shot : s.shots) held.shotRecords += HeldBytes(shot);
    for (const ShotState& shot : s.spareShots) held.shotRecords += HeldBytes(shot);
    held.shotRecordCount = uint32_t(s.shots.size() + s.spareShots.size());
    return held;
}

size_t RollbackUnit_ShotGenerationHeldBytes(uint32_t* images)
{
    uint32_t count = uint32_t(g_spareShotImages.size());
    for (const ShotGeneration& generation : g_shotGenerations)
        if (generation.image.bytes) ++count;
    if (images) *images = count;
    return size_t(count) * ShotModelImageSize + HeldBytes(g_shotGenerations) +
        g_spareShotImages.capacity() * sizeof(g_spareShotImages[0]);
}
