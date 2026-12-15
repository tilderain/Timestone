#pragma once

#include <cstdio>

// ============================================================================
// TEMPORARY DIAGNOSTIC. REMOVE THIS FILE, generator_tail_watch.cpp AND THEIR
// TWO CALLERS ONCE THE CRASH SIGNATURE BELOW NO LONGER APPEARS IN REPORTS.
// See generator_tail_watch.cpp for the signature and what this looks for.
// ============================================================================

// Hooks cParticleGenerator::move and cParticleGenerator::openParticle.
void GeneratorTailWatch_Install();

// For the crash report, on the crashing thread: the generator move it was in
// (if any), the effect it belongs to and the state of the tail on entry.
void GeneratorTailWatch_WriteReport(FILE* file);
