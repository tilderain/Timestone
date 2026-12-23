import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

CODE = Path(__file__).resolve().parents[1] / "UMVC3Hook/code"

HARNESS = r'''
#include "hotkeys.h"
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
using DWORD = unsigned; using LONG = int; using WCHAR = wchar_t; using UINT = unsigned;
constexpr int MAX_PATH = 260, MAPVK_VK_TO_VSC = 0;
enum { VK_BACK = 8, VK_RETURN = 13, VK_ESCAPE = 27, VK_SPACE, VK_PRIOR = 0x20 + 1, VK_HOME = 0x24,
       VK_LEFT, VK_UP, VK_RIGHT, VK_DOWN, VK_INSERT = 0x2D, VK_DELETE, VK_LWIN = 0x5B, VK_RWIN,
       VK_APPS, VK_NUMPAD0 = 0x60, VK_DIVIDE = 0x6F, VK_F1, VK_F2, VK_F3, VK_F4, VK_F5, VK_F6, VK_F7,
       VK_F8, VK_F9, VK_F10, VK_F11, VK_F12, VK_F24 = 0x87, VK_NUMLOCK = 0x90, VK_RCONTROL = 0xA3,
       VK_RMENU = 0xA5, VK_OEM_4 = 0xDB, VK_OEM_6 = 0xDD };
std::map<std::string, std::string> ini;
bool canSave = true, typing = false;
int down = 0;
uint64_t clockMs = 1000;
uint64_t GetTickCount64() { return clockMs; }
DWORD GetModuleFileNameA(void*, char* path, DWORD) { strcpy(path, "C:\\g\\umvc3.exe"); return 14; }
UINT GetPrivateProfileIntA(const char* section, const char* key, int fallback, const char* path) {
    assert(!strcmp(path, "C:\\g\\Timestone.ini") && !strcmp(section, "Hotkeys"));
    return ini.count(key) ? std::stoi(ini[key]) : fallback;
}
struct IniSafe_Entry { std::string section, key, value; };
bool IniSafe_WriteBatch(const IniSafe_Entry* entries, size_t count, const char*) {
    if (canSave) for (size_t i = 0; i < count; ++i) ini[entries[i].key] = entries[i].value;
    return canSave;
}
UINT MapVirtualKeyW(UINT vk, UINT) { return vk == VK_HOME || vk == VK_NUMPAD0 ? 0x47 : vk == 0xBA ? 0x27 : 0; }
int GetKeyNameTextW(LONG value, WCHAR* out, int size) {
    if ((value >> 16 & 0xFF) == 0x27) { wcscpy(out, L"\u00D6"); return 1; } // a German keyboard
    const WCHAR* name = value & 1 << 24 ? L"Home" : L"Num 7";
    assert(size > 5); wcscpy(out, name); return wcslen(name);
}
void HookLog(const char*, ...) {}
bool KeyPressed(int vk) { const bool hit = down == vk; if (hit) down = 0; return hit; }
bool LobbyFlow_WantsText() { return typing; }
namespace ImGui { struct IO { bool WantTextInput = false; } io; IO& GetIO() { return io; } }
'''

