#include "method_hook.h"

#include <windows.h>

extern void HookLog(const char* fmt, ...);

namespace {

using RtlIsEcCodeFn = BOOLEAN(NTAPI*)(ULONG_PTR);

RtlIsEcCodeFn IsEcCode()
{
    // Exported only where ARM64EC exists: ntdll on Windows on Arm and Wine's
    // ARM64EC build. Its absence means every method is x86 code.
    static const RtlIsEcCodeFn fn = [] {
        const HMODULE ntdll = GetModuleHandleA("ntdll.dll");
        return ntdll ? reinterpret_cast<RtlIsEcCodeFn>(GetProcAddress(ntdll, "RtlIsEcCode"))
                     : nullptr;
    }();
    return fn;
}

struct SlotHook {
    void** slot;
    void* target; // what the slot held
};

constexpr size_t kMaxSlots = 64;
SRWLOCK g_lock = SRWLOCK_INIT;
SlotHook g_slots[kMaxSlots];
size_t g_slotCount = 0;
bool g_logged = false;

bool WriteSlot(void** slot, void* value)
{
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(slot, &info, sizeof(info)))
        return false;
    const DWORD executable = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                             PAGE_EXECUTE_WRITECOPY;
    const DWORD writable = (info.Protect & executable) ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE;
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), writable, &old))
        return false;
    InterlockedExchangePointer(slot, value);
    VirtualProtect(slot, sizeof(void*), old, &old);
    return true;
}

} // namespace

bool MethodHook_IsArmCode(const void* code)
{
    const RtlIsEcCodeFn isEc = IsEcCode();
    return code && isEc && isEc(reinterpret_cast<ULONG_PTR>(code));
}

MH_STATUS MethodHook_Create(void** vtable, size_t index, void* detour, void** original, bool queue)
{
    if (!vtable || !vtable[index] || !detour || !original)
        return MH_ERROR_NOT_EXECUTABLE;
    void** slot = &vtable[index];
    void* target = *slot;
    if (!MethodHook_IsArmCode(target)) {
        MH_STATUS status = MH_CreateHook(target, detour, original);
        if (status != MH_OK) return status; // it may be somebody else's: left alone
        status = queue ? MH_QueueEnableHook(target) : MH_EnableHook(target);
        if (status != MH_OK) MH_RemoveHook(target);
        return status;
    }

    AcquireSRWLockExclusive(&g_lock);
    MH_STATUS status = MH_OK;
    for (size_t i = 0; i < g_slotCount; ++i) {
        if (g_slots[i].slot == slot) {
            status = MH_ERROR_ALREADY_CREATED;
            break;
        }
    }
    if (status == MH_OK && g_slotCount == kMaxSlots)
        status = MH_ERROR_MEMORY_ALLOC;
    if (status == MH_OK) {
        *original = target;
        if (WriteSlot(slot, detour)) {
            g_slots[g_slotCount++] = {slot, target};
        } else {
            *original = nullptr;
            status = MH_ERROR_MEMORY_PROTECT;
        }
    }
    const bool firstLog = status == MH_OK && !g_logged;
    if (firstLog)
        g_logged = true;
    ReleaseSRWLockExclusive(&g_lock);

    if (firstLog)
        HookLog("Hooks: Direct3D runs as native Arm code here (ARM64EC); its methods are "
                "hooked through their vtables\n");
    if (status != MH_OK)
        HookLog("Hooks: vtable slot %zu at %p could not be hooked (%d)\n", index,
                (void*)slot, (int)status);
    return status;
}

void MethodHook_Remove(void* target)
{
    bool swapped = false;
    AcquireSRWLockExclusive(&g_lock);
    for (size_t i = 0; i < g_slotCount;) {
        if (g_slots[i].target == target) {
            WriteSlot(g_slots[i].slot, target);
            g_slots[i] = g_slots[--g_slotCount];
            swapped = true;
        } else {
            ++i;
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (!swapped) {
        MH_DisableHook(target);
        MH_RemoveHook(target);
    }
}

void MethodHook_RestoreSlots()
{
    AcquireSRWLockExclusive(&g_lock);
    for (size_t i = 0; i < g_slotCount; ++i)
        WriteSlot(g_slots[i].slot, g_slots[i].target);
    g_slotCount = 0;
    ReleaseSRWLockExclusive(&g_lock);
}
