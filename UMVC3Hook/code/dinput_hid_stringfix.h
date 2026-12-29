#pragma once

// Keeps a HID device that does not answer its name request from freezing the
// game's DirectInput pad search. Owns the sPad::initJoyPad hook and its timing.
void DInputHidStringFix_Init();
