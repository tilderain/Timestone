// In-match roster selector. All selector protocol, UI, preload, and native
// roster mutation lives here; netplay only transports opaque extension packets.
#include "../pch.h"
#include "../imgui/imgui.h"
#include "../kiero/minhook/include/MinHook.h"
#include "LaunchMenu.h"
#include "lobby_flow.h"
#include "assist_names.h"
#include "chr_colors.h"
#include "framestepper.h"
#include "hotkeys.h"
#include "mk10utils.h"
#include "netplay.h"
#include "savedata.h"
#include "trainingboot.h"
#include "spectate.h"

#include <Windows.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>

extern void HookLog(const char* fmt, ...);
extern "C" int32_t Controller_GetNetFrameCount();

namespace {

constexpr uint32_t CHRSEL_MAGIC = 0x31534C43; // "CLS1"

enum ChrSelAction : uint32_t {
    CHRSEL_OPEN = 1,
    CHRSEL_UPDATE = 2,
    CHRSEL_CANCEL = 3,
    CHRSEL_COMMIT = 4,
};

struct RosterConfig {
    int32_t chars[2][3];
    int32_t colors[2][3];
    int32_t assists[2][3];
    uint8_t simpleMode[2];
    uint8_t autoJump[2];
    uint8_t voiceLanguage[2][3];
};

#pragma pack(push, 1)
struct ChrSelPacket {
    uint32_t type;
    uint32_t magic;
    uint32_t action;
    uint32_t generation;
    uint32_t session;
    uint32_t revision;
    uint32_t readyMask;
    int32_t targetFrame;
    uint32_t roundSeed;
    RosterConfig roster;
};
#pragma pack(pop)

static_assert(sizeof(ChrSelPacket) <= 256);

bool g_open = false;
bool g_pendingRoster = false;
bool g_randomizeRestartPending = false;
bool g_archiveRequestsPending = false;
bool g_fullTransitionRequested = false;
uint32_t g_session = 0;
uint32_t g_revision = 0;
uint32_t g_remoteRevision = 0;
int32_t g_pendingTargetFrame = -1;
RosterConfig g_roster = {};
RosterConfig g_pendingConfig = {};
SavedRoster g_savedRosters[3] = {};
size_t g_savedRosterCount = 0;
bool g_savedRostersLoaded = false;
int g_selectedSavedRoster[2] = {-1, -1};
char g_status[160] = {};

constexpr uintptr_t BATTLE_SETTING_GET_INSTANCE = 0x140004700;
constexpr uintptr_t CHARACTER_GET_INSTANCE = 0x140001AA0;
constexpr uintptr_t CHARACTER_GET_TEAM = 0x140001B60;
constexpr uintptr_t GAME_UI_GET_INSTANCE = 0x140001AC0;
constexpr uintptr_t SLOT_SET_CHAR_ID = 0x140146560;
constexpr uintptr_t SLOT_SET_DRAW_MODE = 0x1401461E0;
constexpr uintptr_t SLOT_SET_ASSIST = 0x140024D80;
constexpr uintptr_t CHARACTER_REQUEST_ARCHIVES = 0x140059600;
constexpr uintptr_t CHARACTER_ARCHIVES_READY = 0x1400592F0;
constexpr uintptr_t CHARACTER_ARCHIVE_LOAD_STATE = 0x140058F40;
constexpr uintptr_t CHARACTER_UPDATE_ARCHIVES = 0x14001F2E0;
constexpr uintptr_t CHARACTER_RELEASE_ARCHIVE_SLOT = 0x14001DF90;
constexpr uintptr_t CHARACTER_COLLECT_TEAM_SOUND_SLOTS = 0x140059180;
constexpr uintptr_t CHARACTER_REMAP_TEAM_SOUND = 0x140059210;
constexpr uintptr_t GAME_CONFIG_GET_INSTANCE = 0x140001AB0;
constexpr uintptr_t GAME_CONFIG_GET_LANGUAGE = 0x140004840;
constexpr uintptr_t GAME_CONFIG_GET_CHARACTER_VOICE = 0x140251BD0;
constexpr uintptr_t MAIN_GET_INSTANCE = 0x140003150;
constexpr uintptr_t MAIN_IS_PAUSED_THIS_FRAME = 0x140006B50;
constexpr uintptr_t STAGE_GET_INSTANCE = 0x1400047E0;
constexpr uintptr_t STAGE_HAS_LIVE_BODY = 0x1401F0950;
constexpr uintptr_t GAME_UI_SET_CHAR = 0x14024E160;
constexpr uintptr_t GAME_UI_SET_COLOR = 0x14024E120;
constexpr uintptr_t GAME_UI_SET_ASSIST = 0x14024E100;
constexpr uintptr_t ACTION_GET_INSTANCE = 0x140001A90;
constexpr uintptr_t ACTION_OR_GAME_FLAG = 0x14000ADD0;

using ArchivesReadyFn = uint64_t(__fastcall*)(uint64_t, int32_t, uint32_t,
                                               uint32_t, int32_t, int32_t);
ArchivesReadyFn g_originalArchivesReady = nullptr;
bool g_archiveReadyHookAttempted = false;
bool g_resetDiagnosticsActive = false;

uint64_t __fastcall HookArchivesReady(uint64_t characters, int32_t character,
                                      uint32_t color, uint32_t soundVariant,
                                      int32_t teamSoundA, int32_t teamSoundB)
{
    // Native aggregate readiness treats a missing cache record as ready. Keep
    // reset step 3 waiting until every replacement request owns a cache slot.
    if (g_archiveRequestsPending)
        return 0;
    return g_originalArchivesReady(characters, character, color, soundVariant,
                                   teamSoundA, teamSoundB);
}

void EnsureArchiveReadyHook()
{
    if (g_archiveReadyHookAttempted)
        return;
    g_archiveReadyHookAttempted = true;
    MH_STATUS status = MH_Initialize();
    if (status != MH_OK && status != MH_ERROR_ALREADY_INITIALIZED) {
        HookLog("ChrSelImGui: failed to initialize archive readiness hook (%d)\n", status);
        return;
    }
    status = MH_CreateHook((void*)_addr(CHARACTER_ARCHIVES_READY),
                           (void*)&HookArchivesReady,
                           (void**)&g_originalArchivesReady);
    if (status != MH_OK) {
        HookLog("ChrSelImGui: failed to create archive readiness hook (%d)\n", status);
        return;
    }
    status = MH_EnableHook((void*)_addr(CHARACTER_ARCHIVES_READY));
    if (status != MH_OK && status != MH_ERROR_ENABLED) {
        HookLog("ChrSelImGui: failed to enable archive readiness hook (%d)\n", status);
        return;
    }
}

void LogResetState()
{
    if (!g_resetDiagnosticsActive)
        return;

    using GetInstanceFn = uint64_t(__fastcall*)();
    using LoadStateFn = uint32_t(__fastcall*)(uint64_t, uint32_t, uint32_t, uint32_t);
    using StageReadyFn = bool(__fastcall*)(uint64_t);
    const uint64_t action = ((GetInstanceFn)_addr(ACTION_GET_INSTANCE))();
    if (!action)
        return;

    const int32_t step = *(int32_t*)(action + 0xD8);
    const int32_t order = *(int32_t*)(action + 0xDC);
    const int32_t stepFrame = *(int32_t*)(action + 0xF0);
    bool paused = false;
    if (step == 12 && stepFrame == 3) {
        const uint64_t main = ((GetInstanceFn)_addr(MAIN_GET_INSTANCE))();
        using IsPausedFn = bool(__fastcall*)(uint64_t);
        paused = main && ((IsPausedFn)_addr(MAIN_IS_PAUSED_THIS_FRAME))(main);
        const uint64_t characters = ((GetInstanceFn)_addr(CHARACTER_GET_INSTANCE))();
        if (characters) {
            // sCharacter::move is not dispatched while the training-reset
            // state machine waits here, so advance its archive table directly.
            using UpdateArchivesFn = void(__fastcall*)(uint64_t);
            ((UpdateArchivesFn)_addr(CHARACTER_UPDATE_ARCHIVES))(characters + 0x600);
        }
    }
    static int32_t lastStep = -1;
    static int32_t lastStepFrame = -1;
    static ULONGLONG lastLogTick = 0;
    const bool changed = step != lastStep || stepFrame != lastStepFrame;
    const ULONGLONG now = GetTickCount64();
    const bool shouldLog = changed || now - lastLogTick >= 5000;
    if (shouldLog) {
        lastLogTick = now;
        HookLog("ChrSelImGui: reset state step=%d order=%d subframe=%d restartMode=%d flags=0x%08X paused=%d\n",
                step, order, stepFrame, *(int32_t*)(action + 0x118),
                *(uint32_t*)(action + 0xC4), paused);
    }
    lastStep = step;
    lastStepFrame = stepFrame;

    if (step == 12 && stepFrame == 3 && shouldLog) {
        const uint64_t characters = ((GetInstanceFn)_addr(CHARACTER_GET_INSTANCE))();
        const uint64_t stage = ((GetInstanceFn)_addr(STAGE_GET_INSTANCE))();
        const bool archivesReady = characters && g_originalArchivesReady &&
            g_originalArchivesReady(characters, -1, 0, 0, 0, 0);
        const bool stageReady = stage &&
            ((StageReadyFn)_addr(STAGE_HAS_LIVE_BODY))(stage);
        HookLog("ChrSelImGui: reset wait stageReady=%d archivesReady=%d rebuildArcOrder=%d pendingRequests=%d\n",
                stageReady, archivesReady,
                characters ? *(int32_t*)(characters + 0x1210) : -999,
                g_archiveRequestsPending);
        if (characters) {
            LoadStateFn loadState = (LoadStateFn)_addr(CHARACTER_ARCHIVE_LOAD_STATE);
            for (int team = 0; team < 2; ++team) {
                for (int member = 0; member < 3; ++member) {
                    const int character = g_pendingConfig.chars[team][member];
                    const int color = g_pendingConfig.colors[team][member];
                    HookLog("ChrSelImGui: archive state team=%d member=%d char=%d c1=%u c2=%u c3=%u c4=%u\n",
                            team, member, character,
                            loadState(characters, 1, character, color),
                            loadState(characters, 2, character, color),
                            loadState(characters, 3, character, color),
                            loadState(characters, 4, character,
                                      g_pendingConfig.voiceLanguage[team][member]));
                }
            }
        }
    }

    if (step == 5 && !FrameStepper_IsMatchRestartPending()) {
        g_resetDiagnosticsActive = false;
        HookLog("ChrSelImGui: roster reset returned to fighting\n");
    }
}

int VariantCount(int characterId)
{
    const int count = ChrColors_Count(characterId);
    return count > 0 ? count : 1;
}

bool IsColorSelectable(int characterId, int color)
{
    // Galactus and an empty slot only have their base variant.
    if (characterId <= 0 || characterId > 50) return color == 0;
    return ChrColors_Available(characterId, color);
}

int NormalizeColor(int characterId, int color)
{
    if (IsColorSelectable(characterId, color))
        return color;

    for (int candidate = 0; candidate < VariantCount(characterId); ++candidate) {
        if (IsColorSelectable(characterId, candidate))
            return candidate;
    }
    return 0;
}

bool ValidateRoster(const RosterConfig& roster)
{
    for (int team = 0; team < 2; ++team) {
        if (roster.simpleMode[team] > 1 || roster.autoJump[team] > 1)
            return false;
        for (int member = 0; member < 3; ++member) {
            const int character = roster.chars[team][member];
            if (character < 0 || character >= kCharNameCount ||
                roster.colors[team][member] < 0 ||
                roster.colors[team][member] >= VariantCount(character) ||
                (character != 0 &&
                 !IsColorSelectable(character, roster.colors[team][member])) ||
                roster.assists[team][member] < 0 ||
                roster.assists[team][member] > 2 ||
                roster.voiceLanguage[team][member] > 1 ||
                (character > 25 && roster.voiceLanguage[team][member] != 1))
                return false;
        }
    }
    return true;
}

uint64_t GetBattleSetting()
{
    using GetInstanceFn = uint64_t(__fastcall*)();
    return ((GetInstanceFn)_addr(BATTLE_SETTING_GET_INSTANCE))();
}

bool ReadLocalAutoJumpPreference()
{
    using GetInstanceFn = uint64_t(__fastcall*)();
    const uint64_t gameConfig =
        ((GetInstanceFn)_addr(GAME_CONFIG_GET_INSTANCE))();
    return gameConfig && *(uint8_t*)(gameConfig + 0x192) != 0;
}

uint8_t ReadCharacterVoicePreference(int32_t character)
{
    if (character > 25)
        return 1;
    using GetInstanceFn = uint64_t(__fastcall*)();
    using GetVoiceFn = bool(__fastcall*)(uint64_t, uint32_t);
    const uint64_t gameConfig =
        ((GetInstanceFn)_addr(GAME_CONFIG_GET_INSTANCE))();
    return gameConfig && ((GetVoiceFn)_addr(GAME_CONFIG_GET_CHARACTER_VOICE))(
        gameConfig, static_cast<uint32_t>(character)) ? 1u : 0u;
}

void LoadOwnedVoicePreferences(RosterConfig& roster)
{
    const int firstTeam = Netplay_IsActive() ? (Netplay_IsHost() ? 0 : 1) : 0;
    const int lastTeam = Netplay_IsActive() ? firstTeam : 1;
    for (int team = firstTeam; team <= lastTeam; ++team) {
        for (int member = 0; member < 3; ++member) {
            roster.voiceLanguage[team][member] =
                ReadCharacterVoicePreference(roster.chars[team][member]);
        }
    }
}

void LoadOwnedAutoJumpPreference(RosterConfig& roster)
{
    const uint8_t enabled = ReadLocalAutoJumpPreference();
    if (Netplay_IsActive()) {
        roster.autoJump[Netplay_IsHost() ? 0 : 1] = enabled;
    } else {
        roster.autoJump[0] = enabled;
        roster.autoJump[1] = enabled;
    }
}

bool ReadCurrentRoster(RosterConfig& roster)
{
    const uint64_t battleSetting = GetBattleSetting();
    if (!battleSetting)
        return false;

    int counts[2] = {};
    for (int index = 0; index < 6; ++index) {
        const uint64_t slot = battleSetting + 0x38 + index * 0x58;
        int team = *(int32_t*)(slot + 0x08);
        const int character = *(int32_t*)(slot + 0x0C);
        HookLog("ChrSelImGui: live slot[%d] team=%d char=%d body=%d assist=%d\n",
                index, team, character, *(int32_t*)(slot + 0x14),
                *(int32_t*)(slot + 0x1C));
        if (team < 0 || team > 1)
            team = index / 3;
        if (character <= 0 || character >= kCharNameCount || counts[team] >= 3)
            continue;
        const int member = counts[team]++;
        roster.chars[team][member] = character;
        roster.colors[team][member] = NormalizeColor(
            character, std::clamp(*(int32_t*)(slot + 0x14),
                                  0, VariantCount(character) - 1));
        roster.assists[team][member] =
            std::clamp(*(int32_t*)(slot + 0x1C), 0, 2);
        roster.voiceLanguage[team][member] =
            static_cast<uint8_t>(std::clamp(*(int32_t*)(slot + 0x44), 0, 1));
    }
    using GetInstanceFn = uint64_t(__fastcall*)();
    using GetTeamFn = uint64_t(__fastcall*)(uint64_t, int32_t);
    const uint64_t characters = ((GetInstanceFn)_addr(CHARACTER_GET_INSTANCE))();
    for (int team = 0; characters && team < 2; ++team) {
        const uint64_t chrTeam = ((GetTeamFn)_addr(CHARACTER_GET_TEAM))(
            characters, team);
        roster.simpleMode[team] = chrTeam
            ? static_cast<uint8_t>((*(uint32_t*)(chrTeam + 0x58) >> 12) & 1)
            : 0;
    }
    roster.autoJump[0] = *(uint8_t*)(battleSetting + 0x591) != 0;
    roster.autoJump[1] = *(uint8_t*)(battleSetting + 0x592) != 0;
    if (counts[0] != 3 || counts[1] != 3) {
        // A team with an empty member (the launcher's "None", a room's NONE
        // cell). The battle packs such a team to the front of its slots, so
        // the slots alone do not say which member was the empty one. The
        // configuration the battle was booted with does, and both players
        // have the same one: it is taken where the live characters are its
        // characters, in order. (Before this, such a roster fell back to the
        // launch dialog's, which is only the match's on the player who
        // received the launch: the other restarted both teams as Ryu.)
        const TrainingBootConfig& boot = TrainingBoot_GetConfig();
        const RosterConfig live = roster;
        for (int team = 0; team < 2; ++team) {
            const int32_t* booted = team == 0 ? boot.p1Chars : boot.p2Chars;
            int next = 0;
            for (int member = 0; member < 3; ++member) {
                const int32_t character = booted[member];
                roster.chars[team][member] = character;
                if (character <= 0) {
                    roster.colors[team][member] = 0;
                    roster.assists[team][member] = 0;
                    roster.voiceLanguage[team][member] = 0;
                    continue;
                }
                if (next >= counts[team] || live.chars[team][next] != character) return false;
                roster.colors[team][member] = live.colors[team][next];
                roster.assists[team][member] = live.assists[team][next];
                roster.voiceLanguage[team][member] = live.voiceLanguage[team][next];
                ++next;
            }
            if (next != counts[team] || next == 0) return false;
        }
    }
    return ValidateRoster(roster);
}

void ReadFallbackRoster(RosterConfig& roster)
{
    const LaunchDialogConfig& config = GetLaunchDialogConfig();
    for (int member = 0; member < 3; ++member) {
        roster.chars[0][member] = config.p1Chars[member];
        roster.chars[1][member] = config.p2Chars[member];
        roster.colors[0][member] = config.p1Colors[member];
        roster.colors[1][member] = config.p2Colors[member];
        roster.assists[0][member] = config.p1Assists[member];
        roster.assists[1][member] = config.p2Assists[member];
    }
    const TrainingBootConfig& defaults = TrainingBoot_GetDefaultConfig();
    roster.simpleMode[0] = defaults.simpleMode[0];
    roster.simpleMode[1] = defaults.simpleMode[1];
    roster.autoJump[0] = defaults.autoJump[0];
    roster.autoJump[1] = defaults.autoJump[1];
}

void NormalizeRoster(RosterConfig& roster)
{
    const TrainingBootConfig& defaults = TrainingBoot_GetDefaultConfig();
    for (int team = 0; team < 2; ++team) {
        for (int member = 0; member < 3; ++member) {
            int& character = roster.chars[team][member];
            if (character < 0 || character >= kCharNameCount) {
                character = team == 0
                    ? defaults.p1Chars[member] : defaults.p2Chars[member];
            }
            if (character < 0 || character >= kCharNameCount)
                character = CHR_RYU;
            if (character == 0) {
                roster.colors[team][member] = 0;
                roster.assists[team][member] = 0;
                roster.voiceLanguage[team][member] = 0;
                continue;
            }
            roster.colors[team][member] = NormalizeColor(
                character, std::clamp(roster.colors[team][member],
                                     0, VariantCount(character) - 1));
            roster.assists[team][member] = std::clamp(
                roster.assists[team][member], 0, 2);
            roster.voiceLanguage[team][member] = character > 25
                ? 1u : std::min<uint8_t>(roster.voiceLanguage[team][member], 1u);
        }
    }
}

uint32_t NextCharacterRandom()
{
    static uint32_t state = 0;
    if (state == 0) {
        LARGE_INTEGER counter = {};
        QueryPerformanceCounter(&counter);
        state = static_cast<uint32_t>(counter.QuadPart) ^
                static_cast<uint32_t>(counter.QuadPart >> 32) ^
                static_cast<uint32_t>(GetTickCount64());
        if (state == 0)
            state = 1;
    }
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

bool CanEditAllTeams()
{
    return !Netplay_IsActive() || GetLaunchOption() == LAUNCH_DUAL_TRAINING;
}

void EnsureSavedRostersLoaded()
{
    if (g_savedRostersLoaded) return;
    g_savedRosterCount = Savedata_LoadRosters(
        g_savedRosters, sizeof(g_savedRosters) / sizeof(g_savedRosters[0]));
    g_savedRostersLoaded = true;
}

void RandomizeRoster(bool allTeams)
{
    constexpr int kPlayableCharacterCount = 50;
    const int firstTeam = allTeams ? 0 : (Netplay_IsHost() ? 0 : 1);
    const int lastTeam = allTeams ? 1 : firstTeam;
    for (int team = firstTeam; team <= lastTeam; ++team) {
        int characters[kPlayableCharacterCount];
        for (int i = 0; i < kPlayableCharacterCount; ++i)
            characters[i] = i + 1;

        for (int member = 0; member < 3; ++member) {
            const int selected = member + static_cast<int>(
                NextCharacterRandom() % (kPlayableCharacterCount - member));
            std::swap(characters[member], characters[selected]);

            const int character = characters[member];
            g_roster.chars[team][member] = character;

            int selectableColors[9];
            int selectableColorCount = 0;
            for (int color = 0; color < VariantCount(character); ++color) {
                if (IsColorSelectable(character, color))
                    selectableColors[selectableColorCount++] = color;
            }
            g_roster.colors[team][member] = selectableColorCount > 0
                ? selectableColors[NextCharacterRandom() % selectableColorCount]
                : 0;
            g_roster.assists[team][member] =
                static_cast<int>(NextCharacterRandom() % 3);
        }
    }
}

bool CanOpenSelector()
{
    if (Spectate_IsViewing())
        return false;
    if (GetLaunchOption() != LAUNCH_TRAINING &&
        GetLaunchOption() != LAUNCH_DUAL_TRAINING)
        return false;
    if (g_pendingRoster || FrameStepper_IsMatchRestartPending())
        return false;
    using GetInstanceFn = uint64_t(__fastcall*)();
    const uint64_t action = ((GetInstanceFn)_addr(ACTION_GET_INSTANCE))();
    if (!action || *(int32_t*)(action + 0xD8) != 5)
        return false;
    return !Netplay_IsActive() || FrameStepper_IsBattleSynchronized();
}

void SetStatus(const char* text)
{
    std::snprintf(g_status, sizeof(g_status), "%s", text ? text : "");
}

ChrSelPacket MakePacket(ChrSelAction action)
{
    ChrSelPacket packet = {};
    packet.type = PACKET_EXTENSION;
    packet.magic = CHRSEL_MAGIC;
    packet.action = action;
    packet.generation = FrameStepper_GetBattleGeneration();
    packet.session = g_session;
    packet.revision = g_revision;
    packet.readyMask = 0;
    packet.targetFrame = g_pendingTargetFrame;
    packet.roster = g_roster;
    return packet;
}

bool SendPacket(const ChrSelPacket& packet)
{
    if (!Netplay_IsActive())
        return true;
    if (Netplay_SendExtensionPacket(&packet, sizeof(packet)))
        return true;
    SetStatus("Network control queue is full; try again");
    return false;
}

void BeginSynchronizedSession()
{
    RosterConfig current = {};
    if (!CanOpenSelector()) {
        HookLog("ChrSelImGui: F8 open rejected (not synchronized fighting or restart pending)\n");
        SetStatus("Roster selector is only available during synchronized fighting");
        return;
    }
    if (!ReadCurrentRoster(current)) {
        ReadFallbackRoster(current);
        HookLog("ChrSelImGui: live roster read failed; using launch configuration\n");
    }
    LoadOwnedAutoJumpPreference(current);
    NormalizeRoster(current);
    LoadOwnedVoicePreferences(current);
    if (!ValidateRoster(current)) {
        HookLog("ChrSelImGui: roster normalization failed unexpectedly\n");
        return;
    }
    g_roster = current;
    EnsureSavedRostersLoaded();
    g_selectedSavedRoster[0] = -1;
    g_selectedSavedRoster[1] = -1;
    ++g_session;
    if (g_session == 0) ++g_session;
    g_revision = 1;
    g_remoteRevision = 0;
    g_open = true;
    SetStatus(CanEditAllTeams()
        ? "Both clients can edit and commit the full roster"
        : Netplay_IsHost() ? ""
                           : "");
    SendPacket(MakePacket(CHRSEL_OPEN));
}

void SendLocalUpdate()
{
    if (!g_open)
        return;
    LoadOwnedVoicePreferences(g_roster);
    if (!ValidateRoster(g_roster))
        return;
    ++g_revision;
    SendPacket(MakePacket(CHRSEL_UPDATE));
}

void CopyRemoteRoster(const ChrSelPacket& packet)
{
    const int firstTeam = CanEditAllTeams() ? 0 : (Netplay_IsHost() ? 1 : 0);
    const int lastTeam = CanEditAllTeams() ? 1 : firstTeam;
    for (int team = firstTeam; team <= lastTeam; ++team) {
        g_roster.simpleMode[team] = packet.roster.simpleMode[team];
        for (int member = 0; member < 3; ++member) {
            g_roster.chars[team][member] = packet.roster.chars[team][member];
            g_roster.colors[team][member] = packet.roster.colors[team][member];
            g_roster.assists[team][member] = packet.roster.assists[team][member];
            g_roster.voiceLanguage[team][member] =
                packet.roster.voiceLanguage[team][member];
        }
    }
    if (Netplay_IsActive()) {
        const int remoteOwnedTeam = Netplay_IsHost() ? 1 : 0;
        g_roster.autoJump[remoteOwnedTeam] =
            packet.roster.autoJump[remoteOwnedTeam];
    }
}

bool RequestRosterArchives(const RosterConfig& roster, bool includeTeamSounds)
{
    using GetInstanceFn = uint64_t(__fastcall*)();
    using RequestFn = bool(__fastcall*)(uint64_t, uint32_t, uint32_t,
                                         uint32_t, int32_t, int32_t, uint32_t);
    using CollectTeamSoundsFn = void(__fastcall*)(int32_t, int32_t,
                                                   int32_t*, int32_t*);
    using RemapTeamSoundFn = int32_t(__fastcall*)(int32_t, int32_t);
    using GetLanguageFn = int32_t(__fastcall*)(uint64_t);
    const uint64_t characters = ((GetInstanceFn)_addr(CHARACTER_GET_INSTANCE))();
    if (!characters)
        return false;
    RequestFn request = (RequestFn)_addr(CHARACTER_REQUEST_ARCHIVES);
    CollectTeamSoundsFn collectTeamSounds =
        (CollectTeamSoundsFn)_addr(CHARACTER_COLLECT_TEAM_SOUND_SLOTS);
    RemapTeamSoundFn remapTeamSound =
        (RemapTeamSoundFn)_addr(CHARACTER_REMAP_TEAM_SOUND);
    const uint64_t gameConfig = ((GetInstanceFn)_addr(GAME_CONFIG_GET_INSTANCE))();
    const int32_t language = gameConfig
        ? ((GetLanguageFn)_addr(GAME_CONFIG_GET_LANGUAGE))(gameConfig) : 0;
    bool accepted = true;
    for (int team = 0; team < 2; ++team) {
        for (int member = 0; member < 3; ++member) {
            int32_t teamSoundA = 0;
            int32_t teamSoundB = 0;
            if (includeTeamSounds) {
                int32_t otherA = 0;
                int32_t otherB = 0;
                collectTeamSounds(team, member, &otherA, &otherB);
                teamSoundA = remapTeamSound(otherA, language);
                teamSoundB = remapTeamSound(otherB, language);
            }
            if (!request(characters, roster.chars[team][member],
                         roster.colors[team][member],
                         roster.voiceLanguage[team][member],
                         teamSoundA, teamSoundB, 0x22))
                accepted = false;
        }
    }
    return accepted;
}

bool AcceptCommit(const ChrSelPacket& packet)
{
    if (!ValidateRoster(packet.roster) || packet.targetFrame < 0)
        return false;
    if (Netplay_IsActive() &&
        packet.targetFrame < Controller_GetNetFrameCount() + 3)
        return false;

    if (!FrameStepper_ScheduleRosterRestart(packet.targetFrame, packet.roundSeed))
        return false;

    g_pendingConfig = packet.roster;
    g_pendingTargetFrame = packet.targetFrame;
    g_pendingRoster = true;
    g_open = false;
    SetStatus("Roster committed; waiting for synchronized reset");
    HookLog("ChrSelImGui: roster restart scheduled frame=%d session=%u\n",
            packet.targetFrame, packet.session);
    return true;
}

void HandlePacket(const ChrSelPacket& packet)
{
    if (packet.magic != CHRSEL_MAGIC ||
        packet.generation != FrameStepper_GetBattleGeneration())
        return;

    if (packet.action == CHRSEL_OPEN) {
        if (!ValidateRoster(packet.roster) || !CanOpenSelector())
            return;
        EnsureSavedRostersLoaded();
        if (!g_open || packet.session != g_session) {
            const int ownedTeam = Netplay_IsHost() ? 0 : 1;
            RosterConfig current = {};
            bool haveCurrentTeamOptions = false;
            if (Netplay_IsActive()) {
                if (g_open) {
                    current = g_roster;
                    haveCurrentTeamOptions = true;
                } else {
                    haveCurrentTeamOptions = ReadCurrentRoster(current);
                }
                LoadOwnedAutoJumpPreference(current);
                LoadOwnedVoicePreferences(current);
            }
            g_session = packet.session;
            g_revision = packet.revision;
            g_remoteRevision = packet.revision;
            g_roster = packet.roster;
            if (haveCurrentTeamOptions) {
                g_roster.simpleMode[ownedTeam] = current.simpleMode[ownedTeam];
                g_roster.autoJump[ownedTeam] = current.autoJump[ownedTeam];
                for (int member = 0; member < 3; ++member) {
                    g_roster.voiceLanguage[ownedTeam][member] =
                        current.voiceLanguage[ownedTeam][member];
                }
            }
            g_open = true;
        } else {
            CopyRemoteRoster(packet);
            g_revision = std::max(g_revision, packet.revision);
            g_remoteRevision = std::max(g_remoteRevision, packet.revision);
        }
        SetStatus(CanEditAllTeams()
            ? "Both clients can edit and commit the full roster"
            : Netplay_IsHost() ? "Edit P1; the client edits P2"
                               : "Edit P2; the host edits P1");
        SendLocalUpdate();
        return;
    }
    if (packet.session != g_session)
        return;
    if (packet.action == CHRSEL_UPDATE) {
        if (!g_open || packet.revision <= g_remoteRevision ||
            !ValidateRoster(packet.roster))
            return;
        g_revision = std::max(g_revision, packet.revision);
        g_remoteRevision = packet.revision;
        CopyRemoteRoster(packet);
        return;
    }
    if (packet.action == CHRSEL_CANCEL) {
        g_open = false;
        SetStatus("Roster change cancelled by peer");
        return;
    }
    if (packet.action == CHRSEL_COMMIT) {
        const bool saveLocalSelection = g_open && !CanEditAllTeams();
        if (!AcceptCommit(packet))
            SetStatus("Rejected stale or invalid roster commit");
        else if (saveLocalSelection) {
            // Keep our locally edited selection, not the peer's copy of it in
            // the commit packet. The persistence API selects only our side.
            const bool simpleMode[2] = {g_roster.simpleMode[0] != 0, g_roster.simpleMode[1] != 0};
            SaveRosterToIni(g_roster.chars, g_roster.colors, g_roster.assists, simpleMode);
        }
    }
}

void RequestOpen()
{
    if (!CanOpenSelector()) {
        SetStatus("Roster selector is only available during synchronized fighting");
        return;
    }
    BeginSynchronizedSession();
}

void CancelSelection()
{
    if (Netplay_IsActive())
        SendPacket(MakePacket(CHRSEL_CANCEL));
    g_open = false;
    SetStatus("Roster change cancelled");
}

void CommitSelection()
{
    LoadOwnedVoicePreferences(g_roster);
    ChrSelPacket packet = MakePacket(CHRSEL_COMMIT);
    const int32_t currentFrame = Controller_GetNetFrameCount();
    int32_t lead = 45;
    if (Netplay_IsActive())
        lead = std::max(lead, (int32_t)(Netplay_GetRTT() * 60 / 1000) + 15);
    packet.targetFrame = Netplay_IsActive() ? currentFrame + lead : currentFrame;
    uint64_t replay = *(uint64_t*)_addr(0x140D4D9D8);
    packet.roundSeed = replay ? *(uint32_t*)(replay + 0x58) : 0x13579BDF;
    g_pendingTargetFrame = packet.targetFrame;

    if (!AcceptCommit(packet)) {
        SetStatus("A restart is already pending");
        return;
    }
    const bool simpleMode[2] = {g_roster.simpleMode[0] != 0, g_roster.simpleMode[1] != 0};
    SaveRosterToIni(g_roster.chars, g_roster.colors, g_roster.assists, simpleMode);
    if (Netplay_IsActive())
        SendPacket(packet);
}

void BeginRandomizeAndRestart()
{
    if (g_randomizeRestartPending)
        return;
    // Every process sees the physical F9 key in local multi-instance play.
    // Let the host produce the single authoritative full-roster commit.
    if (Netplay_IsActive() && !Netplay_IsHost())
        return;
    if (!g_open)
        BeginSynchronizedSession();
    if (!g_open)
        return;

    RandomizeRoster(true);
    SendLocalUpdate();
    // Match the UI flow: randomization is published on this tick and the
    // restart is committed on the next one.
    g_randomizeRestartPending = true;
}

bool DrawTeam(int team, bool editable)
{
    bool changed = false;
    ImGui::PushID(team);
    ImGui::TextColored(team == 0 ? ImVec4(0.35f, 0.75f, 1.0f, 1.0f)
                                  : ImVec4(1.0f, 0.45f, 0.55f, 1.0f),
                       "P%d TEAM", team + 1);
    if (!editable) ImGui::BeginDisabled();
    char savedRosterPreview[16] = "Select Team";
    if (g_selectedSavedRoster[team] >= 0) {
        std::snprintf(savedRosterPreview, sizeof(savedRosterPreview), "Team %c",
                      static_cast<char>('A' + g_selectedSavedRoster[team]));
    }
    if (g_savedRosterCount > 0 &&
        ImGui::BeginCombo("Reserve Unit", savedRosterPreview)) {
        for (size_t preset = 0; preset < g_savedRosterCount; ++preset) {
            char label[16];
            std::snprintf(label, sizeof(label), "Team %c",
                          static_cast<char>('A' + preset));
            if (ImGui::Selectable(label)) {
                for (int member = 0; member < 3; ++member) {
                    const int character = g_savedRosters[preset].chars[member];
                    g_roster.chars[team][member] = character;
                    g_roster.colors[team][member] = NormalizeColor(
                        character, std::clamp(g_savedRosters[preset].colors[member],
                                              0, VariantCount(character) - 1));
                    g_roster.assists[team][member] = std::clamp(
                        g_savedRosters[preset].assists[member], 0, 2);
                }
                g_selectedSavedRoster[team] = static_cast<int>(preset);
                changed = true;
            }
        }
        ImGui::EndCombo();
    }
    bool simpleMode = g_roster.simpleMode[team] != 0;
    if (ImGui::Checkbox("Simple Mode Controls", &simpleMode)) {
        g_roster.simpleMode[team] = simpleMode;
        changed = true;
    }
    const bool autoJumpEditable = !Netplay_IsActive() ||
        team == (Netplay_IsHost() ? 0 : 1);
    if (!autoJumpEditable) ImGui::BeginDisabled();
    const bool autoJump = g_roster.autoJump[team] != 0;
    if (ImGui::Button(autoJump ? "Auto Super Jump: ON"
                               : "Auto Super Jump: OFF")) {
        g_roster.autoJump[team] = !autoJump;
        changed = true;
    }
    if (!autoJumpEditable) ImGui::EndDisabled();
    for (int member = 0; member < 3; ++member) {
        ImGui::PushID(member);
        ImGui::Separator();
        ImGui::TextUnformatted(member == 0 ? "Point" : member == 1 ? "Second" : "Anchor");

        int selected = g_roster.chars[team][member];
        if (ImGui::BeginCombo("Character", kCharNames[selected],
                              ImGuiComboFlags_HeightLargest)) {
            if (ImGui::IsKeyPressed(ImGui::GetKeyIndex(ImGuiKey_UpArrow), true)) {
                selected = selected > 0 ? selected - 1 : kCharNameCount - 1;
                changed = true;
            }
            if (ImGui::IsKeyPressed(ImGui::GetKeyIndex(ImGuiKey_DownArrow), true)) {
                selected = selected + 1 < kCharNameCount ? selected + 1 : 0;
                changed = true;
            }
            for (int character = 0; character < kCharNameCount; ++character) {
                const bool isSelected = character == selected;
                if (ImGui::Selectable(kCharNames[character], isSelected)) {
                    selected = character;
                    changed = true;
                }
                if (isSelected)
                    ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        if (selected != g_roster.chars[team][member]) {
            g_roster.chars[team][member] = selected;
            g_roster.colors[team][member] = selected == 0 ? 0 : NormalizeColor(
                selected, g_roster.colors[team][member]);
            if (selected == 0)
                g_roster.assists[team][member] = 0;
        }

        const bool hasCharacter = g_roster.chars[team][member] != 0;
        if (!hasCharacter) ImGui::BeginDisabled();
        const int variantCount = VariantCount(g_roster.chars[team][member]);
        char colorPreview[24];
        if (hasCharacter) {
            std::snprintf(colorPreview, sizeof(colorPreview), "Color %s",
                          ChrColors_Label(g_roster.colors[team][member]));
        } else {
            std::snprintf(colorPreview, sizeof(colorPreview), "N/A");
        }
        if (ImGui::BeginCombo("Color", colorPreview)) {
            for (int color = 0; color < variantCount; ++color) {
                if (!IsColorSelectable(g_roster.chars[team][member], color))
                    continue;
                char label[24];
                std::snprintf(label, sizeof(label), "Color %s", ChrColors_Label(color));
                if (ImGui::Selectable(label,
                        color == g_roster.colors[team][member])) {
                    g_roster.colors[team][member] = color;
                    changed = true;
                }
            }
            ImGui::EndCombo();
        }

        const int character = g_roster.chars[team][member];
        const char* assistPreview = kAssistMoveNames[character].names[
            g_roster.assists[team][member]];
        if (ImGui::BeginCombo("Assist", assistPreview)) {
            for (int assist = 0; assist < 3; ++assist) {
                if (ImGui::Selectable(kAssistMoveNames[character].names[assist],
                        assist == g_roster.assists[team][member])) {
                    g_roster.assists[team][member] = assist;
                    changed = true;
                }
            }
            ImGui::EndCombo();
        }

        if (!hasCharacter) ImGui::EndDisabled();
        ImGui::PopID();
    }
    if (!editable) ImGui::EndDisabled();
    ImGui::PopID();
    return changed;
}

} // namespace

void ChrSelImGui_Update()
{
    TrainingBoot_UpdateRestart();
    EnsureArchiveReadyHook();
    LogResetState();

    if (g_randomizeRestartPending) {
        g_randomizeRestartPending = false;
        if (g_open)
            CommitSelection();
    }

    // Off in a room match with the other mid-match changes, unless the room
    // allows the hotkeys: this restarts the match for both players.
    if (!FrameStepper_MidMatchChangesAllowed())
        return;

    // A room match goes to the game's own character select, shared by both
    // players; this selector and its randomizer are for matches outside one.
    if (LobbyFlow_InRoomMatch()) {
        if (Hotkey_Pressed(Hotkey::CharacterSelect))
            FrameStepper_RequestSelectRestart();
        return;
    }

    if (Hotkey_Pressed(Hotkey::CharacterSelect) && !g_open)
        RequestOpen();

    if (Hotkey_Pressed(Hotkey::RandomTeams))
        BeginRandomizeAndRestart();
}

void ChrSelImGui_HandleExtension(const void* data, size_t size)
{
    if (size != sizeof(ChrSelPacket)) return;
    ChrSelPacket packet;
    std::memcpy(&packet, data, sizeof(packet));
    if (packet.type == PACKET_EXTENSION)
        HandlePacket(packet);
}

void ChrSelImGui_Draw()
{
    if (!g_open)
        return;

    const ImVec2 display = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(900.0f, display.x - 40.0f),
                                    std::min(650.0f, display.y - 40.0f)),
                             ImGuiCond_Always);
    ImGui::Begin("Change Roster", nullptr,
                 ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings);
    ImGui::Separator();

    const bool allTeamsEditable = CanEditAllTeams();
    const int ownedTeam = allTeamsEditable ? -1 : (Netplay_IsHost() ? 0 : 1);
    bool changed = false;
    if (ImGui::Button("Randomize Characters")) {
        RandomizeRoster(allTeamsEditable);
        changed = true;
    }
    ImGui::SameLine();
    ImGui::TextUnformatted(allTeamsEditable
        ? "Both clients may edit every slot"
        : ownedTeam == 0 ? "You may edit P1 slots"
                         : "You may edit P2 slots");

    if (ImGui::BeginTable("##RosterTeams", 2,
                          ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchSame)) {
        for (int team = 0; team < 2; ++team) {
            ImGui::TableNextColumn();
            changed |= DrawTeam(team, ownedTeam < 0 || ownedTeam == team);
        }
        ImGui::EndTable();
    }

    if (changed) {
        SendLocalUpdate();
    }

    ImGui::Separator();
    if (ImGui::Button(Netplay_IsActive() ? "Apply Roster" : "Apply Roster")) {
        CommitSelection();
    }

    ImGui::SameLine();
    if (ImGui::Button("Cancel"))
        CancelSelection();
    if (g_status[0])
        ImGui::TextWrapped("%s", g_status);
    ImGui::End();
}

bool ChrSelImGui_IsOpen()
{
    return g_open;
}

bool ChrSelImGui_Open()
{
    if (g_open)
        return true;
    if (!FrameStepper_MidMatchChangesAllowed())
        return false;
    // The pause menu's Character Select in a room match: the game's own.
    if (LobbyFlow_InRoomMatch())
        return FrameStepper_RequestSelectRestart();
    if (!CanOpenSelector()) {
        SetStatus("Roster selector is only available during synchronized fighting");
        return false;
    }
    BeginSynchronizedSession();
    return g_open;
}

bool ChrSelImGui_ApplyRestart(int32_t targetFrame)
{
    if (Spectate_IsViewing()) {
        // The roster comes with the match being watched, changed or not.
        TrainingBootConfig watched;
        uint32_t seed = 0;
        if (!Spectate_GetRestart(&watched, &seed) || !TrainingBoot_RestartWithConfig(watched))
            return false;
        Spectate_OnRestartApplied();
        g_fullTransitionRequested = true;
        g_pendingRoster = false;
        g_pendingTargetFrame = -1;
        HookLog("ChrSelImGui: spectator restart queued at frame %d\n", targetFrame);
        return true;
    }
    // Offline with no new roster: the training mode's reset (FrameStepper),
    // which leaves the mode, stage, teams and training settings alone.
    if (!g_pendingRoster && !Netplay_IsActive())
        return true;
    RosterConfig restartRoster = {};
    if (g_pendingRoster) {
        if (targetFrame != g_pendingTargetFrame ||
            !ValidateRoster(g_pendingConfig))
            return false;
        restartRoster = g_pendingConfig;
    } else {
        if (!ReadCurrentRoster(restartRoster)) {
            ReadFallbackRoster(restartRoster);
            NormalizeRoster(restartRoster);
        }
        if (!ValidateRoster(restartRoster))
            return false;
    }

    TrainingBootConfig config = TrainingBoot_GetDefaultConfig();
    for (int member = 0; member < 3; ++member) {
        config.p1Chars[member] = restartRoster.chars[0][member];
        config.p2Chars[member] = restartRoster.chars[1][member];
        config.p1Colors[member] = restartRoster.colors[0][member];
        config.p2Colors[member] = restartRoster.colors[1][member];
        config.p1Assists[member] = restartRoster.assists[0][member];
        config.p2Assists[member] = restartRoster.assists[1][member];
        config.voiceLanguage[0][member] =
            restartRoster.voiceLanguage[0][member];
        config.voiceLanguage[1][member] =
            restartRoster.voiceLanguage[1][member];
    }
    config.simpleMode[0] = restartRoster.simpleMode[0] != 0;
    config.simpleMode[1] = restartRoster.simpleMode[1] != 0;
    config.autoJump[0] = restartRoster.autoJump[0] != 0;
    config.autoJump[1] = restartRoster.autoJump[1] != 0;
    // A rematch in a room set: members left to chance for every game.
    if (!g_pendingRoster)
        LobbyFlow_RerollRandomMembers(config);
    if (!TrainingBoot_RestartWithConfig(config))
        return false;

    g_fullTransitionRequested = true;
    HookLog("ChrSelImGui: queued character-select restart at synchronized frame %d\n",
            targetFrame);
    g_pendingRoster = false;
    g_pendingTargetFrame = -1;
    return true;
}

bool ChrSelImGui_TakeFullTransitionRequested()
{
    const bool requested = g_fullTransitionRequested;
    g_fullTransitionRequested = false;
    return requested;
}
