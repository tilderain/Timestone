#pragma once

#include <cstddef>
#include <cstdint>

// What the mod itself has allocated and not yet freed, for the memory line.
// Every operator new/delete in the mod is counted (mod_heap.cpp replaces them;
// libstdc++ is linked statically, so the game's own allocations are not seen),
// and ENet and ImGui are given the two functions below as their allocators.
// Bytes are what the heap reports for each block, which is what it costs.
void* ModHeap_Alloc(size_t size);
void ModHeap_Free(void* block);
void ModHeap_Totals(uint64_t* bytes, uint64_t* blocks);