CHECKS = r'''
bool Is(Hotkey hotkey, const char* name) { return !strcmp(Hotkey_Name(hotkey).text, name); }
int main() {
    Hotkey swapped;
    // Saved keys are taken; one that is refused, or no key, is the default.
    ini = {{"NetworkStats", "75"}, {"ScoreDisplay", "27"}, {"DelayUp", "0"}};
    assert(Is(Hotkey::PerformanceTest, "0") && Is(Hotkey::NetStats, "K"));
    assert(Is(Hotkey::ScoreDisplay, "F4") && Hotkey_Key(Hotkey::DelayUp) == VK_OEM_6);

    assert(Hotkey_Set(Hotkey::PerformanceTest, VK_HOME, &swapped) == HotkeyChange::Set);
    assert(swapped == Hotkey::Count && Is(Hotkey::PerformanceTest, "Home"));
    assert(ini["PerformanceTest"] == "36");
    assert(Hotkey_Set(Hotkey::PerformanceTest, VK_NUMPAD0, &swapped) == HotkeyChange::Set);
    assert(Is(Hotkey::PerformanceTest, "Num 7"));
    // A name the fonts cannot show.
    assert(Hotkey_Set(Hotkey::PerformanceTest, 0xBA, &swapped) == HotkeyChange::Set);
    assert(Is(Hotkey::PerformanceTest, "Key 186"));

    // A key in use is swapped: no two hotkeys share one, none is without.
    assert(Hotkey_Set(Hotkey::PerformanceTest, VK_F11, &swapped) == HotkeyChange::Swapped);
    assert(swapped == Hotkey::RestartMatch && Hotkey_Key(Hotkey::RestartMatch) == 0xBA);
    assert(ini["RestartMatch"] == "186" && ini["PerformanceTest"] == "122");
    assert(Hotkey_Set(Hotkey::PerformanceTest, VK_F11, &swapped) == HotkeyChange::Set);

    for (int vk : {0, 1, (int)VK_F1, (int)VK_F2, (int)VK_F10, (int)VK_F12, (int)VK_ESCAPE,
                   (int)VK_RETURN, (int)VK_SPACE, (int)VK_LEFT, 0xFF, 1000})
        assert(Hotkey_Set(Hotkey::PerformanceTest, vk, &swapped) == HotkeyChange::Reserved);
    assert(Hotkey_Key(Hotkey::PerformanceTest) == VK_F11);

    // Presses: its own key, not while typing, not just after being picked.
    down = VK_F8; assert(!Hotkey_Pressed(Hotkey::PerformanceTest) && down == VK_F8);
    assert(Hotkey_Pressed(Hotkey::CharacterSelect) && !Hotkey_Pressed(Hotkey::CharacterSelect));
    down = VK_F8; typing = true; assert(!Hotkey_Pressed(Hotkey::CharacterSelect)); typing = false;
    assert(!down);
    Hotkey_HoldOff();
    down = VK_F8; assert(!Hotkey_Pressed(Hotkey::CharacterSelect) && !down);
    clockMs += 250; down = VK_F8; assert(Hotkey_Pressed(Hotkey::CharacterSelect));

    assert(Hotkey_ResetAll() && Is(Hotkey::PerformanceTest, "0") && Is(Hotkey::Unpause, "P"));
    assert(ini["NetworkStats"] == "114");
    canSave = false;
    assert(Hotkey_Set(Hotkey::Unpause, 'U', &swapped) == HotkeyChange::NotSaved);
    assert(Is(Hotkey::Unpause, "U") && ini["Unpause"] == "80");
}
'''


@unittest.skipUnless(shutil.which("g++"), "native g++ required")
class HotkeysTest(unittest.TestCase):
    def test_keys(self):
        source = re.sub(r"^#include .*$", "", (CODE / "hotkeys.cpp").read_text(), flags=re.M)
        with tempfile.TemporaryDirectory(prefix="hotkeys-") as temporary:
            cpp, binary = Path(temporary) / "test.cpp", Path(temporary) / "test"
            cpp.write_text(HARNESS + source + CHECKS)
            subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-I", str(CODE),
                            str(cpp), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30)

    def test_no_fixed_keys_left(self):
        # A player's hotkey read straight from its default key would ignore the setting.
        for path in CODE.glob("*.cpp"):
            if path.name == "exception.cpp":
                continue # its crash test key is for debugging, and not called
            source = path.read_text()
            for key in ("'0'", "'P'", "VK_F3", "VK_F4", "VK_F8", "VK_F9", "VK_F11",
                        "VK_OEM_4", "VK_OEM_6"):
                self.assertFalse(f"KeyPressed({key})" in source, f"{path.name}: {key}")


if __name__ == "__main__":
    unittest.main()
