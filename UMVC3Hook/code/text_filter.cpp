#include "text_filter.h"

#include "launchmenu_utils.h"
#include "steam_lobby.h"
#include "../IniSafe.h"
#include <Windows.h>
#include <atomic>
#include <cstring>
#include <string>
#include <unordered_map>

extern void HookLog(const char* fmt, ...);

namespace {

// Steam's ETextFilteringContext.
constexpr int kContextChat = 2, kContextName = 3;
// The same text is drawn every frame: what Steam made of it is kept. Steam's
// answer can change (its preferences page, a new friend), so not for long.
constexpr size_t kMaxCached = 2048;
constexpr ULONGLONG kCacheLifeMs = 15000;

std::atomic<int> g_mode{-1}; // -1: not read from the ini yet
std::atomic<uint32_t> g_generation{0};
SRWLOCK g_lock = SRWLOCK_INIT;
std::unordered_map<std::string, std::string> g_cache; // empty value: shown as it is
ULONGLONG g_cacheBorn = 0;

void CopyCut(char* out, size_t capacity, const std::string& text)
{
    size_t length = text.size() < capacity ? text.size() : capacity - 1;
    // Not through the middle of a UTF-8 sequence.
    while (length > 0 && length < text.size() &&
           (static_cast<unsigned char>(text[length]) & 0xC0) == 0x80)
        --length;
    memcpy(out, text.data(), length);
    out[length] = '\0';
}

} // namespace

int TextFilter_SteamFilters()
{
    // Asked for every frame a settings screen is up; Steam's preferences can
    // be changed while the game runs, so the answer is kept only briefly.
    static std::atomic<int> answer{-1};
    static std::atomic<ULONGLONG> asked{0};
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG last = asked.load(std::memory_order_relaxed);
    if (last && now - last < 5000) return answer.load(std::memory_order_relaxed);
    asked.store(now ? now : 1, std::memory_order_relaxed);
    int result = -1;
    if (SteamLobby_TextFilterAvailable()) {
        char out[32];
        result = SteamLobby_FilterText(kContextChat, 0, "FUCK", out, sizeof(out)) > 0 ? 1 : 0;
    }
    answer.store(result, std::memory_order_relaxed);
    return result;
}

TextFilterMode TextFilter_GetMode()
{
    int mode = g_mode.load(std::memory_order_relaxed);
    if (mode < 0) {
        char path[MAX_PATH] = {};
        LaunchMenuUtils::GetSettingsPath(path, sizeof(path));
        mode = path[0] ? static_cast<int>(GetPrivateProfileIntA("Lobby", "TextFilter", 2, path)) : 2;
        if (mode != 0) mode = 2; // 1 was "on" for a while: it reads as auto
        int unread = -1;
        if (!g_mode.compare_exchange_strong(unread, mode)) mode = unread;
    }
    return static_cast<TextFilterMode>(mode);
}

bool TextFilter_SetMode(TextFilterMode mode)
{
    const int value = static_cast<int>(mode);
    if (value != 0 && value != 2) return false;
    g_mode.store(value, std::memory_order_relaxed);
    AcquireSRWLockExclusive(&g_lock);
    g_cache.clear();
    ReleaseSRWLockExclusive(&g_lock);
    g_generation.fetch_add(1, std::memory_order_relaxed);
    char path[MAX_PATH] = {};
    LaunchMenuUtils::GetSettingsPath(path, sizeof(path));
    const char text[2] = {static_cast<char>('0' + value), '\0'};
    if (!path[0] || !IniSafe_WriteString("Lobby", "TextFilter", text, path)) {
        HookLog("TextFilter: failed to save the text filter setting\n");
        return false;
    }
    return true;
}

uint32_t TextFilter_Generation()
{
    return g_generation.load(std::memory_order_relaxed);
}

const char* TextFilter_Show(TextFilterKind kind, uint64_t author, const char* text,
                            char* buffer, size_t capacity)
{
    if (!text || !text[0] || !buffer || capacity == 0) return text;
    const TextFilterMode mode = TextFilter_GetMode();
    if (mode == TextFilterMode::Off || !SteamLobby_TextFilterAvailable()) return text;
    // Steam is told whose the text is: it leaves alone what its user's
    // preferences say to leave alone, a friend's text for one.
    const uint64_t source = author;
    const int context = kind == TextFilterKind::Chat ? kContextChat : kContextName;

    std::string key(reinterpret_cast<const char*>(&source), sizeof(source));
    key += static_cast<char>(context);
    key += text;

    const ULONGLONG now = GetTickCount64();
    AcquireSRWLockExclusive(&g_lock);
    if (g_cache.size() >= kMaxCached || now - g_cacheBorn > kCacheLifeMs) {
        g_cache.clear();
        g_cacheBorn = now;
    }
    auto found = g_cache.find(key);
    if (found == g_cache.end()) {
        // A filtered character can come back as a longer one.
        std::string filtered(strlen(text) * 4 + 16, '\0');
        const int changed = SteamLobby_FilterText(context, source, text, filtered.data(),
                                                  static_cast<uint32_t>(filtered.size()));
        filtered.resize(changed > 0 ? strlen(filtered.c_str()) : 0);
        if (filtered == text) filtered.clear();
        found = g_cache.emplace(std::move(key), std::move(filtered)).first;
    }
    const bool same = found->second.empty();
    if (!same) CopyCut(buffer, capacity, found->second);
    ReleaseSRWLockExclusive(&g_lock);
    return same ? text : buffer;
}
