#include "hotkeys.h"
#include "framestepper.h"
#include "lobby_flow.h"
#include "../IniSafe.h"
#include "../imgui/imgui.h"
#include <Windows.h>
#include <atomic>
#include <cstdio>
#include <cstdint>
#include <cstring>

extern void HookLog(const char* fmt, ...);

namespace {
constexpr char kSection[] = "Hotkeys";

struct Definition {
    const char* iniKey;
    int defaultKey;
};
constexpr Definition kHotkeys[kHotkeyCount] = {
    {"PerformanceTest", '0'},
    {"NetworkStats", VK_F3},
    {"ScoreDisplay", VK_F4},
    {"RestartMatch", VK_F11},
    {"CharacterSelect", VK_F8},
    {"RandomTeams", VK_F9},
    {"DelayDown", VK_OEM_4}, // [
    {"DelayUp", VK_OEM_6},   // ]
    {"Unpause", 'P'},
};

// Set on the game thread, read on the overlay's.
std::atomic<int> g_keys[kHotkeyCount];
std::atomic<uint64_t> g_holdOffUntil{0};
constexpr uint64_t kHoldOffMs = 250;

// Keys that keep what they do: the debug keys, Steam's screenshot key, and
// what the menus are worked with. Restart Match on Enter would go off with
// every choice made in the pause menu.
bool Reserved(int vk)
{
    switch (vk) {
    case VK_F1: case VK_F2: case VK_F5: case VK_F6: case VK_F7: case VK_F10: case VK_F12:
    case VK_ESCAPE: case VK_RETURN: case VK_SPACE:
    case VK_UP: case VK_DOWN: case VK_LEFT: case VK_RIGHT:
        return true;
    }
    return vk < VK_BACK || vk >= 0xFF; // mouse buttons and no key at all
}

void GetIniPath(char (&path)[MAX_PATH])
{
    const DWORD length = GetModuleFileNameA(nullptr, path, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        path[0] = '\0';
        return;
    }
    char* slash = strrchr(path, '\\');
    char* name = slash ? slash + 1 : path;
    snprintf(name, MAX_PATH - (name - path), "Timestone.ini");
}

// The ini is read at the first use, whichever thread that is on.
std::atomic<int>* Keys()
{
    static const bool loaded = [] {
        char path[MAX_PATH];
        GetIniPath(path);
        for (int i = 0; i < kHotkeyCount; ++i) {
            const int vk = static_cast<int>(GetPrivateProfileIntA(
                kSection, kHotkeys[i].iniKey, kHotkeys[i].defaultKey, path));
            g_keys[i].store(Reserved(vk) ? kHotkeys[i].defaultKey : vk, std::memory_order_relaxed);
        }
        return true;
    }();
    (void)loaded;
    return g_keys;
}

bool Save()
{
    char path[MAX_PATH];
    GetIniPath(path);
    IniSafe_Entry entries[kHotkeyCount];
    for (int i = 0; i < kHotkeyCount; ++i)
        entries[i] = {kSection, kHotkeys[i].iniKey, std::to_string(g_keys[i].load())};
    if (path[0] && IniSafe_WriteBatch(entries, kHotkeyCount, path)) return true;
    HookLog("Hotkeys: could not save them to %s\n", path);
    return false;
}
} // namespace

int Hotkey_Key(Hotkey hotkey)
{
    return Keys()[static_cast<int>(hotkey)].load(std::memory_order_relaxed);
}

HotkeyName Hotkey_Name(Hotkey hotkey)
{
    HotkeyName name = {};
    const int vk = Hotkey_Key(hotkey);
    if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) {
        name.text[0] = static_cast<char>(vk);
        return name;
    }
    if (vk >= VK_F1 && vk <= VK_F24) {
        snprintf(name.text, sizeof(name.text), "F%d", vk - VK_F1 + 1);
        return name;
    }
    // These share a scan code with a numpad key, or with the left-hand key of
    // a pair; the extended bit tells them apart.
    const bool extended = (vk >= VK_PRIOR && vk <= VK_HOME) || vk == VK_INSERT ||
        vk == VK_DELETE || vk == VK_DIVIDE || vk == VK_NUMLOCK || vk == VK_RCONTROL ||
        vk == VK_RMENU || vk == VK_LWIN || vk == VK_RWIN || vk == VK_APPS;
    const LONG scan = static_cast<LONG>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC) & 0xFF);
    WCHAR wide[sizeof(name.text)] = {};
    const int length = scan ? GetKeyNameTextW((scan << 16) | (extended ? 1 << 24 : 0), wide,
                                              static_cast<int>(sizeof(name.text))) : 0;
    // Windows names keys in its own language, and the fonts here may not
    // have the letters.
    bool plain = length > 0;
    for (int i = 0; plain && i < length; ++i) {
        plain = wide[i] >= 0x20 && wide[i] < 0x7F;
        name.text[i] = static_cast<char>(wide[i]);
    }
    if (!plain) snprintf(name.text, sizeof(name.text), "Key %d", vk);
    return name;
}

bool Hotkey_Pressed(Hotkey hotkey)
{
    if (!KeyPressed(Hotkey_Key(hotkey))) return false;
    return GetTickCount64() >= g_holdOffUntil.load(std::memory_order_relaxed) &&
           !ImGui::GetIO().WantTextInput && !LobbyFlow_WantsText();
}

HotkeyChange Hotkey_Set(Hotkey hotkey, int vk, Hotkey* swapped)
{
    *swapped = Hotkey::Count;
    if (Reserved(vk)) return HotkeyChange::Reserved;
    std::atomic<int>* const keys = Keys();
    std::atomic<int>& key = keys[static_cast<int>(hotkey)];
    for (int i = 0; i < kHotkeyCount; ++i) {
        if (i == static_cast<int>(hotkey) || keys[i].load() != vk) continue;
        keys[i].store(key.load());
        *swapped = static_cast<Hotkey>(i);
    }
    key.store(vk);
    if (!Save()) return HotkeyChange::NotSaved;
    return *swapped == Hotkey::Count ? HotkeyChange::Set : HotkeyChange::Swapped;
}

bool Hotkey_ResetAll()
{
    std::atomic<int>* const keys = Keys();
    for (int i = 0; i < kHotkeyCount; ++i) keys[i].store(kHotkeys[i].defaultKey);
    return Save();
}

void Hotkey_HoldOff()
{
    g_holdOffUntil.store(GetTickCount64() + kHoldOffMs, std::memory_order_relaxed);
}
