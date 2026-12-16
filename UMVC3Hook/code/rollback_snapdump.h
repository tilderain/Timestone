#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

// Code-only diagnostic toggle. Set to 0 for a build with the recorder and every
// call site preprocessed out, producing no runtime or memory overhead.
#define ROLLBACK_SNAPDUMP_ENABLED 1

#if ROLLBACK_SNAPDUMP_ENABLED

struct RollbackSnapshotSlot;
struct RollbackUnitSnapshot;

uint8_t* SnapDump_AcquireSnapshotStorage(int32_t frame, size_t byteSize,
    int regionCount, size_t* capacity,
    std::shared_ptr<RollbackUnitSnapshot>* lifetime = nullptr);
void SnapDump_CaptureSnapshot(const RollbackSnapshotSlot& slot);
void SnapDump_UpdateInputs(int32_t frame, uint32_t localInput, uint32_t remoteInput);
bool SnapDump_CaptureEnabled();
// Before the first snapshot: capture and writes whatever Timestone.ini says
// (a replay run with -replay-dump, replay.h).
void SnapDump_ForceCapture();
bool SnapDump_WritesEnabled();
bool SnapDump_WriteHistory(int32_t triggerFrame, const char* relativePath = nullptr);
bool SnapDump_WriteManualHistory(int32_t frame, const char* timestamp);
void SnapDump_Reset();
// For the memory line: the history's snapshot buffers (bytes returned, how many
// in *frames) and, in `storages`, the lifetime storage each history frame holds.
size_t SnapDump_HeldMemory(uint32_t* frames, const RollbackUnitSnapshot** storages,
    size_t capacity, size_t* count);
inline constexpr size_t SNAPDUMP_HISTORY_FRAMES = 255;

#endif
