#include "../pch.h"
#include "lobby_challenger.h"

#include "mk10utils.h"

#include <Windows.h>
#include <cstdint>

extern void HookLog(const char* fmt, ...);

namespace lobby {

namespace {

// What the native fight request does when an opponent is found during an
// offline battle (cNetAcBase__updateChallengerMatchmaking 0x140260210, whose
// phase 10 is entered through 0x14025E820): it loads the banner's layout,
// puts a plain uScheduler playing it on move line 0x18, asks sGameUi for the
// battle pause and plays the sounds; at frame 190 of the layout it plays one
// more voice, and when the layout has run out it lifts the pause and changes
// area.
constexpr char kBannerLayout[] = "ui\\game\\ga_nar_here\\ga_nar_here";
constexpr uintptr_t SRESOURCE_GET_INSTANCE = 0x140001B10;
constexpr uintptr_t SRESOURCE_VT_CREATE = 0x60;         // (this, DTI, path, flags)
constexpr uintptr_t RSCHEDULER_DTI = 0x140E17830;
constexpr uintptr_t CRESOURCE_RELEASE = 0x14050D5A0;    // (resource)
constexpr uintptr_t USCHEDULER_NEW = 0x14050D720;       // (size, alignment)
constexpr uintptr_t USCHEDULER_CTOR = 0x14050D5F0;
constexpr uintptr_t USCHEDULER_SET_DATA = 0x14050F3C0;  // (this, rScheduler)
constexpr uintptr_t USCHEDULER_SET_PAUSE = 0x14050F550; // (this, bool)
constexpr uintptr_t USCHEDULER_GET_FRAME = 0x1401F8A70;
constexpr uintptr_t USCHEDULER_GET_FRAME_MAX = 0x14050ED20;
constexpr size_t USCHEDULER_SIZE = 0x78;
constexpr size_t USCHEDULER_BYTE_51 = 0x51;             // cleared by the native code (0x140138EF0)
constexpr uintptr_t SUNIT_GET_INSTANCE = 0x140003160;
constexpr uintptr_t SUNIT_ADD_BOTTOM = 0x14051A6B0;     // (this, move line, unit, 0)
constexpr uint32_t kBannerMoveLine = 0x18;
constexpr uintptr_t SGAMEUI_GET_INSTANCE = 0x140001AC0;
constexpr uintptr_t SGAMEUI_REQUEST_PAUSE = 0x1402BF730; // (this, bool, reason)
constexpr uintptr_t MTOBJECT_IS_ALIVE = 0x140001B80;
constexpr uintptr_t CUNIT_VT_KILL = 0x78;
// The sounds: the battle's voices and music stopped, then the jingle and the
// announcer. Its one argument is the fight request's own object, of which it
// only writes the voice handle at +0x118 and a byte at +0x128.
constexpr uintptr_t CHALLENGER_PLAY_SOUNDS = 0x14025FB20;
constexpr uintptr_t GSOUND_GET_INSTANCE = 0x140003AA0;
constexpr uintptr_t GSOUND_RESOLVE_SOUND_REF = 0x1402AA2B0; // (this, cRef* out, index)
constexpr uintptr_t GSOUND_PLAY_ORDINARY_VOICE = 0x1402AAC40; // (this, cRef* out, ref, id, 0, 1.0f, owner)
constexpr uint32_t kLateVoiceFrame = 0xBE;
constexpr uint32_t kLateVoiceBank = 8;
constexpr uint32_t kLateVoice = 9;
// Should the layout never report its end, the banner still comes down.
constexpr ULONGLONG kBannerLimitMs = 8000;

void* g_banner = nullptr;
// The unit's class as it was made: an area change kills every unit, and its
// memory can be another unit's by the time the banner is looked at again.
void* g_bannerClass = nullptr;
bool g_lateVoicePlayed = false;
ULONGLONG g_startTick = 0;

template <typename T>
T Native(uintptr_t address)
{
    return reinterpret_cast<T>(_addr(address));
}

void RequestPause(bool paused)
{
    using GetInstance = void*(__fastcall*)();
    using Request = void(__fastcall*)(void*, char, uint8_t);
    if (void* gameUi = Native<GetInstance>(SGAMEUI_GET_INSTANCE)())
        Native<Request>(SGAMEUI_REQUEST_PAUSE)(gameUi, paused ? 1 : 0, 0);
}

bool BannerAlive()
{
    using IsAlive = bool(__fastcall*)(void*);
    return g_banner && *reinterpret_cast<void**>(g_banner) == g_bannerClass &&
           Native<IsAlive>(MTOBJECT_IS_ALIVE)(g_banner);
}

} // namespace

bool Challenger_Begin()
{
    if (g_banner) return true;
    using GetInstance = void*(__fastcall*)();
    void* resources = Native<GetInstance>(SRESOURCE_GET_INSTANCE)();
    void* units = Native<GetInstance>(SUNIT_GET_INSTANCE)();
    if (!resources || !units) return false;
    using Create = void*(__fastcall*)(void*, void*, const char*, uint32_t);
    void* layout = (*reinterpret_cast<Create*>(*reinterpret_cast<uint8_t**>(resources) +
                                               SRESOURCE_VT_CREATE))(
        resources, reinterpret_cast<void*>(_addr(RSCHEDULER_DTI)), kBannerLayout, 1);
    if (!layout) {
        HookLog("LobbyChallenger: the banner layout is not loaded here\n");
        return false;
    }
    using New = void*(__fastcall*)(size_t, size_t);
    using Ctor = void*(__fastcall*)(void*);
    void* memory = Native<New>(USCHEDULER_NEW)(USCHEDULER_SIZE, 0x10);
    void* banner = memory ? Native<Ctor>(USCHEDULER_CTOR)(memory) : nullptr;
    if (banner) {
        using SetData = void(__fastcall*)(void*, void*);
        using SetPause = void(__fastcall*)(void*, char);
        using AddBottom = void(__fastcall*)(void*, uint32_t, void*, uint32_t);
        Native<SetData>(USCHEDULER_SET_DATA)(banner, layout);
        Native<SetPause>(USCHEDULER_SET_PAUSE)(banner, 0);
        *(static_cast<uint8_t*>(banner) + USCHEDULER_BYTE_51) = 0;
        Native<AddBottom>(SUNIT_ADD_BOTTOM)(units, kBannerMoveLine, banner, 0);
        RequestPause(true);
        static uint8_t scratch[0x200];
        memset(scratch, 0, sizeof(scratch));
        using PlaySounds = void(__fastcall*)(void*);
        Native<PlaySounds>(CHALLENGER_PLAY_SOUNDS)(scratch);
    }
    using Release = void(__fastcall*)(void*);
    Native<Release>(CRESOURCE_RELEASE)(layout); // the unit holds its own reference
    if (!banner) {
        HookLog("LobbyChallenger: the banner unit could not be made\n");
        return false;
    }
    g_banner = banner;
    g_bannerClass = *reinterpret_cast<void**>(banner);
    g_lateVoicePlayed = false;
    g_startTick = GetTickCount64();
    HookLog("LobbyChallenger: banner up\n");
    return true;
}

bool Challenger_Tick()
{
    if (!g_banner) return false;
    if (!BannerAlive()) {
        // An area change took the unit; the pause asked for it is still ours.
        RequestPause(false);
        g_banner = nullptr;
        return false;
    }
    using GetFrame = uint32_t(__fastcall*)(void*);
    const uint32_t frame = Native<GetFrame>(USCHEDULER_GET_FRAME)(g_banner);
    const uint32_t last = Native<GetFrame>(USCHEDULER_GET_FRAME_MAX)(g_banner);
    if ((last && frame >= last) || GetTickCount64() - g_startTick > kBannerLimitMs) return false;
    if (frame >= kLateVoiceFrame && !g_lateVoicePlayed) {
        g_lateVoicePlayed = true;
        using GetInstance = void*(__fastcall*)();
        using ResolveRef = void*(__fastcall*)(void*, void*, uint32_t);
        using PlayVoice = void*(__fastcall*)(void*, void*, void*, uint32_t, uint64_t, float, void*);
        if (void* sound = Native<GetInstance>(GSOUND_GET_INSTANCE)()) {
            alignas(16) uint8_t ref[32] = {};
            alignas(16) uint8_t handle[32] = {};
            void* bank = Native<ResolveRef>(GSOUND_RESOLVE_SOUND_REF)(sound, ref, kLateVoiceBank);
            Native<PlayVoice>(GSOUND_PLAY_ORDINARY_VOICE)(sound, handle, bank, kLateVoice, 0, 1.0f,
                                                         nullptr);
        }
    }
    return true;
}

void Challenger_End()
{
    if (!g_banner) return;
    RequestPause(false);
    if (BannerAlive()) {
        using Kill = void(__fastcall*)(void*);
        (*reinterpret_cast<Kill*>(*reinterpret_cast<uint8_t**>(g_banner) + CUNIT_VT_KILL))(g_banner);
    }
    g_banner = nullptr;
}

void Challenger_Forget()
{
    g_banner = nullptr;
}

} // namespace lobby
