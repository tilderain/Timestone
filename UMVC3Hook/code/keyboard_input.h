#pragma once

#include <Windows.h>

bool KeyboardInput_Initialize();
// sKeyboard::move for this frame, made now instead of at its place in
// sMvc3Main::move (after the renderer's frame start and sAction's step); the
// game's own call that follows in the same frame then does nothing. Game
// thread, from the hook of sNetPad__processOnlineInput only: nothing else
// calls the move (its one reference is the vtable slot sMvc3Main::move uses).
void KeyboardInput_MoveEarly(void* keyboard);
// The keys down at the keyboard's last move, by the key codes the hotkeys go
// by (KeyPressed). Any thread. False: nothing read yet, or just being written.
bool KeyboardInput_Held(bool (&held)[256]);
// The DirectInput scan code (DIK_*) of the key the game gives this key code,
// 0 for none or before the keyboard's first move. Any thread.
int KeyboardInput_ScanCode(int vk);
// Called once by the serialized render callback, then shared with overlay consumers.
bool KeyboardInput_Read(BYTE (&state)[256], bool (&pressed)[256], bool frozen);
