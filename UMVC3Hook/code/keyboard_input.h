#pragma once

#include <Windows.h>

bool KeyboardInput_Initialize();
// sKeyboard::move for this frame, made now instead of at its place in
// sMvc3Main::move (after the renderer's frame start and sAction's step); the
// game's own call that follows in the same frame then does nothing. Game
// thread, from the hook of sNetPad__processOnlineInput only: nothing else
// calls the move (its one reference is the vtable slot sMvc3Main::move uses).
void KeyboardInput_MoveEarly(void* keyboard);
// Called once by the serialized render callback, then shared with overlay consumers.
bool KeyboardInput_Read(BYTE (&state)[256], bool (&pressed)[256], bool frozen);
