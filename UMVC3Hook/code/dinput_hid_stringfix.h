#pragma once

// Keeps a HID device that does not answer its name request from freezing the
// game's DirectInput pad search. Owns the sPad::initJoyPad hook and its timing.
void DInputHidStringFix_Init();

// While one exists, the calling thread's HID name requests are guarded as they
// are inside the game's own search: for EnumDevices called by the mod itself.
struct DInputHidSearch {
    DInputHidSearch();
    ~DInputHidSearch();
};
