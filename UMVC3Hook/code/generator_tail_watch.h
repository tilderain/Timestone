#pragma once

#include <cstdint>
#include <cstdio>

// ============================================================================
// TEMPORARY DIAGNOSTIC. REMOVE THIS FILE, generator_tail_watch.cpp AND THEIR
// CALLERS ONCE THE CRASH SIGNATURE BELOW NO LONGER APPEARS IN REPORTS.
// See generator_tail_watch.cpp for the signature, the callers and what this
// looks for.
// ============================================================================

// Hooks cParticleGenerator::move and cParticleGenerator::openParticle.
void GeneratorTailWatch_Install();

// Around uEffect::moveAfter, from the hook rollback_rng.cpp already has on it:
// one line if a generator of the effect is bad on entry, or sound on entry
// and bad on return. The first returns what the second is to be given.
bool GeneratorTailWatch_BeforeEffectUpdate(const void* effect);
void GeneratorTailWatch_AfterEffectUpdate(const void* effect, bool badBefore);

// For the crash report, on the crashing thread: the generator move it was in
// (if any), the effect it belongs to and the state of the tail on entry, then
// the lines written so far.
void GeneratorTailWatch_WriteReport(FILE* file);

// One line if a generator of this live effect has a tail that is not two
// pointers. `where` says at which point of the frame and must have static
// storage. Reads only.
// Only the first time for a generator: later looks write nothing.
void GeneratorTailWatch_CheckEffect(const char* where, const void* effect);

// After sUnit::moveLine / moveAfterLine of a live tick: every live effect,
// for a generator newly bad, and if one is, the classes of that line's units.
void GeneratorTailWatch_AfterLine(bool afterMove, uint64_t sUnit, uint32_t line);

// A look RollbackUnit_CheckGeneratorTails could not take; counted for the report.
void GeneratorTailWatch_LookSkipped();

// The line for a generator already found bad (the capture check, before it
// stops the game): its effect's file, its counters and its last words.
void GeneratorTailWatch_NoteGenerator(const char* where, const void* generator);
