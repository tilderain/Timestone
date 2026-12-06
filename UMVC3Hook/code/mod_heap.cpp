#include "mod_heap.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <malloc.h>
#include <new>

namespace {

// Constant-initialized: allocations made before any constructor runs count too.
std::atomic<int64_t> g_bytes {0}, g_blocks {0};

void* Counted(void* block, size_t bytes)
{
    if (block) {
        g_bytes.fetch_add(static_cast<int64_t>(bytes), std::memory_order_relaxed);
        g_blocks.fetch_add(1, std::memory_order_relaxed);
    }
    return block;
}

void Uncount(size_t bytes)
{
    g_bytes.fetch_sub(static_cast<int64_t>(bytes), std::memory_order_relaxed);
    g_blocks.fetch_sub(1, std::memory_order_relaxed);
}

void* Plain(size_t size)
{
    void* block = std::malloc(size ? size : 1);
    return Counted(block, block ? _msize(block) : 0);
}

// Over-aligned blocks: the heap's own block starts earlier, and its address is
// kept just below the pointer handed out (this runtime has no _aligned_msize).
void* Aligned(size_t size, size_t alignment)
{
    if (alignment < sizeof(void*)) alignment = sizeof(void*);
    void* base = std::malloc(size + alignment + sizeof(void*));
    if (!base) return nullptr;
    const uintptr_t aligned = (reinterpret_cast<uintptr_t>(base) + sizeof(void*) + alignment - 1) &
        ~(static_cast<uintptr_t>(alignment) - 1);
    reinterpret_cast<void**>(aligned)[-1] = base;
    return Counted(reinterpret_cast<void*>(aligned), _msize(base));
}

void FreePlain(void* block)
{
    if (!block) return;
    Uncount(_msize(block));
    std::free(block);
}

void FreeAligned(void* block)
{
    if (!block) return;
    void* base = static_cast<void**>(block)[-1];
    Uncount(_msize(base));
    std::free(base);
}

template<class T> T* OrThrow(T* block)
{
    if (!block) throw std::bad_alloc();
    return block;
}

} // namespace

void* ModHeap_Alloc(size_t size) { return Plain(size); }
void ModHeap_Free(void* block) { FreePlain(block); }

void ModHeap_Totals(uint64_t* bytes, uint64_t* blocks)
{
    const int64_t heldBytes = g_bytes.load(std::memory_order_relaxed);
    const int64_t heldBlocks = g_blocks.load(std::memory_order_relaxed);
    if (bytes) *bytes = heldBytes > 0 ? static_cast<uint64_t>(heldBytes) : 0;
    if (blocks) *blocks = heldBlocks > 0 ? static_cast<uint64_t>(heldBlocks) : 0;
}

void* operator new(size_t size) { return OrThrow(Plain(size)); }
void* operator new[](size_t size) { return OrThrow(Plain(size)); }
void* operator new(size_t size, const std::nothrow_t&) noexcept { return Plain(size); }
void* operator new[](size_t size, const std::nothrow_t&) noexcept { return Plain(size); }
void* operator new(size_t size, std::align_val_t alignment) { return OrThrow(Aligned(size, size_t(alignment))); }
void* operator new[](size_t size, std::align_val_t alignment) { return OrThrow(Aligned(size, size_t(alignment))); }
void* operator new(size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept { return Aligned(size, size_t(alignment)); }
void* operator new[](size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept { return Aligned(size, size_t(alignment)); }

void operator delete(void* block) noexcept { FreePlain(block); }
void operator delete[](void* block) noexcept { FreePlain(block); }
void operator delete(void* block, size_t) noexcept { FreePlain(block); }
void operator delete[](void* block, size_t) noexcept { FreePlain(block); }
void operator delete(void* block, const std::nothrow_t&) noexcept { FreePlain(block); }
void operator delete[](void* block, const std::nothrow_t&) noexcept { FreePlain(block); }
void operator delete(void* block, std::align_val_t) noexcept { FreeAligned(block); }
void operator delete[](void* block, std::align_val_t) noexcept { FreeAligned(block); }
void operator delete(void* block, size_t, std::align_val_t) noexcept { FreeAligned(block); }
void operator delete[](void* block, size_t, std::align_val_t) noexcept { FreeAligned(block); }
void operator delete(void* block, std::align_val_t, const std::nothrow_t&) noexcept { FreeAligned(block); }
void operator delete[](void* block, std::align_val_t, const std::nothrow_t&) noexcept { FreeAligned(block); }
