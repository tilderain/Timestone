#pragma once

#include <cstdint>
#include <cstdio>
#include <cstddef>
#include <memory>

// Development diagnostics. Native lifetime changes are controlled separately below.
inline constexpr bool ROLLBACK_UNIT_ENABLED = true;
// The lifetime tracer: the event ring, per-identity revisions, caller
// attribution, the LIFE / LIFESTATS log lines, the crash report's pending
// events, and six detours that only record (unit kill, unlink, scheduler add,
// effect owner and resource bind, graph restart). Off compiles all of it out;
// identities, snapshots, retention and restore do not depend on it.
inline constexpr bool ROLLBACK_UNIT_LOG_ENABLED = false;
// Master retention switch (historical name), including intact shot/model owners.
// Snapshot ownership outlives trace recording.
inline constexpr bool EMPTY_EFFECT_QUARANTINE_ENABLED = true;
// One transaction for saved lifecycle, CPU graph state and scheduler membership.
inline constexpr bool EFFECT_RESTORE_ENABLED = true;
// Active graph snapshots use the same owned-allocation descriptor as retirement.
inline constexpr bool EFFECT_SIMULATION_SNAPSHOTS_ENABLED = true;
// Common ordinary-generator ownership, using native DTI sizes and pool strides.
inline constexpr bool ORDINARY_CPU_EFFECT_GRAPHS_ENABLED = true;

// Rewinds shots that exist in the restore target, in place: retained storage,
// common and class-specific bytes, constraint links, registration and scheduling.
// Requires shot payload capture on every gameplay snapshot.
inline constexpr bool SAVED_SHOT_RESTORE_ENABLED = true;

void RollbackUnit_Install();
void RollbackUnit_SetFrame(int32_t frame, bool resimulating);
// Event names must have static storage (the bounded queue retains the pointer).
void RollbackUnit_Marker(const char* event, int32_t frame);
void RollbackUnit_Flush();
// Crash-only, nonblocking queue snapshot. Does not inspect native object memory.
void RollbackUnit_WritePending(FILE* file);
// Crash-only, nonblocking. What the lifetime system holds for an address: the
// unit's identity, and every graph generation and live snapshot whose saved
// spans cover it (a restore of those writes there). Reads bookkeeping only.
void RollbackUnit_DescribeAddress(FILE* file, const char* label, uintptr_t address);
// The phase, object, identity and frame the calling thread's unit snapshot code
// is working on; false when it is not inside any.
bool RollbackUnit_GetFailureScope(const char** phase, uintptr_t* object, uint64_t* id, int32_t* frame);
// Request final drain at main-tick entry; poll until retained objects and logs drain.
bool RollbackUnit_FinishCapture();
// Snapshot census, generation leases, and shared graph/scheduler restoration.
void RollbackUnit_DropSnapshot(int32_t frame);
struct RollbackUnitSnapshot;
// Owned by RollbackSnapshotSlot; snapdump shares the same capture, not its leases.
void RollbackUnit_SaveSnapshot(int32_t frame, std::shared_ptr<RollbackUnitSnapshot>& storage);
void RollbackUnit_CheckSnapshot(int32_t frame);
// TEMPORARY (2026-12-17): remove with generator_tail_watch.cpp. The tail check
// of that file on every effect whose graph a snapshot owns, at a point of the
// frame named by `where` (static storage). Reads only; skipped if the
// recorder is busy.
void RollbackUnit_CheckGeneratorTails(const char* where);
void RollbackUnit_ClearSnapshots();
void RollbackUnit_RestoreEffects(int32_t frame);
// An effect the last restore did not rewind because its snapshot does not hold
// it (a graph the snapshot cannot own), though it was alive then. The replay
// leaves it alone: ticked there, it aged once more for every replayed frame,
// and a shot that ends with it ended that many frames early (seen 2026-12-16,
// doc/desync_repro.md). One born in the replay itself is ticked as usual.
bool RollbackUnit_IsLiveTimeEffect(void* effect);
void RollbackUnit_WaitForRenderWorker();
// Withdraw abandoned future shots without kill callbacks or physical destruction.
void RollbackUnit_RetireFutureShots(int32_t frame);
// Rewind every shot in the target frame, after withdrawal and effect restore.
// An unsupported or inconsistent case is a fatal lifetime failure, not a skip.
void RollbackUnit_RestoreShots(int32_t frame);

// A weak unit reference held outside the tracked objects (a character's shot or
// effect slot) across a restore to `frame`. Returns the value to store:
// `saved` when it names a unit of that frame's snapshot that is live again,
// null when `live` names a unit that is now withdrawn or held, otherwise `live`.
// Identity comes from the registry; no address is ever dereferenced.
void* RollbackUnit_ResolveUnitReference(int32_t frame, void* saved, void* live);

// For the memory line. What one snapshot storage's buffers hold (capacity, not
// use): the shot records, live and spare, apart from everything else. Reads the
// storage only; call it on the thread that saves snapshots.
struct RollbackUnitHeldBytes {
    size_t storage = 0, shotRecords = 0;
    uint32_t shotRecordCount = 0;
};
RollbackUnitHeldBytes RollbackUnit_SnapshotHeldBytes(const RollbackUnitSnapshot* snapshot);
// The shot model images (attached to a generation or spare) and the tables
// that index generations. Same thread.
size_t RollbackUnit_ShotGenerationHeldBytes(uint32_t* images);

struct RollbackUnitSnapshotCounts {
    uint32_t shots = 0, effects = 0, shotModels = 0;
};
using RollbackUnitSnapshotVisitor = void (*)(void* context, const char* name,
    const void* address, uint64_t ownerSlot, uint64_t vtable,
    const void* bytes, size_t size);
// Dump-time only, at a quiescent fence. Reads snapshot-owned bytes without
// dereferencing historical native pointers. Optional shot/model observations
// describe the dump-time world, not the requested snapshot frame.
RollbackUnitSnapshotCounts RollbackUnit_VisitSnapshot(int32_t frame, const RollbackUnitSnapshot* snapshot,
    bool observeShots, RollbackUnitSnapshotVisitor visitor, void* context);
