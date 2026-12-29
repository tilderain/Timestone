#pragma once

#include <cstddef>

#include "../kiero/minhook/include/MinHook.h"

// Hooks on COM methods (Direct3D 9 and the like) that also work where the
// system's DLLs are native Arm code.
//
// Under ARM64EC (x64 games on Windows on Arm, and Wine/Proton in ARM64EC
// mode as used by GameHub, Winlator and DroidDeck on Snapdragon handhelds
// such as the AYN Thor) only the game is emulated x86-64. d3d9.dll and DXVK
// are Arm code, so a MinHook jump written into one of their methods is run
// as an Arm instruction and the game stops with 0xC000001D (illegal
// instruction) the first time it calls that method. There the vtable slot
// itself is pointed at the detour instead; the emulator moves between the
// game's x86 code and the Arm methods on its own.

// True when `code` is native Arm code in an ARM64EC process. Always false on
// x86 Windows and on x86-64 Wine.
bool MethodHook_IsArmCode(const void* code);

// Hooks method `index` of the COM objects that use `vtable`. On x86 code
// this is an ordinary MinHook detour on the method, queued with
// MH_QueueEnableHook when `queue` is set and enabled now otherwise. On Arm
// code the vtable slot is pointed at `detour` and *original receives the old
// pointer; that takes effect at once, for every object that shares the
// vtable. On failure nothing is left behind, so there is nothing to remove.
MH_STATUS MethodHook_Create(void** vtable, size_t index, void* detour, void** original,
                            bool queue = false);

// Undoes MethodHook_Create for the method `target` (the pointer the slot held
// before the hook). Slots are put back; MinHook detours are disabled and
// removed.
void MethodHook_Remove(void* target);

// Puts back every vtable slot that was pointed elsewhere (MinHook detours
// are left to MinHook).
void MethodHook_RestoreSlots();
