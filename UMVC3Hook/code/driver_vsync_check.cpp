// See driver_vsync_check.h.
#include "driver_vsync_check.h"

#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>

extern void HookLog(const char* fmt, ...);

namespace {

// ---------------------------------------------------------------------------
// NVIDIA. The driver ships nvapi64.dll, whose one export hands out its
// functions by id. The ids, structures and setting values below are copied
// from NVIDIA's published headers (github.com/NVIDIA/nvapi: nvapi.h,
// nvapi_interface.h, NvApiDriverSettings.h), so the SDK is not needed.
// ---------------------------------------------------------------------------

typedef uint16_t NvUnicodeString[2048];

enum : uint32_t {
    kNvInitialize = 0x0150E828,
    kNvCreateSession = 0x0694D52E,
    kNvDestroySession = 0xDAD9CFF8,
    kNvLoadSettings = 0x375DBD6B,
    kNvFindApplicationByName = 0xEEE566B2,
    kNvGetCurrentGlobalProfile = 0x617BFF9F,
    kNvGetBaseProfile = 0xDA8466A0,
    kNvGetSetting = 0x73BF8338,
};

struct NvBinarySetting {
    uint32_t valueLength;
    uint8_t valueData[4096];
};

#pragma pack(push, 4)
struct NvSetting { // NVDRS_SETTING_V1
    uint32_t version;
    NvUnicodeString settingName;
    uint32_t settingId;
    uint32_t settingType;     // 0 is a DWORD
    uint32_t settingLocation; // 0 this profile, 1 global, 2 base, 3 driver default
    uint32_t isCurrentPredefined;
    uint32_t isPredefinedValid;
    union {
        uint32_t u32PredefinedValue;
        NvBinarySetting binaryPredefinedValue;
        NvUnicodeString wszPredefinedValue;
        uint64_t u64PredefinedValue;
    };
    union {
        uint32_t u32CurrentValue;
        NvBinarySetting binaryCurrentValue;
        NvUnicodeString wszCurrentValue;
        uint64_t u64CurrentValue;
    };
};
#pragma pack(pop)

struct NvApplication { // NVDRS_APPLICATION_V4
    uint32_t version;
    uint32_t isPredefined;
    NvUnicodeString appName;
    NvUnicodeString userFriendlyName;
    NvUnicodeString launcher;
    NvUnicodeString fileInFolder;
    uint32_t flags;
    NvUnicodeString commandLine;
};

// The driver checks each structure's size through its version field, so a
// layout that drifted from the header would be refused, not misread.
static_assert(sizeof(NvSetting) == 12320, "NVDRS_SETTING_V1 layout");
static_assert(sizeof(NvApplication) == 20492, "NVDRS_APPLICATION_V4 layout");
constexpr uint32_t kNvSettingVersion = sizeof(NvSetting) | (1u << 16);
constexpr uint32_t kNvApplicationVersion = sizeof(NvApplication) | (4u << 16);

typedef int (*NvInitializeFn)();
typedef int (*NvSessionFn)(void** session);
typedef int (*NvSessionUseFn)(void* session);
typedef int (*NvFindApplicationFn)(void* session, uint16_t* name, void** profile,
                                   NvApplication* application);
typedef int (*NvProfileFn)(void* session, void** profile);
typedef int (*NvGetSettingFn)(void* session, void* profile, uint32_t id, NvSetting* setting);

// The settings that can make Present wait or hold the frame rate down.
enum : uint32_t {
    kNvVsyncMode = 0x00A879CF,       // "Vertical sync"
    kNvFrameRateLimit = 0x10835002,  // "Max Frame Rate"; 0 is off
    kNvPrerenderLimit = 0x007BA09E,  // "Low Latency Mode" / pre-rendered frames
    kNvVsyncTearControl = 0x005A375C, // adaptive vsync
    kNvVrrMode = 0x1194F158,         // G-SYNC mode for this application
    kNvVrrControl = 0x10A879CE,      // variable refresh allowed
};

const char* NvVsyncName(uint32_t value)
{
    switch (value) {
    case 0x60925292: return "the game decides";
    case 0x08416747: return "FORCED OFF";
    case 0x47814940: return "FORCED ON";
    case 0x32610244: return "FORCED ON at half the refresh rate";
    case 0x71271021: return "FORCED ON at a third of the refresh rate";
    case 0x13245256: return "FORCED ON at a quarter of the refresh rate";
    case 0x18888888: return "fast";
    default: return "not a known value";
    }
}

const char* NvLocationName(uint32_t location)
{
    switch (location) {
    case 0: return "the game's profile";
    case 1: return "the global profile";
    case 2: return "the base profile";
    case 3: return "the driver's default";
    default: return "somewhere unknown";
    }
}

// The profiles a setting is looked for in, in the order the driver applies
// them: the game's own if one names it, then the global one, then the base.
// A profile only answers for what was set in it: anything else comes back as
// "setting not found" (first seen 2026-12-20, every setting of a machine with
// nothing changed), and then the driver's default applies.
constexpr int kNvSettingNotFound = -160;
struct NvProfile { void* handle; const char* name; };
NvProfile g_nvProfiles[3] = {};
int g_nvProfileCount = 0;

// One setting as text, from the first profile that holds it.
void NvDescribe(NvGetSettingFn getSetting, void* session, uint32_t id,
                NvSetting* setting, char* out, size_t size)
{
    int status = kNvSettingNotFound;
    const char* holder = "";
    for (int i = 0; i < g_nvProfileCount && status == kNvSettingNotFound; ++i) {
        std::memset(setting, 0, sizeof(*setting));
        setting->version = kNvSettingVersion;
        status = getSetting(session, g_nvProfiles[i].handle, id, setting);
        holder = g_nvProfiles[i].name;
    }
    if (status == kNvSettingNotFound) {
        std::snprintf(out, size, "not set (the driver's default applies)");
        return;
    }
    if (status != 0) {
        std::snprintf(out, size, "not read (status %d)", status);
        return;
    }
    if (setting->settingType != 0) {
        std::snprintf(out, size, "not a number (type %u)", setting->settingType);
        return;
    }
    const uint32_t value = setting->u32CurrentValue;
    // The profile asked says where its answer came from; when that is the
    // profile itself, it is named.
    const char* from = setting->settingLocation == 0 ? holder
                                                     : NvLocationName(setting->settingLocation);
    if (id == kNvVsyncMode)
        std::snprintf(out, size, "%s (0x%08X, from %s)", NvVsyncName(value), value, from);
    else if (id == kNvFrameRateLimit && value)
        std::snprintf(out, size, "LIMITED TO %u fps (from %s)", value, from);
    else if (id == kNvFrameRateLimit)
        std::snprintf(out, size, "off (from %s)", from);
    else
        std::snprintf(out, size, "0x%08X (from %s)", value, from);
}

// False when the machine has no NVIDIA driver that answers.
bool LogNvidia()
{
    const HMODULE module = LoadLibraryA("nvapi64.dll");
    if (!module) return false;
    typedef void* (*QueryFn)(uint32_t id);
    const auto query = reinterpret_cast<QueryFn>(
        reinterpret_cast<void*>(GetProcAddress(module, "nvapi_QueryInterface")));
    if (!query) {
        HookLog("Driver settings: NVIDIA: nvapi64.dll has no query function\n");
        return true;
    }
    // Any of these can be missing from a given driver (or from a stand-in
    // nvapi under Wine), so each is checked before it is called.
    const auto initialize = reinterpret_cast<NvInitializeFn>(query(kNvInitialize));
    const auto createSession = reinterpret_cast<NvSessionFn>(query(kNvCreateSession));
    const auto destroySession = reinterpret_cast<NvSessionUseFn>(query(kNvDestroySession));
    const auto loadSettings = reinterpret_cast<NvSessionUseFn>(query(kNvLoadSettings));
    const auto findApplication =
        reinterpret_cast<NvFindApplicationFn>(query(kNvFindApplicationByName));
    const auto globalProfile = reinterpret_cast<NvProfileFn>(query(kNvGetCurrentGlobalProfile));
    const auto baseProfile = reinterpret_cast<NvProfileFn>(query(kNvGetBaseProfile));
    const auto getSetting = reinterpret_cast<NvGetSettingFn>(query(kNvGetSetting));
    if (!initialize || !createSession || !destroySession || !loadSettings || !getSetting ||
        (!findApplication && !globalProfile && !baseProfile)) {
        HookLog("Driver settings: NVIDIA: this driver does not offer its settings to read\n");
        return true;
    }
    int status = initialize();
    if (status != 0) {
        // A driver left behind by an NVIDIA card no longer in the machine.
        HookLog("Driver settings: NVIDIA: the settings library would not start (status %d)\n",
                status);
        return false;
    }
    void* session = nullptr;
    status = createSession(&session);
    if (status != 0 || !session) {
        HookLog("Driver settings: NVIDIA: no settings session (status %d)\n", status);
        return true;
    }
    status = loadSettings(session);
    if (status != 0) {
        HookLog("Driver settings: NVIDIA: the settings would not load (status %d)\n", status);
        destroySession(session);
        return true;
    }

    // The profile the driver uses for this executable: the one that names it
    // by its full path, else the global one.
    static NvApplication application; // too large for the stack
    static NvSetting setting;
    static NvUnicodeString path;
    int findStatus = -1;
    wchar_t wide[MAX_PATH] = {};
    const DWORD length = GetModuleFileNameW(nullptr, wide, MAX_PATH);
    g_nvProfileCount = 0;
    bool named = false;
    void* profile = nullptr;
    if (findApplication && length > 0 && length < MAX_PATH) {
        std::memset(path, 0, sizeof(path));
        for (DWORD i = 0; i < length; ++i) path[i] = static_cast<uint16_t>(wide[i]);
        std::memset(&application, 0, sizeof(application));
        application.version = kNvApplicationVersion;
        findStatus = findApplication(session, path, &profile, &application);
        if (findStatus == 0 && profile) {
            g_nvProfiles[g_nvProfileCount++] = {profile, "the game's profile"};
            named = true;
        }
    }
    profile = nullptr;
    if (globalProfile && globalProfile(session, &profile) == 0 && profile)
        g_nvProfiles[g_nvProfileCount++] = {profile, "the global profile"};
    profile = nullptr;
    if (baseProfile && baseProfile(session, &profile) == 0 && profile &&
        (!g_nvProfileCount || g_nvProfiles[g_nvProfileCount - 1].handle != profile))
        g_nvProfiles[g_nvProfileCount++] = {profile, "the base profile"};
    if (!g_nvProfileCount) {
        HookLog("Driver settings: NVIDIA: no profile to read (looking for the game gave "
                "status %d)\n", findStatus);
        destroySession(session);
        return true;
    }
    const char* which = named ? "a profile names the game" : "no profile names the game";

    char vsync[96], limit[96], prerender[64], tear[64], vrrMode[64], vrrControl[64];
    NvDescribe(getSetting, session, kNvVsyncMode, &setting, vsync, sizeof(vsync));
    NvDescribe(getSetting, session, kNvFrameRateLimit, &setting, limit, sizeof(limit));
    NvDescribe(getSetting, session, kNvPrerenderLimit, &setting, prerender,
               sizeof(prerender));
    NvDescribe(getSetting, session, kNvVsyncTearControl, &setting, tear, sizeof(tear));
    NvDescribe(getSetting, session, kNvVrrMode, &setting, vrrMode, sizeof(vrrMode));
    NvDescribe(getSetting, session, kNvVrrControl, &setting, vrrControl,
               sizeof(vrrControl));
    HookLog("Driver settings: NVIDIA (%s): vertical sync %s | max frame rate %s | "
            "low latency / pre-rendered frames %s | vsync tear control %s | G-SYNC mode %s | "
            "variable refresh %s\n",
            which, vsync, limit, prerender, tear, vrrMode, vrrControl);
    destroySession(session);
    return true;
}

// ---------------------------------------------------------------------------
// AMD. The control panel's global "Wait for Vertical Refresh" is kept with
// the display adapter's driver settings in the registry, as a digit in text:
// by reports (not AMD's documentation) 0 always off, 1 off unless the game
// asks, 2 on unless the game asks, 3 always on. The bytes are logged as they
// are. Settings made for one game alone are in a store of AMD's own that
// cannot be read from here.
// ---------------------------------------------------------------------------

void LogAmdValue(HKEY adapter, const char* adapterName, const char* subkey, const char* driver,
                 bool* found)
{
    HKEY key = nullptr;
    if (RegOpenKeyExA(adapter, subkey, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return;
    BYTE data[32] = {};
    DWORD size = sizeof(data), type = 0;
    if (RegQueryValueExA(key, "VSyncControl", nullptr, &type, data, &size) == ERROR_SUCCESS &&
        size > 0) {
        char bytes[3 * sizeof(data) + 1] = {};
        for (DWORD i = 0; i < size; ++i)
            std::snprintf(bytes + 3 * i, 4, "%02X ", data[i]);
        const char* meaning = "";
        switch (data[0]) {
        case '0': meaning = ", read as always off"; break;
        case '1': meaning = ", read as off unless the game asks"; break;
        case '2': meaning = ", read as on unless the game asks"; break;
        case '3': meaning = ", read as ALWAYS ON"; break;
        case '4': meaning = ", read as ALWAYS ON"; break;
        }
        HookLog("Driver settings: AMD, global only (\"%s\", %s\\%s): wait for vertical refresh "
                "bytes %s(type %lu)%s\n", driver, adapterName, subkey, bytes, type, meaning);
        *found = true;
    }
    RegCloseKey(key);
}

void LogAmd()
{
    HKEY adapters = nullptr;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
            "SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}",
            0, KEY_ENUMERATE_SUB_KEYS, &adapters) != ERROR_SUCCESS)
        return;
    bool found = false;
    char name[64];
    for (DWORD index = 0; index < 32; ++index) {
        DWORD nameSize = sizeof(name);
        if (RegEnumKeyExA(adapters, index, name, &nameSize, nullptr, nullptr, nullptr, nullptr)
            != ERROR_SUCCESS)
            break;
        HKEY adapter = nullptr;
        if (RegOpenKeyExA(adapters, name, 0, KEY_QUERY_VALUE, &adapter) != ERROR_SUCCESS)
            continue; // "Properties" and the like are closed to ordinary users
        char driver[128] = {};
        DWORD driverSize = sizeof(driver) - 1;
        RegQueryValueExA(adapter, "DriverDesc", nullptr, nullptr,
                         reinterpret_cast<BYTE*>(driver), &driverSize);
        LogAmdValue(adapter, name, "UMD", driver, &found);
        LogAmdValue(adapter, name, "Settings", driver, &found);
        RegCloseKey(adapter);
    }
    RegCloseKey(adapters);
    if (!found)
        HookLog("Driver settings: no NVIDIA settings library and no AMD vsync setting found; "
                "nothing to report\n");
}

DWORD WINAPI CheckThread(LPVOID)
{
    if (!LogNvidia()) LogAmd();
    return 0;
}

volatile LONG g_started = 0;

} // namespace

void DriverVsyncCheck_Log()
{
    if (InterlockedExchange(&g_started, 1)) return;
    const HANDLE thread = CreateThread(nullptr, 0, CheckThread, nullptr, 0, nullptr);
    if (thread) CloseHandle(thread);
}
