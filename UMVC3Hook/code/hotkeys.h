#pragma once

// The mod's hotkeys that players may move to other keys, on the KEYBOARD SHORTCUTS list
// of the lobby's SETTINGS screen. Saved to Timestone.ini, [Hotkeys], as
// virtual key codes. The debug keys (F1, F2, F5, F6, F7, F10)
// are not here, and give way to a hotkey put on theirs.
// No Windows or game types: the lobby's screen code includes this too.

enum class Hotkey : int {
    PerformanceTest, // the performance chart (live_benchmark.cpp)
    NetStats,        // the match readout; also a spectator's overlay, and the pause menu
                     // offline and on the character select
    ScoreDisplay,    // the set score of a room match
    RestartMatch,
    CharacterSelect,
    RandomTeams,     // random teams and a restart, outside a room
    DelayDown,
    DelayUp,
    Unpause,         // out of the frame stepper's pause and the desync alert
    Count
};
constexpr int kHotkeyCount = static_cast<int>(Hotkey::Count);

struct HotkeyName { char text[24]; };

enum class HotkeyChange {
    Set,
    Swapped,  // the key was another hotkey's, which now has this one's old key
    Reserved, // a key the menus are worked with, Alt or Win: nothing changed
    NotSaved  // changed, but only until the game is closed
};

// Any thread.
int Hotkey_Key(Hotkey hotkey);
HotkeyName Hotkey_Name(Hotkey hotkey);
bool Hotkey_Uses(int vk); // some hotkey is on this key
// Overlay thread, as KeyPressed. Never while text is being typed or a new key
// is being picked: a hotkey can be a letter.
bool Hotkey_Pressed(Hotkey hotkey);

// Game thread (the settings screen). `swapped` is set on Swapped, and on
// NotSaved if there was one (Hotkey::Count if not).
HotkeyChange Hotkey_Set(Hotkey hotkey, int vk, Hotkey* swapped);
bool Hotkey_ResetAll(); // false: not saved
// Each frame a new key is being waited for: the key pressed is not to do what
// it does now, or what it has just been given to do.
void Hotkey_HoldOff();
