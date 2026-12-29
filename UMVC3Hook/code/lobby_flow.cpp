#include "../pch.h"
#include "lobby_flow.h"
#include "lobby_challenger.h"
#include "lobby_local.h"
#include "lobby_music.h"
#include "discord_presence.h"
#include "discord_presence_format.h"

#include "LaunchMenu.h"
#include "assist_names.h"
#include "chr_colors.h"
#include "connect_roster.h"
#include "controller.h"
#include "slow_section.h" // DIAGNOSTIC: see that file.
#include "d3d9ex.h"
#include "d3d9reset.h"
#include "LaunchMenu_settings.h"
#include "framestepper.h"
#include "hotkeys.h"
#include "launchmenu_utils.h"
#include "lobby_ime.h"
#include "lobby_native.h"
#include "lobby_room.h"
#include "lobby_ui.h"
#include "mk10utils.h"
#include "native_charsel.h"
#include "native_result.h"
#include "netplay.h"
#include "log_upload.h"
#include "savedata.h"
#include "spectate.h"
#include "replay.h"
#include "rollback.h"
#include "gameui.h"
#include "escmenu_imgui.h"
#include "steam_lobby.h"
#include "xinput_discovery.h"
#include "steam_transport.h"
#include "text_filter.h"
#include "trainingboot.h"
#include "updater.h"
#include "../IniSafe.h"
#include "../imgui/imgui.h"
#include "../kiero/minhook/include/MinHook.h"

#include <Windows.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include "environment_log.h"
#include <string>
#include <vector>

extern void HookLog(const char* fmt, ...);
extern void HookLogFlush();
extern void HookLog_MarkGameLoaded();

using namespace lobby;

namespace {

// ---------------------------------------------------------------------------
// Native addresses (see doc/area.md and doc/native_lobby_ui.md)
// ---------------------------------------------------------------------------
constexpr uintptr_t SAREA_INSTANCE_PTR = 0x140E17A80;
constexpr uintptr_t SAREA_VT_REQUEST_TRANSITION = 0x50;
constexpr uintptr_t ATITLE_DTI = 0x140D506E8;
constexpr size_t ATITLE_TITLE_MENU = 0x90; // uMenuTitle*
constexpr size_t ATITLE_MAIN_MENU = 0x98;  // uMenuMain*
constexpr size_t ATITLE_PRESENTATION_MODE = 0xA0;
// What uMenuTitle::move (0x1403F7DB0) sets up when Start is pressed, which the
// lobby skips by retiring that unit: the menu-controlling pad for player 0
// (sMvc3Manager+0x140), two sGameUi bytes it clears, and (doc/pad.md) the
// sPad keyboard-block bytes that otherwise keep the keyboard out of menus.
constexpr uintptr_t SMVC3MANAGER_INSTANCE_PTR = 0x140D510A0;
constexpr size_t MANAGER_PAD_ASSIGN = 0x140; // int32_t[4]
constexpr uintptr_t SPAD_INSTANCE_PTR = 0x140E174B8;
constexpr size_t SPAD_KEYBOARD_BLOCKED_1 = 0xC20;
constexpr size_t SPAD_KEYBOARD_BLOCKED_2 = 0xC30;
constexpr uintptr_t SGAMEUI_GET_INSTANCE = 0x140001AC0;
// The main menu greys out and skips "Online" while the game's own Steam
// session is not ready, which it never is here: the plugin switches native
// networking off (doc/native_network_disable.md). Three main-menu call sites
// ask through this thunk; the navigation state (shared by every menu) reads
// the cursor at +0x78 and writes 1 to its out parameter on decide.
constexpr uintptr_t NET_SESSION_READY_THUNK = 0x14045CFF0;
constexpr uintptr_t MENU_FLOW_NAVIGATION = 0x1403E9D90;       // (menu, int32_t* out)
constexpr uintptr_t MAINMENU_MOVE_READY_RETURN = 0x1403E7514; // in uMenuMain's move
constexpr uintptr_t MAINMENU_INITIAL_SELECT_RETURN = 0x1403E7274;
constexpr size_t MENU_CURSOR = 0x78;
// What that state checks before it reads any input: a transition timer, a
// child menu (gallery), the license screen laid over the menu, the screen
// fade and the guide overlay.
constexpr size_t MENU_TRANSITION_TIMER = 0x8C; // float, counts down
constexpr size_t MENU_CHILD = 0x58;            // cUnit*
constexpr size_t MENU_FADE_LIMIT = 0x80;       // float
constexpr uintptr_t SLICENSE_GET_SCREEN = 0x14027CC80;      // live license screen or 0
constexpr uintptr_t SMVC3GUIDE_BLOCKS_MENU_INPUT = 0x140282600;
constexpr uintptr_t SGAMEUI_GET_FADE = 0x1402BBF40;         // float
constexpr int32_t MAINMENU_ITEM_ONLINE = 1;
constexpr uintptr_t UMENUMAIN_DTI = 0x140D6AE60;
constexpr uintptr_t MTOBJECT_VT_GET_DTI = 0x20;
// uMenuMain keeps its layout (ma_menu_main) in a unit reference at +0xD0;
// the getter returns the uScheduler. uMenuMain::kill only takes it down in
// some states, so the lobby kills it explicitly.
constexpr size_t UMENUMAIN_LAYOUT_REF = 0xD0;
constexpr uintptr_t UNIT_REF_GET = 0x1402B6D80;
// Menu chrome that outlives uMenuMain: the guide/status bar mode that
// uMenuMainBase::setup selects (sMvc3Guide+0x4B0, 0 = none) and the license
// card hotkey, which the menu's navigation state arms every frame
// (sLicense LicAttr bit 1) and only an explicit call disarms.
constexpr uintptr_t SMVC3GUIDE_GET_INSTANCE = 0x140001AE0;
constexpr uintptr_t SMVC3GUIDE_SET_UI_GUIDE_MODE = 0x1402837C0; // (this, mode)
constexpr uintptr_t SLICENSE_GET_INSTANCE = 0x140004750;
constexpr uintptr_t SLICENSE_DISARM_CARD = 0x140279680;
// aTitle::init switches sMain's frame-wait mode off, and in that mode the
// title area is only paced by VSync: with VSync off it runs at hundreds of
// frames per second. Frame-wait mode sleeps to the fixed 60 Hz step.
constexpr uintptr_t SMAIN_INSTANCE_PTR = 0x140E177E8;
constexpr size_t SMAIN_FRAME_WAIT = 0x58;
constexpr uintptr_t SMAIN_SET_FRAME_WAIT = 0x140522420; // (this, bool)
// Menu music, played the way the game does (sGSound system cues): the main
// menu theme is cues 13 and 14 (aTitle::init, uMenuTitle on Start) and the
// native lobby room is cue 16 (uMenuNetRoomMain__playRoomTransitionCue
// 0x14042F870). Before starting the menu theme aTitle::init fades whatever is
// playing with the call at 0x1402B0D20 (2000 ms there).
constexpr uintptr_t GSOUND_GET_INSTANCE = 0x140003AA0;
// (this, cRef* out, cue, variant, release, restart). `variant` picks the mix
// of a stage cue (71..80), `release` starts a cue that would otherwise only
// be queued (character and stage themes), `restart` replays one already up.
constexpr uintptr_t GSOUND_PLAY_SYSTEM_CUE = 0x1402AC5C0;
constexpr uintptr_t GSOUND_FADE_OUT_BGM = 0x1402B0D20;    // (this, milliseconds)
constexpr uint32_t kCueMenuThemeA = 13;
constexpr uint32_t kCueMenuThemeB = 14;
constexpr int32_t kBgmSwitchFadeMs = 600;
constexpr uintptr_t SGAMECONFIG_GET_INSTANCE = 0x140001AB0;
// Press Start's savedata step (uMenuTitle__move -> 0x140253380). It spawns
// the uUiPreMenu at sGameConfig+0x4ADF0, which loads savedata.bin, applies it
// and sets the "savedata loaded" byte, or puts up the native missing/corrupt
// save prompts. Until that byte is set, every aTitle::init resets the
// presets and settings to defaults, and any later save writes those defaults.
constexpr uintptr_t SGAMECONFIG_SPAWN_BOOT_PREMENU = 0x140253380;  // (config, 0)
constexpr uintptr_t SGAMECONFIG_PREMENU_ALIVE = 0x1402532F0;       // (config) -> bool
constexpr uintptr_t SGAMECONFIG_IS_STORAGE_ENABLED = 0x140253360;  // (config) -> bool
constexpr uintptr_t SGAMECONFIG_SET_STORAGE_ENABLED = 0x14032CE00; // (config, bool)
constexpr uintptr_t SGAMECONFIG_IS_SAVEDATA_LOADED = 0x140216F30;  // (config) -> bool
constexpr size_t SGAMECONFIG_PREMENU = 0x4ADF0;                    // uUiPreMenu*
// What a menu calls once it has changed something the save holds (the
// gallery, 0x14037EF81: mode 1, reserve the save, 0). It spawns the same
// pre-menu in its save states (0x20 on), which packs the live state, the
// license profile with the reserve units included, and writes savedata.bin.
// The pre-menu clears "savedata loaded" when built and sets it again when the
// save has gone through.
constexpr uintptr_t SGAMECONFIG_SPAWN_SAVE_PREMENU = 0x140253B80;  // (config, mode, reserve, 0)
constexpr size_t SGAMECONFIG_SAVEDATA_LOADED = 0x4ADEC;            // uint8
constexpr int32_t kPreMenuSaveMode = 1;
constexpr size_t PREMENU_STATE = 0x60;
constexpr uintptr_t PREMENU_CANCEL_MESSAGE = 0x14032C760;          // (premenu)
// After a good load the pre-menu checks native matchmaking (0x14032B5A0) and,
// with it unavailable, posts message 2900 (state 0x37, then 0x38 waits for a
// button). Timestone does not use native online, so the boot load ends where
// a ready network would have sent it: 0x39, terminate.
constexpr int32_t kPreMenuNetworkNotice = 0x37;
constexpr int32_t kPreMenuNetworkNoticeWait = 0x38;
constexpr int32_t kPreMenuTerminate = 0x39;
constexpr ULONGLONG kOnlineFadeOutMs = 200;
constexpr ULONGLONG kOnlineFadeInMs = 250;
constexpr ULONGLONG kOnlineFadeLimitMs = 6000; // never leave the screen black
// sGameUi boot state selects what aTitle::init builds: 0 the press-start
// screen, 1 the main menu with its music and camera.
constexpr size_t SGAMEUI_BOOT_STATE = 0x5798;
// Saved cursor of the main menu (sGameUi::mMenuCursorPos[0]), read by
// uMenuMain__getInitialSelection.
constexpr size_t SGAMEUI_MAINMENU_CURSOR = 0x57B0;
constexpr int32_t kBootStateTitle = 0;
constexpr int32_t kBootStateMainMenu = 1;
// Written to the outgoing aTitle's mPresentationMode while a reload is queued.
// aTitle::init sets that field to 0 or 1, so the first tick that does not see
// the marker belongs to the rebuilt area (which may reuse the same address).
constexpr int32_t kReloadMarker = 0x5A5A0001;
constexpr ULONGLONG kReloadTimeoutMs = 8000;
constexpr uint32_t CUNIT_FIX = 0x2000; // uMenuMain::kill keeps its layout alive while set
constexpr size_t SGAMEUI_TITLE_BYTE_1 = 0x5C40;
constexpr size_t SGAMEUI_TITLE_BYTE_2 = 0x5EA8;
constexpr size_t CUNIT_FLAGS = 0x10;
constexpr uintptr_t CUNIT_VT_KILL = 0x78;

constexpr ULONGLONG kConnectTimeoutMs = 30000;
constexpr ULONGLONG kHandshakeTimeoutMs = 15000;
constexpr ULONGLONG kPingSettleMs = 1500;
constexpr ULONGLONG kPingWaitLimitMs = 4500;

enum class Phase {
    Lobby,      // screens are up
    WatchJoining, // finding a feed for a match to watch, waiting for its first game
    Connecting, // opening the match connection to the paired opponent
    Handshake,  // exchanging settings and rosters over the fresh connection
    Launching,  // lobby torn down, BootIntoTraining in progress
    InMatch,    // battle running
    Training,   // the game's training mode, the room kept up behind it
    Returning,  // aTitle requested after a match
};

bool g_enabled = false;
Phase g_phase = Phase::Lobby;
bool g_titleNeedsSetup = true;
bool g_titleRequested = false;
// The player left the lobby for the native main menu (game thread only).
bool g_releasedToMainMenu = false;
std::atomic<bool> g_reopenRequested{false};
std::atomic<ULONGLONG> g_releasedTitleTick{0};
// Main menu "Online" transition: black fades out over the menu, holds until
// the lobby can draw, then fades in. Read by the overlay (render thread).
std::atomic<ULONGLONG> g_fadeOutStart{0}, g_fadeInStart{0};
std::atomic<bool> g_fadeHold{false};
// Game thread only.
bool g_titleReloadPending = false;
int32_t g_titleReloadSavedMode = 0;
ULONGLONG g_titleReloadStart = 0;
bool g_onlineChosen = false;        // main menu: Online picked, fading out
bool g_releaseNeedsInput = false;   // main menu: input state owed after the reload
ULONGLONG g_mainMenuReleaseAt = 0;  // lobby: MAIN MENU picked, fading out
bool g_entrancePending = true;      // lobby: slide-in owed once it can draw
// The boot savedata load, run once per process before the lobby first shows.
enum class SaveLoad { NotStarted, Running, Done };
SaveLoad g_saveLoad = SaveLoad::NotStarted;
constexpr uint32_t kEntranceFadeDelay = 8; // frames of the 250 ms fade to sit out

std::unique_ptr<SteamRoomService> g_service;
std::unique_ptr<LobbyUi> g_ui;
ConnectRoster g_rosterPrefs;
SavedRoster g_presets[lobby::kReserveUnits] = {};
bool g_presetValid[lobby::kReserveUnits] = {};
bool g_presetsLoaded = false;
bool g_licenseFound = false;
// A reserve unit was changed in the lobby and the game's save is owed.
bool g_reserveSavePending = false;
bool g_reserveSaveRunning = false;

// Watching someone's match instead of playing one (game thread, except the
// text the overlay copies).
bool g_spectating = false;
// ...and that match is a replay, played from a file (replay.h): it is watched
// the same way, with no room and nobody feeding it.
bool g_replaying = false;
ULONGLONG g_watchIdleTick = 0;   // joining: when the slot stopped being in progress
ULONGLONG g_watchLiveTick = 0;   // joining: when its match was first seen running
ULONGLONG g_feedLostTick = 0;    // watching: when the feed went away
// The player chose to stop watching (Stop Watching in the pause menu, which
// runs on the render thread): the standing wish to watch is withdrawn on the
// next lobby frame.
std::atomic<bool> g_watchOptOutRequested{false};
char g_watchNames[2][kNameCapacity] = {};
uint64_t g_watchIds[2] = {}; // their Steam ids; 0 for a replay's
char g_watchLine[160] = {};
// Spectating: who else watches, the setup's queue and where the feed comes
// from, as text for the Esc menu. Written on the game thread each tick.
SpectatorInfo g_watchInfo = {};

// GO TO TRAINING MODE in the lobby menu: the game's own training mode, entered
// from the room and left for it again. The player keeps their seat or their
// place in line meanwhile, and is taken back when someone sits down opposite
// them, behind the game's "HERE COMES A NEW CHALLENGER".
bool g_trainingWanted = false;     // picked in the menu, not yet booted
bool g_training = false;           // in it, or on the way back from it
ULONGLONG g_trainingTitleTick = 0; // when the title area it was entered from last ran
ULONGLONG g_trainingBeginTick = 0; // when its select screen was asked for
bool g_challengerUp = false;       // the banner is playing
// The match connection to the challenger was opened from the training room
// (g_pairing is theirs): back at the title the lobby carries on from
// Phase::Connecting instead of finding the pairing again.
bool g_trainingDialed = false;
ULONGLONG g_challengerSeenTick = 0; // when the opponent was first seen in the seat
// "Return to Lobby" in the plugin's menu, which runs on the render thread.
std::atomic<bool> g_trainingExitRequested{false};
// How long a challenger waits for the fight to be on before the player is
// taken back without the banner: the training room may still be loading, or
// being reset. (A second on the select screen, when it is on its way in or
// out and the banner cannot be put up on it.)
constexpr ULONGLONG kChallengerWaitMs = 20000;
// The game's own entry to its training mode from the title area, as its
// Offline menu makes it (uMenuLocal: battle type 5, then the select screen;
// native_charsel.cpp does the same for versus).
constexpr uintptr_t SBATTLESETTING_GET_INSTANCE = 0x140004700;
constexpr uintptr_t SBATTLESETTING_SET_BATTLE_TYPE = 0x14024E050; // (this, type)
constexpr int32_t kBattleTypeTraining = 5;
constexpr uintptr_t SGAMEUI_SET_CSS_STATE = 0x140214AC0;          // (this, state)
constexpr uintptr_t ACHRSELECT_DTI = 0x140D50128;

MatchPairing g_pairing = {};
ULONGLONG g_launchWaitTick = 0; // player 2: when player 1 was first seen fighting
ENetHost* g_matchHost = nullptr;
ENetPeer* g_matchPeer = nullptr;
ULONGLONG g_bothReadyTick = 0; // when both players finished the pre-match steps
// Set by "Return to Lobby": back in the room the player is stood up.
std::atomic<bool> g_leaveSeatOnReturn{false};
bool g_matchIsHost = false;
ULONGLONG g_phaseStartTick = 0;
bool g_launchSent = false;

// The game's own character select, shared by the two players of a pairing
// (native_charsel.h). It runs in its own area, so while it is up the lobby is
// driven from the game tick, not from the title area.
bool g_charSelWanted = false;      // CHARACTER SELECT picked; the match connection is not up yet
bool g_charSelPeerAsked = false;   // the other player has opened it: follow them in
CharSelPacket g_charSelPeerFirst = {};
bool g_charSelArea = false;        // its area is the running one, or about to be
bool g_charSelUsed = false;        // this match's teams come from the screen
bool g_charSelReturn = false;      // back in the title area after leaving it without a match
// Reached from a match's result screen: the match's netplay session carries
// it (and stays up through it), and the next game is booted from it.
bool g_charSelInMatch = false;
// A spectator's copy of the screen a match is being started from, joined
// from the room before there is any game to watch.
bool g_charSelWatchJoin = false;
ULONGLONG g_watchSelectIdleTick = 0; // when the watched slot stopped being on its way
int g_selectBootTries = 0;         // ticks the boot out of it has not committed
uint32_t g_selectSeen[2] = {};     // spectator: each side's version last put on the screen
ULONGLONG g_selectResultTick = 0;  // spectator: when the players' next game became known
ULONGLONG g_charSelStartTick = 0;
int g_presetHoldFrames = 0;        // the list just closed: its last button press is not the screen's
constexpr uint32_t kCharSelSeconds = 60;
// On the result screen's menu (REMATCH / CHARACTER SELECT / MAIN MENU): a
// player who has chosen nothing by then leaves the match and their seat.
constexpr uint32_t kResultMenuSeconds = 15; // as the game's own online result board (900 frames)
constexpr uint32_t kCharSelStageSeconds = 20;
// Past both clocks plus this (loading, the versus sequence, the launch), a
// match that still has not started is given up.
constexpr ULONGLONG kCharSelGraceMs = 75000;
// The select screen's own sprites reach down to depth 16995; the preset list
// is drawn in front of them.
constexpr int kCharSelDepthBase = 16900;
// "PLAYER n IS SELECTING THE STAGE", in the lobby canvas's 1280x720: resting
// on the stage page's window, whose top edge is at y 222 (chs_option_a: root
// at 640,222 with a 400 x 364 frame hung from its top centre).
constexpr float kStagePickerTextY = 200.0f;
// The set score on the character select, a player's or the one a spectator
// has for a first line (1280x720 space, the line's middle): under the
// screen's status bar (which ends at 667 of 720).
constexpr float kSelectOverlayY = 691.0f;

// Frames the lobby has been waiting for the native backend to come up.
std::atomic<uint32_t> g_nativeWaitFrames{0};
constexpr uint32_t kNativeSlowFrames = 180;    // show "starting" after 3 s
constexpr uint32_t kNativeFailedFrames = 900;  // give up reporting after 15 s

std::atomic<bool> g_returnRequested{false};
char g_returnReason[160] = {};
char g_pendingNotice[160] = {};

// Timestone update offered from the online menu (updater.h does the work).
enum class UpdateFlow { Idle, Checking, Offered, Downloading, Installing };
UpdateFlow g_updateFlow = UpdateFlow::Idle;
bool g_updateOfferPending = false; // a fresh visit owes the offer once known

// ---------------------------------------------------------------------------
// Roster data for the team screen
// ---------------------------------------------------------------------------
int RosterCharacterCount() { return 50; }
int32_t RosterCharacterId(int index) { return index + 1; }

const char* RosterCharacterName(int32_t id)
{
    return id >= 1 && id < kCharNameCount ? kCharNames[id] : "?";
}

const char* RosterAssistName(int32_t id, int assist)
{
    const int count = static_cast<int>(sizeof(kAssistMoveNames) / sizeof(kAssistMoveNames[0]));
    if (id < 0 || id >= count || assist < 0 || assist > 2) return "";
    return kAssistMoveNames[id].names[assist];
}

int RosterColorCount(int32_t id)
{
    const int count = ChrColors_Count(id);
    return count > 0 ? count : 1;
}

// The reserve units come from the game's live license profile, not from
// savedata.bin: the lobby only shows once the save has been applied to it,
// the license screen edits it in place, and reading it costs no file access.
// The profile is the 0x690-byte block the save's +0x20 is copied into
// (sLicense__copyIncoming, 0x140223240); table offsets as in
// doc/saved_roster_presets.md.
constexpr size_t SLICENSE_PROFILE = 0x40;
constexpr size_t PROFILE_PRESET_CHARS = 0xB8;   // int32_t[3][3]
constexpr size_t PROFILE_PRESET_ASSISTS = 0xDC;
constexpr size_t PROFILE_PRESET_COLORS = 0x100;

uint8_t* LicenseProfile()
{
    using GetInstance = void*(__fastcall*)();
    uint8_t* license = static_cast<uint8_t*>(
        reinterpret_cast<GetInstance>(_addr(SLICENSE_GET_INSTANCE))());
    return license ? license + SLICENSE_PROFILE : nullptr;
}

void LoadPresets()
{
    if (g_presetsLoaded) return;
    g_presetsLoaded = true;
    memset(g_presetValid, 0, sizeof(g_presetValid));
    const uint8_t* profile = LicenseProfile();
    g_licenseFound = profile != nullptr;
    if (!profile) return;
    const auto table = [profile](size_t offset, size_t index) {
        int32_t value = 0;
        memcpy(&value, profile + offset + index * sizeof(int32_t), sizeof(value));
        return value;
    };
    unsigned usable = 0;
    for (size_t preset = 0; preset < lobby::kReserveUnits; ++preset) {
        SavedRoster roster = {};
        bool valid = true;
        for (size_t slot = 0; slot < 3; ++slot) {
            const size_t index = preset * 3 + slot;
            roster.chars[slot] = table(PROFILE_PRESET_CHARS, index);
            roster.assists[slot] = table(PROFILE_PRESET_ASSISTS, index);
            roster.colors[slot] = table(PROFILE_PRESET_COLORS, index);
            valid &= roster.chars[slot] >= 1 && roster.chars[slot] <= 50;
            valid &= roster.assists[slot] >= 0 && roster.assists[slot] <= 2;
            valid &= roster.colors[slot] >= 0 && roster.colors[slot] <= 8;
        }
        g_presets[preset] = roster;
        g_presetValid[preset] = valid;
        usable += valid;
    }
    HookLog("LobbyFlow: read %u reserve units from the live profile\n", usable);
}

int RosterPresetCount()
{
    LoadPresets();
    return g_licenseFound ? lobby::kReserveUnits : 0;
}

bool RosterPreset(int index, Team* team)
{
    LoadPresets();
    if (!team || index < 0 || index >= lobby::kReserveUnits || !g_presetValid[index]) return false;
    for (int i = 0; i < 3; ++i) {
        team->chars[i] = g_presets[index].chars[i];
        team->assists[i] = g_presets[index].assists[i];
        team->colors[i] = g_presets[index].colors[i];
        // A reserve unit may hold a color this install cannot load.
        if (!ChrColors_Available(team->chars[i], team->colors[i])) team->colors[i] = 0;
    }
    return true;
}

// Writes a team into a reserve unit of the live profile, where the license
// screen edits them too. The save file follows from PumpReserveSave: the
// profile is the block sGameConfig__packLiveStateIntoSavePayload
// (0x14024F210) copies into the save at +0x20.
bool RosterSetPreset(int index, const Team& team)
{
    LoadPresets();
    uint8_t* profile = LicenseProfile();
    if (!profile || index < 0 || index >= lobby::kReserveUnits) return false;
    for (int i = 0; i < 3; ++i) {
        if (team.chars[i] < 1 || team.chars[i] > 50 || team.assists[i] < 0 ||
            team.assists[i] > 2 || team.colors[i] < 0 || team.colors[i] > 7)
            return false;
        // The game's own team editor never puts a character in twice.
        for (int j = 0; j < i; ++j)
            if (team.chars[j] == team.chars[i]) return false;
    }
    SavedRoster& roster = g_presets[index];
    bool changed = !g_presetValid[index];
    for (int i = 0; i < 3; ++i)
        changed |= roster.chars[i] != team.chars[i] || roster.assists[i] != team.assists[i] ||
                   roster.colors[i] != team.colors[i];
    if (!changed) return true;
    for (int i = 0; i < 3; ++i) {
        roster.chars[i] = team.chars[i];
        roster.assists[i] = team.assists[i];
        roster.colors[i] = team.colors[i];
        const size_t at = (static_cast<size_t>(index) * 3 + i) * sizeof(int32_t);
        memcpy(profile + PROFILE_PRESET_CHARS + at, &team.chars[i], sizeof(int32_t));
        memcpy(profile + PROFILE_PRESET_ASSISTS + at, &team.assists[i], sizeof(int32_t));
        memcpy(profile + PROFILE_PRESET_COLORS + at, &team.colors[i], sizeof(int32_t));
    }
    g_presetValid[index] = true;
    g_reserveSavePending = true;
    HookLog("LobbyFlow: reserve unit %c set to %d/%d/%d\n", 'A' + index, team.chars[0],
            team.chars[1], team.chars[2]);
    return true;
}

int RosterStageCount() { return kStageCount; }
int32_t RosterStageId(int index)
{
    return index >= 0 && index < kStageCount ? kStages[index].id : lobby::kStageAny;
}
const char* RosterStageName(int32_t id)
{
    for (int i = 0; i < kStageCount; ++i)
        if (kStages[i].id == id) return kStages[i].name;
    return "";
}

// The stage a match is fought on: one of the two players' preferred stages,
// picked at random by player 1. A player with no preference goes along with
// the other's; when neither has one it is any stage but the training room.
int32_t PickMatchStage(int localStage, int opponentStage)
{
    LARGE_INTEGER counter = {};
    QueryPerformanceCounter(&counter);
    const uint32_t roll = static_cast<uint32_t>(counter.QuadPart ^ (counter.QuadPart >> 17) ^
                                                GetTickCount64() * 2654435761u);
    const bool localSet = RosterStageName(localStage)[0] != '\0';
    const bool opponentSet = RosterStageName(opponentStage)[0] != '\0';
    if (localSet && opponentSet) return (roll >> 8) & 1 ? localStage : opponentStage;
    if (localSet) return localStage;
    if (opponentSet) return opponentStage;
    int32_t pool[32];
    int count = 0;
    for (int i = 0; i < kStageCount && count < 32; ++i)
        if (kStages[i].id != 0) pool[count++] = kStages[i].id;
    return count ? pool[(roll >> 8) % count] : g_rosterPrefs.stageId;
}

// Fills in a team's random members (kCharRandom, kCharRandomAll) for a match:
// a character not already on the team, one of its installed colors and one of
// its assists. Player 1 does this for both teams as it launches, so both
// players see the same result. A `shared` draw is one both players make for
// themselves from the same state (LobbyFlow_RerollRandomMembers): it keeps to
// the six standard colors, which every install has.
void ResolveRandomMembers(Team& team, uint32_t& state, bool shared = false)
{
    const auto next = [&state] {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return state >> 8;
    };
    for (int i = 0; i < 3; ++i) {
        if (!lobby::IsRandomMember(team.chars[i])) continue;
        int32_t pool[50];
        int count = 0;
        for (int32_t id = 1; id <= 50; ++id)
            if (id != team.chars[0] && id != team.chars[1] && id != team.chars[2])
                pool[count++] = id;
        const int32_t id = pool[next() % count];
        const int colors = shared ? 6 : RosterColorCount(id);
        team.chars[i] = id;
        team.colors[i] = static_cast<int32_t>(next() % colors);
        team.assists[i] = static_cast<int32_t>(next() % 3);
    }
}

uint32_t RandomSeed()
{
    LARGE_INTEGER counter = {};
    QueryPerformanceCounter(&counter);
    const uint32_t seed = static_cast<uint32_t>(counter.QuadPart ^ (counter.QuadPart >> 17) ^
                                                GetTickCount64() * 2654435761u);
    return seed ? seed : 0x9E3779B9u;
}

const RosterSource kRosterSource = {
    RosterCharacterCount, RosterCharacterId, RosterCharacterName, RosterAssistName,
    RosterColorCount,     RosterPresetCount, RosterPreset,
    RosterSetPreset,
    RosterStageCount,     RosterStageId,     RosterStageName,
};

// ---------------------------------------------------------------------------
// Preferences (Timestone.ini)
// ---------------------------------------------------------------------------
void SettingsPath(char* path, size_t size)
{
    LaunchMenuUtils::GetSettingsPath(path, size);
}

// Spectating: how much is drawn over the match (LobbyFlow_GetSpectatorOverlay).
std::atomic<int> g_spectatorOverlay{2};
// Playing: whether the set score is drawn over the match.
std::atomic<bool> g_scoreDisplay{true};

// A team read from the ini may hold a character twice (teams could before
// presets existed, and the file can be edited): the later one becomes the
// first character not on the team, in its first color.
void RemoveDuplicateCharacters(Team& team)
{
    for (int i = 1; i < 3; ++i) {
        bool repeated = false;
        for (int j = 0; j < i; ++j) repeated |= team.chars[j] == team.chars[i];
        // Any number of members may be left to chance.
        if (!repeated || lobby::IsRandomMember(team.chars[i])) continue;
        for (int32_t id = 1; id <= 50; ++id) {
            if (id == team.chars[0] || id == team.chars[1] || id == team.chars[2]) continue;
            team.chars[i] = id;
            team.colors[i] = 0;
            break;
        }
    }
}

// Names are kept in Timestone.ini as plain ASCII whatever was typed. The ini
// is read and written through the system code page, which UTF-8 does not
// survive on a double-byte one (a Japanese system), so every byte above ASCII,
// and '%' itself, is stored as %XX.
std::string EscapeIniText(const char* utf8)
{
    std::string out;
    for (const char* c = utf8; *c; ++c) {
        const unsigned char byte = static_cast<unsigned char>(*c);
        if (byte >= 0x80 || byte == '%') {
            char escaped[4];
            snprintf(escaped, sizeof(escaped), "%%%02X", byte);
            out += escaped;
        } else {
            out += *c;
        }
    }
    return out;
}

void ReadIniText(const char* section, const char* key, char* out, size_t size, const char* path)
{
    char raw[3 * kChatCapacity] = {};
    GetPrivateProfileStringA(section, key, "", raw, sizeof(raw), path);
    const auto hex = [](char c) {
        return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10
             : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
    };
    std::string text;
    for (const char* c = raw; *c; ++c) {
        if (*c == '%' && hex(c[1]) >= 0 && hex(c[2]) >= 0) {
            text += static_cast<char>(hex(c[1]) * 16 + hex(c[2]));
            c += 2;
        } else {
            text += *c;
        }
    }
    // Whole characters only, as many as fit.
    size_t length = 0;
    while (length < text.size()) {
        uint32_t codepoint;
        const size_t step = DecodeUtf8(text.c_str() + length, &codepoint);
        if (length + step >= size) break;
        length += step;
    }
    memcpy(out, text.data(), length);
    out[length] = '\0';
}

UiPrefs LoadPrefs()
{
    char path[MAX_PATH] = {};
    SettingsPath(path, sizeof(path));
    // SpectatorOverlay is the on/off this was before it had three values: it
    // is the default, off as none and on as full.
    g_scoreDisplay.store(GetPrivateProfileIntA("Lobby", "ScoreDisplay", 1, path) != 0,
                         std::memory_order_relaxed);
    const int overlayDefault = GetPrivateProfileIntA("Lobby", "SpectatorOverlay", 1, path) ? 2 : 0;
    const int overlay = GetPrivateProfileIntA("Lobby", "SpectatorOverlayLevel", overlayDefault, path);
    g_spectatorOverlay.store(overlay >= 0 && overlay <= 2 ? overlay : 2,
                             std::memory_order_relaxed);
    g_rosterPrefs = ConnectRoster_Load(path, ConnectRoster{});

    UiPrefs prefs = {};
    for (int i = 0; i < 3; ++i) {
        prefs.team.chars[i] = g_rosterPrefs.chars[i];
        prefs.team.assists[i] = g_rosterPrefs.assists[i];
        prefs.team.colors[i] = g_rosterPrefs.colors[i];
    }
    bool valid = true;
    for (int i = 0; i < 3; ++i) {
        valid &= prefs.team.chars[i] >= 1 && prefs.team.chars[i] <= 50 &&
                 prefs.team.assists[i] >= 0 && prefs.team.assists[i] <= 2;
    }
    if (!valid) prefs.team = Team{{CHR_RYU, CHR_WOLVERINE, CHR_DANTE}, {0, 0, 0}, {0, 0, 0}};
    // A color that cannot be loaded costs the color, not the whole team.
    for (int i = 0; i < 3; ++i) {
        if (!ChrColors_Available(prefs.team.chars[i], prefs.team.colors[i]))
            prefs.team.colors[i] = 0;
    }

    RemoveDuplicateCharacters(prefs.team);

    // The player's own teams: [LobbyPresets] NameN, and TeamN as nine numbers
    // (character, assist, color for each member). An empty TeamN is a free slot.
    for (int i = 0; i < lobby::kTeamPresets; ++i) {
        lobby::TeamPreset& preset = prefs.presets[i];
        char key[16], text[96] = {};
        snprintf(key, sizeof(key), "Team%d", i + 1);
        GetPrivateProfileStringA("LobbyPresets", key, "", text, sizeof(text), path);
        int v[9] = {};
        if (sscanf(text, "%d,%d,%d,%d,%d,%d,%d,%d,%d", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5],
                   &v[6], &v[7], &v[8]) != 9)
            continue;
        bool usable = true;
        for (int m = 0; m < 3; ++m) {
            preset.team.chars[m] = v[m * 3];
            preset.team.assists[m] = v[m * 3 + 1];
            preset.team.colors[m] = v[m * 3 + 2];
            const bool random = lobby::IsRandomMember(preset.team.chars[m]);
            usable &= (random || (preset.team.chars[m] >= 1 && preset.team.chars[m] <= 50)) &&
                      preset.team.assists[m] >= 0 && preset.team.assists[m] <= 2;
            if (usable &&
                (random || !ChrColors_Available(preset.team.chars[m], preset.team.colors[m])))
                preset.team.colors[m] = 0;
        }
        if (!usable) continue;
        RemoveDuplicateCharacters(preset.team);
        preset.used = true;
        snprintf(key, sizeof(key), "Name%d", i + 1);
        ReadIniText("LobbyPresets", key, preset.name, sizeof(preset.name), path);
        if (!preset.name[0]) snprintf(preset.name, sizeof(preset.name), "PRESET %d", i + 1);
    }
    // The team in use: one of those, or a reserve unit (kTeamPresets + 0..2).
    // Before there were presets, [Lobby] Preset named a reserve unit or -1.
    prefs.slot = GetPrivateProfileIntA("Lobby", "TeamSlot", -1, path);
    if (prefs.slot < 0 || prefs.slot >= lobby::kTeamSlots) {
        const int reserve = GetPrivateProfileIntA("Lobby", "Preset", -1, path);
        prefs.slot = reserve >= 0 && reserve < lobby::kReserveUnits ? lobby::kTeamPresets + reserve
                                                                    : -1;
    }
    if (prefs.slot >= 0 && prefs.slot < lobby::kTeamPresets && !prefs.presets[prefs.slot].used)
        prefs.slot = -1;
    if (prefs.slot < 0) {
        // No team chosen yet: the first preset, made from the team so far if
        // there is none.
        for (int i = 0; i < lobby::kTeamPresets && prefs.slot < 0; ++i)
            if (prefs.presets[i].used) prefs.slot = i;
        if (prefs.slot < 0) {
            prefs.slot = 0;
            prefs.presets[0].used = true;
            prefs.presets[0].team = prefs.team;
            snprintf(prefs.presets[0].name, sizeof(prefs.presets[0].name), "PRESET 1");
        }
    }
    // A reserve unit's team is read from the game once the lobby shows
    // (LobbyUi::RefreshPreset); until then the team last used stands.
    if (prefs.slot < lobby::kTeamPresets) prefs.team = prefs.presets[prefs.slot].team;
    prefs.icon = GetPrivateProfileIntA("Lobby", "Icon", lobby::kIconSteam, path);
    if (prefs.icon < lobby::kIconSteam || prefs.icon > lobby::kIconMax) prefs.icon = lobby::kIconSteam;
    // The preferred stage starts as Bonne Wonderland.
    constexpr int kDefaultStage = 105;
    prefs.stage = GetPrivateProfileIntA("Lobby", "Stage", kDefaultStage, path);
    if (!RosterStageName(prefs.stage)[0]) prefs.stage = lobby::kStageAny;
    ReadIniText("Lobby", "RoomName", prefs.create.name, sizeof(prefs.create.name), path);
    prefs.create.maxMembers = GetPrivateProfileIntA("Lobby", "RoomSize", kDefaultMembers, path);
    prefs.create.slotCount = GetPrivateProfileIntA("Lobby", "RoomSlots", 2, path);
    const int visibility = GetPrivateProfileIntA("Lobby", "RoomVisibility", 0, path);
    prefs.create.visibility = visibility == 1 ? Visibility::FriendsOnly
                            : visibility == 2 ? Visibility::Private : Visibility::Public;
    prefs.create.firstTo = GetPrivateProfileIntA("Lobby", "RoomFirstTo", 3, path);
    // The advanced settings, as the player last created a lobby with them.
    prefs.create.charSelectOnly = GetPrivateProfileIntA("Lobby", "RoomCharSelectOnly", 0, path) != 0;
    prefs.create.noRematchTimer = GetPrivateProfileIntA("Lobby", "RoomNoRematchTimer", 0, path) != 0;
    prefs.create.allowHotkeys = GetPrivateProfileIntA("Lobby", "RoomAllowHotkeys", 0, path) != 0;
    prefs.create.allowFreePicks = GetPrivateProfileIntA("Lobby", "RoomWackyTeams", 0, path) != 0;
    const int rotation = GetPrivateProfileIntA("Lobby", "RoomRotation", 1, path);
    prefs.create.rotation = lobby::IsRotation(rotation) ? static_cast<Rotation>(rotation)
                                                        : Rotation::WinnerStays;
    prefs.create.music = GetPrivateProfileIntA("Lobby", "RoomMusic", lobby::kMusicDefault, path);
    if (lobby::FindMusicTrack(prefs.create.music) < 0) prefs.create.music = lobby::kMusicDefault;
    prefs.muteMusic = GetPrivateProfileIntA("Lobby", "MuteMusic", 0, path) != 0;
    // -1 is AUTO, otherwise the delay itself.
    const int preferredDelay = GetPrivateProfileIntA("Lobby", "PreferredDelay", -1, path);
    prefs.delayPick = preferredDelay >= 0 && preferredDelay < lobby::kMaxDelayPick
        ? preferredDelay + 1 : lobby::kDelayPickAuto;
    prefs.debugReplays = GetPrivateProfileIntA("Lobby", "DebugReplays", 0, path) != 0;
    return prefs;
}

void SavePrefs(const UiPrefs& prefs)
{
    char path[MAX_PATH] = {};
    SettingsPath(path, sizeof(path));
    // The launcher's roster shares these keys and knows no random member: it
    // keeps a team of real characters, the last one this player used.
    bool anyRandom = false;
    for (int i = 0; i < 3; ++i) anyRandom |= lobby::IsRandomMember(prefs.team.chars[i]);
    for (int i = 0; i < 3 && !anyRandom; ++i) {
        g_rosterPrefs.chars[i] = prefs.team.chars[i];
        g_rosterPrefs.assists[i] = prefs.team.assists[i];
        g_rosterPrefs.colors[i] = prefs.team.colors[i];
    }
    ConnectRoster_Save(path, g_rosterPrefs);
    std::vector<IniSafe_Entry> entries = {
        {"Lobby", "TeamSlot", std::to_string(prefs.slot)},
        {"Lobby", "Icon", std::to_string(prefs.icon)},
        {"Lobby", "Stage", std::to_string(prefs.stage)},
        {"Lobby", "RoomName", EscapeIniText(prefs.create.name)},
        {"Lobby", "RoomSize", std::to_string(prefs.create.maxMembers)},
        {"Lobby", "RoomSlots", std::to_string(prefs.create.slotCount)},
        {"Lobby", "RoomVisibility", std::to_string(static_cast<int>(prefs.create.visibility))},
        {"Lobby", "RoomMusic", std::to_string(prefs.create.music)},
        {"Lobby", "MuteMusic", prefs.muteMusic ? "1" : "0"},
        {"Lobby", "PreferredDelay", std::to_string(prefs.delayPick - 1)},
        {"Lobby", "RoomFirstTo", std::to_string(prefs.create.firstTo)},
        {"Lobby", "RoomRotation", std::to_string(static_cast<int>(prefs.create.rotation))},
        {"Lobby", "RoomCharSelectOnly", prefs.create.charSelectOnly ? "1" : "0"},
        {"Lobby", "RoomNoRematchTimer", prefs.create.noRematchTimer ? "1" : "0"},
        {"Lobby", "RoomAllowHotkeys", prefs.create.allowHotkeys ? "1" : "0"},
        {"Lobby", "RoomWackyTeams", prefs.create.allowFreePicks ? "1" : "0"},
    };
    for (int i = 0; i < lobby::kTeamPresets; ++i) {
        const lobby::TeamPreset& preset = prefs.presets[i];
        const std::string number = std::to_string(i + 1);
        std::string team;
        for (int m = 0; preset.used && m < 3; ++m)
            team += (m ? "," : "") + std::to_string(preset.team.chars[m]) + "," +
                    std::to_string(preset.team.assists[m]) + "," +
                    std::to_string(preset.team.colors[m]);
        entries.push_back({"LobbyPresets", "Name" + number,
                           preset.used ? EscapeIniText(preset.name) : std::string()});
        entries.push_back({"LobbyPresets", "Team" + number, team});
    }
    IniSafe_WriteBatch(entries.data(), entries.size(), path);
}

// The settings screen's rows that are not the lobby's own preferences. The
// routing choice is read whenever a connection is made, so it holds from the
// next lobby on; the top menu is only reachable outside one.
bool SettingGet(lobby::Setting setting)
{
    switch (setting) {
    case lobby::Setting::Fullscreen: return D3D9Reset_IsFullscreen();
    case lobby::Setting::Vsync: return IsLaunchVsyncEnabled();
    case lobby::Setting::RelayOnly: return SteamLobby_IsRelayOnly();
    case lobby::Setting::ScoreDisplay: return LobbyFlow_GetScoreDisplay();
    case lobby::Setting::DiscordPresence: return DiscordPresence_IsEnabled();
    case lobby::Setting::TextFilter: return TextFilter_GetMode() == TextFilterMode::Auto;
    case lobby::Setting::PainVoiceFix: return PainVoice_IsEnabled();
    case lobby::Setting::AutoUploadLogs: return LogUpload_AutoEnabled();
    default: return false;
    }
}

bool SettingSet(lobby::Setting setting, bool on)
{
    switch (setting) {
    case lobby::Setting::Fullscreen: // DISPLAY MODE: on to the next one
        return D3D9Reset_SetDisplayMode(static_cast<DisplayMode>(
            (static_cast<int>(D3D9Reset_GetDisplayMode()) + 1) % (D3D9Ex_FullscreenAvailable() ? 3 : 2)));
    case lobby::Setting::Vsync: return D3D9Reset_SetVsync(on);
    case lobby::Setting::RelayOnly: return SteamLobby_SetRelayOnly(on);
    case lobby::Setting::ScoreDisplay: return LobbyFlow_SetScoreDisplay(on);
    case lobby::Setting::TextFilter:
        return TextFilter_SetMode(on ? TextFilterMode::Auto : TextFilterMode::Off);
    case lobby::Setting::DiscordPresence: return DiscordPresence_SetEnabled(on);
    case lobby::Setting::PainVoiceFix: return PainVoice_SetEnabled(on);
    case lobby::Setting::AutoUploadLogs: return LogUpload_SetAuto(on);
    default: return false;
    }
}

bool SettingAvailable(lobby::Setting setting)
{
    return setting != lobby::Setting::DiscordPresence || DiscordPresence_Available();
}
// The display's modes, as the Esc menu lists them (escmenu_imgui.cpp): what
// sRender__enumerateAdapterModes accepts, one entry per size.
const std::vector<D3DDISPLAYMODE>& DisplayModes()
{
    static std::vector<D3DDISPLAYMODE> modes;
    static bool loaded = false;
    if (loaded) return modes;
    IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!d3d) return modes;
    const UINT count = d3d->GetAdapterModeCount(D3DADAPTER_DEFAULT, D3DFMT_X8R8G8B8);
    for (UINT i = 0; i < count; ++i) {
        D3DDISPLAYMODE mode = {};
        if (FAILED(d3d->EnumAdapterModes(D3DADAPTER_DEFAULT, D3DFMT_X8R8G8B8, i, &mode)) ||
            mode.Width < 640 || mode.Height < 480 || (mode.Width & 7) != 0)
            continue;
        if (std::none_of(modes.begin(), modes.end(), [&](const D3DDISPLAYMODE& entry) {
                return entry.Width == mode.Width && entry.Height == mode.Height;
            }))
            modes.push_back(mode);
    }
    d3d->Release();
    loaded = true;
    return modes;
}

int ResolutionCount() { return static_cast<int>(DisplayModes().size()); }

bool ResolutionAt(int index, int* width, int* height)
{
    if (index < 0) {
        UINT w = 0, h = 0;
        if (!D3D9Reset_GetResolution(w, h)) return false;
        *width = static_cast<int>(w);
        *height = static_cast<int>(h);
        return true;
    }
    const std::vector<D3DDISPLAYMODE>& modes = DisplayModes();
    if (index >= static_cast<int>(modes.size())) return false;
    *width = static_cast<int>(modes[index].Width);
    *height = static_cast<int>(modes[index].Height);
    return true;
}

bool ResolutionSet(int index)
{
    const std::vector<D3DDISPLAYMODE>& modes = DisplayModes();
    if (index < 0 || index >= static_cast<int>(modes.size())) return false;
    return D3D9Reset_SetResolution(modes[index].Width, modes[index].Height);
}

int LevelGet(lobby::Level setting)
{
    return setting == lobby::Level::NetStats ? FrameStepper_GetStatusHudMode()
                                             : LobbyFlow_GetSpectatorOverlay();
}

bool LevelSet(lobby::Level setting, int level)
{
    return setting == lobby::Level::NetStats ? FrameStepper_SetStatusHudMode(level)
                                             : LobbyFlow_SetSpectatorOverlay(level);
}

// TEXT FILTER on auto says what that comes to: whether Steam is filtering.
const char* ValueText(lobby::Setting setting)
{
    static const char* const displayModes[] = {"WINDOWED", "BORDERLESS", "FULLSCREEN"};
    if (setting == lobby::Setting::Fullscreen)
        return displayModes[static_cast<int>(D3D9Reset_GetDisplayMode())];
    if (setting != lobby::Setting::TextFilter || TextFilter_GetMode() != TextFilterMode::Auto)
        return nullptr;
    const int filters = TextFilter_SteamFilters();
    return filters < 0 ? nullptr : filters ? "AUTO (ON)" : "AUTO (OFF)";
}

// The REPLAYS screen's list, from the replay library (replay.h).
int ReplayRefresh() { return Replay_LibraryRefresh(); }

bool ReplayItemAt(int index, lobby::ReplayItem* item)
{
    const ReplayEntry* entry = Replay_LibraryEntry(index);
    if (!entry || !item) return false;
    const ReplayFileHeader& header = entry->header;
    *item = lobby::ReplayItem{};
    // The file's name begins "2026-11-30_21-04-17".
    if (strlen(entry->name) >= 19)
        snprintf(item->when, sizeof(item->when), "%.10s %.2s:%.2s", entry->name, entry->name + 11,
                 entry->name + 14);
    for (int team = 0; team < 2; ++team) {
        item->names[team] = header.names[team];
        for (int member = 0; member < 3; ++member) {
            item->chars[team][member] = header.config.chars[team][member];
            item->colors[team][member] = header.config.colors[team][member];
        }
    }
    item->stage = header.config.stageId;
    item->frames = header.frames;
    item->winner = header.winner == 0 || header.winner == 1 ? header.winner : -1;
    item->desync = (header.flags & REPLAY_FLAG_DESYNC) != 0;
    item->crash = (header.flags & REPLAY_FLAG_CRASH) != 0;
    item->otherVersion = strcmp(header.build, Replay_BuildVersion()) != 0;
    return true;
}

bool ReplayPlay(int index, bool rollbackTest)
{
    // From the top menu only: a room member has matches to be ready for.
    if (g_phase != Phase::Lobby || g_spectating || (g_service && g_service->Room().inRoom))
        return false;
    return Replay_Open(index, rollbackTest ? ReplayMode::RollbackTest : ReplayMode::Watch);
}
bool ReplayRemove(int index) { return Replay_LibraryDelete(index); }
constexpr lobby::ReplaySource kReplaySource = {ReplayRefresh, ReplayItemAt, ReplayPlay,
                                               ReplayRemove};

constexpr lobby::SettingsSource kSettingsSource = {SettingGet, SettingSet, ResolutionCount,
                                                   ResolutionAt, ResolutionSet, LevelGet,
                                                   LevelSet, SettingAvailable, ValueText,
                                                   Hotkey_Name, Hotkey_Set, Hotkey_ResetAll};

// ---------------------------------------------------------------------------
// Native helpers
// ---------------------------------------------------------------------------
bool RequestTitleArea()
{
    const uint64_t area = *reinterpret_cast<uint64_t*>(_addr(SAREA_INSTANCE_PTR));
    if (!area) return false;
    using RequestTransition = void(__fastcall*)(uint64_t, void*);
    const RequestTransition request = *reinterpret_cast<RequestTransition*>(
        *reinterpret_cast<uint64_t*>(area) + SAREA_VT_REQUEST_TRANSITION);
    request(area, reinterpret_cast<void*>(_addr(ATITLE_DTI)));
    return true;
}

// aTitle::init spawns the press-start screen or the main menu. The lobby
// replaces both, so retire whichever one this entry created.
void RetireNativeTitleUnits(uint64_t titleArea)
{
    for (const size_t offset : {ATITLE_TITLE_MENU, ATITLE_MAIN_MENU}) {
        void*& unit = *reinterpret_cast<void**>(titleArea + offset);
        if (!unit) continue;
        uint32_t& flags = *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(unit) + CUNIT_FLAGS);
        const uint32_t state = flags & 7u;
        if (state == 1 || state == 2) {
            // A menu that is mid-transition is "fixed", and its kill then
            // leaves the layout scheduler running; it must go with the menu.
            flags &= ~CUNIT_FIX;
            using Kill = void(__fastcall*)(void*);
            void* layout = nullptr;
            if (offset == ATITLE_MAIN_MENU) {
                using RefGet = void*(__fastcall*)(void*);
                layout = reinterpret_cast<RefGet>(_addr(UNIT_REF_GET))(
                    static_cast<uint8_t*>(unit) + UMENUMAIN_LAYOUT_REF);
            }
            (*reinterpret_cast<Kill*>(*reinterpret_cast<uint8_t**>(unit) + CUNIT_VT_KILL))(unit);
            if (layout) {
                const uint32_t layoutState = *reinterpret_cast<uint32_t*>(
                    static_cast<uint8_t*>(layout) + CUNIT_FLAGS) & 7u;
                if (layoutState == 1 || layoutState == 2) {
                    (*reinterpret_cast<Kill*>(*reinterpret_cast<uint8_t**>(layout) + CUNIT_VT_KILL))(layout);
                    HookLog("LobbyFlow: killed the main menu layout left behind by its menu\n");
                }
            }
            HookLog("LobbyFlow: retired native title unit at aTitle+0x%X (state %u -> %u)\n",
                    static_cast<unsigned>(offset), state, flags & 7u);
        }
        unit = nullptr;
    }
}


// Called every title-area frame: each reload of the area clears the mode.
void EnsureFramePacing()
{
    Native_EnsurePadSlotsActive();
    const uint64_t main = *reinterpret_cast<uint64_t*>(_addr(SMAIN_INSTANCE_PTR));
    if (!main || *reinterpret_cast<uint8_t*>(main + SMAIN_FRAME_WAIT)) return;
    using SetFrameWait = void(__fastcall*)(uint64_t, bool);
    reinterpret_cast<SetFrameWait>(_addr(SMAIN_SET_FRAME_WAIT))(main, true);
    HookLog("LobbyFlow: enabled sMain frame-wait pacing for the title area\n");
}

// The menu theme is two synchronised layers (cue 13 -> bgm_gm_035, cue 14 ->
// bgm_gm_036, stream type 10 in sound\bgm\bgm). Requesting the cues only
// queues them: the main menu itself (uMenuMain vfn38, 0x1403E89A0) then mutes
// the layer the player's BGM setting does not use and releases both, and
// without that step they never become audible.
constexpr uintptr_t SGAMECONFIG_GET_BGM_STYLE = 0x140251640;   // (config) -> 0 or not
constexpr uintptr_t GSOUND_RESOLVE_SOUND_REF = 0x1402AA2B0;    // (this, cRef* out, index)
constexpr uintptr_t GSOUND_SET_CUE_CHANNEL_VOLUME = 0x1402AF010; // (this, ref, cue, 0, channel, vol)
constexpr uintptr_t GSOUND_RELEASE_CUE = 0x1402AEAE0;          // (this, cRef* out, cue)
constexpr uint32_t kAllChannels = 0xFFFFFFFFu;
// Set while the title area reloads with the menu theme already playing, in
// either direction between the lobby and the real main menu. The game would
// otherwise fade it (the dying main menu) or restart it (aTitle::init for the
// main-menu boot state); both are swallowed so the music runs straight through.
bool g_keepMenuTheme = false;
uint32_t g_menuThemeKickFrames = 0; // repeat the release once, a little later

// --- Set in progress (first to N) ---------------------------------------------
// A room match is a set: games are counted from the result phase the game
// reaches on both peers (the simulation is shared, so both count the same),
// rematches run until someone has the room's "first to" number, then both
// players return to the room on their own.
constexpr uint32_t kResultCountTicks = 30;       // result phase must hold this long
constexpr uint32_t kResultGoneTicks = 120;       // ...and be gone this long to re-arm
constexpr uint32_t kSetEndDelayTicks = 150;      // let the win pose play before leaving
int g_setFirstTo = 1;
// Rules of the set about to start, as player 1 read them off the room; -1
// until known. Player 2 gets them over the match connection (PumpHandshake).
int g_launchFirstTo = -1;
Rotation g_launchRotation = Rotation::WinnerStays;
// Team members drawn again for every game of the set (kCharRandomAll), as
// SetFormatPacket carries them: bits 0..2 player 1's, bits 3..5 player 2's.
// Player 1 decides both and the seed every draw is worked out from.
uint32_t g_rerollMask = 0;
uint32_t g_rerollSeed = 0;
int g_setWins[2] = {0, 0}; // [0] local, [1] opponent
bool g_setOver = false;
uint32_t g_setOverTicks = 0;
bool g_resultSeen = false;    // set by the result hooks, consumed each game tick
int32_t g_resultWinTeam = -1;
uint32_t g_resultTicks = 0;
uint32_t g_resultGoneTicks = 0;
bool g_gameCounted = false;

void ResetSet(int firstTo)
{
    g_setFirstTo = firstTo < 0 ? 1 : firstTo; // 0: endless, no set to win
    g_setWins[0] = g_setWins[1] = 0;
    g_setOver = false;
    g_setOverTicks = 0;
    g_resultSeen = false;
    g_resultTicks = 0;
    g_resultGoneTicks = 0;
    g_gameCounted = false;
}

enum class Bgm { None, MainMenu, Room };
Bgm g_bgm = Bgm::None; // what the lobby believes is playing (game thread)
int32_t g_roomTrack = lobby::kMusicDefault; // lobby_music.h id, while g_bgm is Room

// What should be playing right now: the menu theme on the lobby's own menus,
// and in a room whatever its host chose (the native room track by default).
// A host who picks the menu theme gets the same two-layer playback as the
// menus, so it also carries on unbroken when the room is entered or left.
struct WantedBgm {
    Bgm bgm;
    int32_t track;
};
WantedBgm CurrentWantedBgm()
{
    const bool inRoom = g_service && g_service->Room().inRoom;
    // Outside a room the only other music is the track being auditioned in
    // the create screen's list; closing the list returns to the menu theme.
    const int32_t preview = !inRoom && g_ui ? g_ui->PreviewMusic() : -1;
    if (!inRoom && preview < 0) return {Bgm::MainMenu, lobby::kMusicDefault};
    const int32_t track = inRoom ? g_service->Room().music : preview;
    if (track == lobby::kMusicNone) return {Bgm::None, lobby::kMusicDefault};
    if (inRoom && g_ui && g_ui->Prefs().muteMusic) {
        // A guest who muted the lobby's music; the host always hears their own.
        const RoomState& room = g_service->Room();
        bool isHost = false;
        for (int i = 0; i < room.memberCount; ++i)
            isHost |= room.members[i].isLocal && room.members[i].isHost;
        if (!isHost) return {Bgm::None, lobby::kMusicDefault};
    }
    if (lobby::MusicCue(track) == lobby::kMusicCueMainMenu)
        return {Bgm::MainMenu, lobby::kMusicDefault};
    return {Bgm::Room, track};
}

void PlayRoomTrack(void* sound, int32_t track)
{
    using PlayCue = void*(__fastcall*)(void*, void*, uint32_t, int32_t, char, char);
    alignas(16) uint8_t handle[32] = {};
    reinterpret_cast<PlayCue>(_addr(GSOUND_PLAY_SYSTEM_CUE))(
        sound, handle, static_cast<uint32_t>(lobby::MusicCue(track)), lobby::MusicVariant(track),
        1, 1);
    g_roomTrack = track;
    if (*reinterpret_cast<uint64_t*>(handle + 8) == UINT64_MAX)
        HookLog("LobbyFlow: room music cue %d variant %d did not start\n", lobby::MusicCue(track),
                lobby::MusicVariant(track));
}

// Mutes the unused layer and releases both, as uMenuMain does. Returns false
// if the theme's cue is not queued or playing at all.
bool ReleaseMenuThemeLayers(void* sound)
{
    using GetConfig = void*(__fastcall*)();
    using GetStyle = int32_t(__fastcall*)(void*);
    using ResolveRef = void*(__fastcall*)(void*, void*, uint32_t);
    using SetChannelVolume = void(__fastcall*)(void*, void*, uint32_t, uint64_t, uint32_t, float);
    using ReleaseCue = void*(__fastcall*)(void*, void*, uint32_t);
    void* config = reinterpret_cast<GetConfig>(_addr(SGAMECONFIG_GET_INSTANCE))();
    const int32_t style =
        config ? reinterpret_cast<GetStyle>(_addr(SGAMECONFIG_GET_BGM_STYLE))(config) : 0;
    alignas(16) uint8_t ref[32] = {};
    void* bank = reinterpret_cast<ResolveRef>(_addr(GSOUND_RESOLVE_SOUND_REF))(sound, ref, 0);
    reinterpret_cast<SetChannelVolume>(_addr(GSOUND_SET_CUE_CHANNEL_VOLUME))(
        sound, bank, style == 0 ? kCueMenuThemeB : kCueMenuThemeA, 0, kAllChannels, 0.0f);
    alignas(16) uint8_t handle[32] = {};
    const ReleaseCue release = reinterpret_cast<ReleaseCue>(_addr(GSOUND_RELEASE_CUE));
    release(sound, handle, kCueMenuThemeA);
    const bool present = *reinterpret_cast<uint64_t*>(handle + 8) != UINT64_MAX;
    release(sound, handle, kCueMenuThemeB);
    return present;
}

// Starts the menu theme, or lets it carry on if it is already there.
void PlayMenuTheme(void* sound, bool restart)
{
    using PlayCue = void*(__fastcall*)(void*, void*, uint32_t, int32_t, char, char);
    const PlayCue play = reinterpret_cast<PlayCue>(_addr(GSOUND_PLAY_SYSTEM_CUE));
    if (!restart && ReleaseMenuThemeLayers(sound))
        return;
    alignas(16) uint8_t handle[32] = {};
    play(sound, handle, kCueMenuThemeA, 0, 0, 1);
    play(sound, handle, kCueMenuThemeB, 0, 0, 1);
    ReleaseMenuThemeLayers(sound);
    g_menuThemeKickFrames = 20;
}

void SetBgm(Bgm wanted, int32_t track = lobby::kMusicDefault)
{
    if (wanted == g_bgm && (wanted != Bgm::Room || track == g_roomTrack)) return;
    using GetInstance = void*(__fastcall*)();
    void* sound = reinterpret_cast<GetInstance>(_addr(GSOUND_GET_INSTANCE))();
    if (!sound) return;
    using FadeOut = void(__fastcall*)(void*, int32_t);
    if (g_bgm != Bgm::None)
        reinterpret_cast<FadeOut>(_addr(GSOUND_FADE_OUT_BGM))(sound, kBgmSwitchFadeMs);
    if (wanted == Bgm::MainMenu) {
        PlayMenuTheme(sound, true);
    } else if (wanted == Bgm::Room) {
        PlayRoomTrack(sound, track);
    }
    g_bgm = wanted;
}

// The menu theme only played when it was started where the game starts it:
// at the end of aTitle::init, before the area's load phase. Requested later
// from the running title area (boot state 0) it stayed silent, so the lobby
// starts its music from a hook on aTitle::init, with the same fade-then-play
// sequence init uses for its main-menu boot states.
constexpr uintptr_t ATITLE_INIT = 0x140216940;
using TitleInit = void(__fastcall*)(uint64_t, uint64_t, uint64_t, uint64_t);
TitleInit g_originalTitleInit = nullptr;
bool g_titleInitHookInstalled = false;

void SetPhase(Phase phase);

void __fastcall Hook_TitleInit(uint64_t area, uint64_t a, uint64_t b, uint64_t c)
{
    if (g_enabled && !g_releasedToMainMenu && g_training &&
        (g_phase == Phase::Training || g_phase == Phase::Returning)) {
        if (g_phase == Phase::Training) {
            // The game's own way out of the training room: its pause menu,
            // or backing out of its character select.
            HookLog("LobbyFlow: training mode left from the game's own menus\n");
            Challenger_Forget();
            g_challengerUp = false;
            TrainingBoot_PrepareNextBoot(false);
            g_titleNeedsSetup = true;
            SetPhase(Phase::Returning);
        }
        // Those ask for the main menu (boot state 1 and others), and can do
        // so in the same moment the lobby asks for the title. The lobby
        // takes over the press-start screen, as it does back from a match.
        using GetGameUi = uint64_t(__fastcall*)();
        if (const uint64_t gameUi = reinterpret_cast<GetGameUi>(_addr(SGAMEUI_GET_INSTANCE))())
            *reinterpret_cast<int32_t*>(gameUi + SGAMEUI_BOOT_STATE) = kBootStateTitle;
    }
    g_originalTitleInit(area, a, b, c);
    // A reload into the real main menu starts its own theme in init.
    if (!g_enabled || g_releasedToMainMenu) return;
    // Booting a battle also passes through the title area; no menu music then.
    if (g_phase == Phase::Launching || g_phase == Phase::InMatch) return;
    using GetInstance = void*(__fastcall*)();
    void* sound = reinterpret_cast<GetInstance>(_addr(GSOUND_GET_INSTANCE))();
    if (!sound) return;
    using FadeOut = void(__fastcall*)(void*, int32_t);
    const WantedBgm wanted = CurrentWantedBgm();
    if (wanted.bgm == Bgm::None) {
        // The host chose no music for this room.
        reinterpret_cast<FadeOut>(_addr(GSOUND_FADE_OUT_BGM))(sound, 2000);
        g_bgm = Bgm::None;
        HookLog("LobbyFlow: no music from aTitle::init (room has none)\n");
        return;
    }
    const bool inRoom = wanted.bgm == Bgm::Room;
    if (inRoom) {
        reinterpret_cast<FadeOut>(_addr(GSOUND_FADE_OUT_BGM))(sound, 2000);
        PlayRoomTrack(sound, wanted.track);
    } else if (g_bgm == Bgm::MainMenu) {
        // Coming from the real main menu: let its theme carry on if it
        // survived the reload, otherwise start it again.
        PlayMenuTheme(sound, false);
    } else {
        reinterpret_cast<FadeOut>(_addr(GSOUND_FADE_OUT_BGM))(sound, 2000);
        PlayMenuTheme(sound, true);
    }
    g_bgm = inRoom ? Bgm::Room : Bgm::MainMenu;
}

using FadeOutBgm = void(__fastcall*)(void*, int32_t);
FadeOutBgm g_originalFadeOutBgm = nullptr;

void __fastcall Hook_FadeOutBgm(void* sound, int32_t milliseconds)
{
    if (g_keepMenuTheme) return;
    g_originalFadeOutBgm(sound, milliseconds);
}

void InstallTitleInitHook()
{
    if (g_titleInitHookInstalled) return;
    g_titleInitHookInstalled = true;
    void* fade = reinterpret_cast<void*>(_addr(GSOUND_FADE_OUT_BGM));
    if (MH_CreateHook(fade, reinterpret_cast<void*>(&Hook_FadeOutBgm),
                      reinterpret_cast<void**>(&g_originalFadeOutBgm)) != MH_OK ||
        MH_EnableHook(fade) != MH_OK)
        HookLog("LobbyFlow: music fade hook failed; the menu theme may restart on switches\n");
    void* target = reinterpret_cast<void*>(_addr(ATITLE_INIT));
    MH_STATUS status = MH_CreateHook(target, reinterpret_cast<void*>(&Hook_TitleInit),
                                     reinterpret_cast<void**>(&g_originalTitleInit));
    if (status == MH_OK) status = MH_EnableHook(target);
    if (status != MH_OK)
        HookLog("LobbyFlow: aTitle::init hook failed (%d); menu music may be missing\n",
                static_cast<int>(status));
}

void StartBlack()
{
    if (g_fadeHold.load(std::memory_order_relaxed)) return;
    g_fadeInStart.store(0, std::memory_order_relaxed);
    g_fadeOutStart.store(GetTickCount64(), std::memory_order_relaxed);
    g_fadeHold.store(true, std::memory_order_release);
}

void LiftBlack()
{
    if (g_fadeHold.exchange(false, std::memory_order_acq_rel))
        g_fadeInStart.store(GetTickCount64(), std::memory_order_release);
}

// Rebuilds the title area the way the game does: aTitle::init kills every
// unit and builds the screen the boot state asks for. Killing or spawning
// menu units by hand left layouts, the status bar and duplicate menus behind.
void BeginTitleReload(uint64_t titleArea, int32_t bootState, bool keepMenuTheme)
{
    g_keepMenuTheme = keepMenuTheme;
    using GetInstance = uint64_t(__fastcall*)();
    if (const uint64_t gameUi = reinterpret_cast<GetInstance>(_addr(SGAMEUI_GET_INSTANCE))())
        *reinterpret_cast<int32_t*>(gameUi + SGAMEUI_BOOT_STATE) = bootState;
    int32_t& mode = *reinterpret_cast<int32_t*>(titleArea + ATITLE_PRESENTATION_MODE);
    if (!g_titleReloadPending) g_titleReloadSavedMode = mode;
    StartBlack();
    if (!RequestTitleArea()) {
        HookLog("LobbyFlow: sArea is unavailable; cannot reload the title area\n");
        return;
    }
    mode = kReloadMarker;
    g_titleReloadPending = true;
    g_titleReloadStart = GetTickCount64();
}

// True while `titleArea` is still the outgoing area of a queued reload.
bool TitleReloadPending(uint64_t titleArea)
{
    if (!g_titleReloadPending) return false;
    int32_t& mode = *reinterpret_cast<int32_t*>(titleArea + ATITLE_PRESENTATION_MODE);
    if (mode == kReloadMarker) {
        if (GetTickCount64() - g_titleReloadStart < kReloadTimeoutMs) return true;
        HookLog("LobbyFlow: title area reload did not happen; carrying on in place\n");
        mode = g_titleReloadSavedMode;
    }
    g_titleReloadPending = false;
    g_keepMenuTheme = false;
    return false;
}

// The lobby has no native menu under it, so nothing the main menu switched on
// may stay: the status bar and the Ctrl license card would draw over it.
void HideNativeMenuChrome()
{
    using GetInstance = void*(__fastcall*)();
    if (void* guide = reinterpret_cast<GetInstance>(_addr(SMVC3GUIDE_GET_INSTANCE))()) {
        using SetUiGuideMode = void(__fastcall*)(void*, uint64_t);
        reinterpret_cast<SetUiGuideMode>(_addr(SMVC3GUIDE_SET_UI_GUIDE_MODE))(guide, 0);
    }
    if (void* license = reinterpret_cast<GetInstance>(_addr(SLICENSE_GET_INSTANCE))()) {
        using Disarm = void(__fastcall*)(void*);
        reinterpret_cast<Disarm>(_addr(SLICENSE_DISARM_CARD))(license);
    }
}

// ---------------------------------------------------------------------------
// Main menu "Online" -> lobby
// ---------------------------------------------------------------------------
using SessionReady = bool(__fastcall*)(void*);
using MenuNavigation = uint64_t(__fastcall*)(void*, int32_t*);
SessionReady g_originalSessionReady = nullptr;
MenuNavigation g_originalMenuNavigation = nullptr;
bool g_menuHooksInstalled = false;
bool g_inMainMenuNavigation = false; // game thread only
uint64_t g_releasedTitleArea = 0;

bool TitleAreaIsRunning()
{
    return GetTickCount64() - g_releasedTitleTick.load(std::memory_order_relaxed) < 500;
}

// Any live uMenuMain counts, not only the one aTitle tracks at +0x98: the
// navigation state is shared by every menu class and must be told apart by
// class, and the title area can respawn its menu on its own.
bool IsReleasedMainMenu(void* menu)
{
    if (!g_releasedToMainMenu || !menu || !TitleAreaIsRunning()) return false;
    using GetDti = void*(__fastcall*)(void*);
    const GetDti getDti = *reinterpret_cast<GetDti*>(
        *reinterpret_cast<uint8_t**>(menu) + MTOBJECT_VT_GET_DTI);
    return getDti(menu) == reinterpret_cast<void*>(_addr(UMENUMAIN_DTI));
}

// Whether the menu's navigation state would act on a press this frame. It
// runs every frame even with the license screen open on top of the menu, and
// returns early itself; the hook must not take a decide the menu would ignore.
bool MainMenuTakesInput(void* menu)
{
    const uint8_t* base = static_cast<const uint8_t*>(menu);
    using GetInstance = void*(__fastcall*)();
    if (*reinterpret_cast<const float*>(base + MENU_TRANSITION_TIMER) > 0.0f) return false;
    if (*reinterpret_cast<const uint64_t*>(base + MENU_CHILD)) return false;
    if (void* license = reinterpret_cast<GetInstance>(_addr(SLICENSE_GET_INSTANCE))()) {
        using GetScreen = uint64_t(__fastcall*)(void*);
        if (reinterpret_cast<GetScreen>(_addr(SLICENSE_GET_SCREEN))(license)) return false;
    }
    if (void* gameUi = reinterpret_cast<GetInstance>(_addr(SGAMEUI_GET_INSTANCE))()) {
        using GetFade = float(__fastcall*)(void*);
        if (*reinterpret_cast<const float*>(base + MENU_FADE_LIMIT) <=
            reinterpret_cast<GetFade>(_addr(SGAMEUI_GET_FADE))(gameUi))
            return false;
    }
    if (void* guide = reinterpret_cast<GetInstance>(_addr(SMVC3GUIDE_GET_INSTANCE))()) {
        using Blocks = bool(__fastcall*)(void*);
        if (reinterpret_cast<Blocks>(_addr(SMVC3GUIDE_BLOCKS_MENU_INPUT))(guide)) return false;
    }
    return true;
}

__attribute__((noinline)) bool __fastcall Hook_SessionReady(void* library)
{
    if (g_releasedToMainMenu) {
        const uintptr_t caller = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
        if (g_inMainMenuNavigation || caller == _addr(MAINMENU_MOVE_READY_RETURN) ||
            caller == _addr(MAINMENU_INITIAL_SELECT_RETURN))
            return true;
    }
    return g_originalSessionReady(library);
}

void FollowActivePad();

uint64_t __fastcall Hook_MenuNavigation(void* menu, int32_t* out)
{
    // No menu takes input while the title area is being rebuilt.
    if (g_titleReloadPending) return 1;
    if (!IsReleasedMainMenu(menu)) return g_originalMenuNavigation(menu, out);
    if (g_onlineChosen) return 1;

    // Only on the top menu: under Offline, the 2P controller select assigns
    // the second pad itself, and following it would make both pads player 1.
    if (!*reinterpret_cast<const uint64_t*>(static_cast<const uint8_t*>(menu) + MENU_CHILD))
        FollowActivePad();

    // Take the decide on Online before the menu sees it: its own handler
    // would start the native network entry.
    Input input = {};
    Native_ReadInput(input, false);
    if (input.confirm && MainMenuTakesInput(menu) &&
        *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(menu) + MENU_CURSOR) ==
            MAINMENU_ITEM_ONLINE) {
        HookLog("LobbyFlow: Online chosen on the main menu\n");
        Native_PlaySfx(SFX_MENU_ENTER);
        g_onlineChosen = true;
        StartBlack();
        return 1;
    }

    g_inMainMenuNavigation = true;
    const uint64_t result = g_originalMenuNavigation(menu, out);
    g_inMainMenuNavigation = false;
    // A decide that did not come through the pad or keyboard (a mouse click)
    // has already been taken by the menu, which played its own sound.
    if (out && *out == 1 &&
        *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(menu) + MENU_CURSOR) ==
            MAINMENU_ITEM_ONLINE) {
        HookLog("LobbyFlow: Online clicked on the main menu\n");
        g_onlineChosen = true;
        StartBlack();
    }
    return result;
}

void InstallMainMenuHooks()
{
    if (g_menuHooksInstalled) return;
    g_menuHooksInstalled = true;
    void* ready = reinterpret_cast<void*>(_addr(NET_SESSION_READY_THUNK));
    void* navigation = reinterpret_cast<void*>(_addr(MENU_FLOW_NAVIGATION));
    const MH_STATUS a = MH_CreateHook(ready, reinterpret_cast<void*>(&Hook_SessionReady),
                                      reinterpret_cast<void**>(&g_originalSessionReady));
    const MH_STATUS b = MH_CreateHook(navigation, reinterpret_cast<void*>(&Hook_MenuNavigation),
                                      reinterpret_cast<void**>(&g_originalMenuNavigation));
    if (a != MH_OK || b != MH_OK || MH_EnableHook(navigation) != MH_OK ||
        MH_EnableHook(ready) != MH_OK)
        HookLog("LobbyFlow: main menu Online hooks failed (%d, %d); use the Esc menu\n",
                static_cast<int>(a), static_cast<int>(b));
}

// On the main menu the game only reads the hardware slot that player 0 is
// mapped to, and only switches from keyboard to pad when that slot reports a
// press (0x1402B42C0). The press-start screen normally maps player 0 to
// whichever pad pressed Start; the lobby skips it, so do the same here for
// whichever pad is being used.
// Not a pad that belongs to another player: one paired as player 2 for local
// versus (u2PCtrlSelect__move) stays player 2's, as it does in the game,
// whatever is pressed on it here. Otherwise the second player touching their
// pad on this menu swapped the two sides.
void FollowActivePad()
{
    const uint64_t manager = *reinterpret_cast<uint64_t*>(_addr(SMVC3MANAGER_INSTANCE_PTR));
    const uint64_t pad = *reinterpret_cast<uint64_t*>(_addr(SPAD_INSTANCE_PTR));
    if (!manager || !pad) return;
    int32_t* assign = reinterpret_cast<int32_t*>(manager + MANAGER_PAD_ASSIGN);
    for (int32_t slot = 0; slot < 4; ++slot) {
        const uint8_t* slotObject = reinterpret_cast<const uint8_t*>(pad + 0x58 + slot * 0x2E0);
        const bool active = slotObject[0x08] != 0;
        const uint32_t pressed = *reinterpret_cast<const uint32_t*>(slotObject + 0x16C);
        if (!active || !pressed || assign[0] == slot) continue;
        if (assign[1] == slot || assign[2] == slot || assign[3] == slot) continue;
        // The DirectInput side of a controller XInput has: following it would
        // hand the menu the same pad with another button layout.
        if (Pad_SlotIsXInputTwin(pad, slot)) continue;
        HookLog("LobbyFlow: player 1 menu input moved from pad slot %d to %d\n", assign[0], slot);
        assign[0] = slot;
        return;
    }
}

void ApplyPressStartState()
{
    if (const uint64_t manager = *reinterpret_cast<uint64_t*>(_addr(SMVC3MANAGER_INSTANCE_PTR))) {
        int32_t* assign = reinterpret_cast<int32_t*>(manager + MANAGER_PAD_ASSIGN);
        // Keyboard input is routed through whichever slot player 0 maps to.
        if (assign[0] < 0 || assign[0] > 3) assign[0] = 0;
        // The press-start screen leaves only player 1 with a pad
        // (uMenuTitle__setup empties the table, sMvc3Manager__resetPadIds).
        // A netplay match maps slots 0 and 1 to both players (TrainingBoot),
        // and offline the game takes "player 2 has a pad" for a second local
        // player: the 2P controller prompt is skipped (u2PCtrlSelect__setup),
        // player 2's side of the select screen and its characters are read
        // from that pad (cChrInput__processFrameInput), and training offers
        // its player 2 options.
        for (int i = 1; i < 4; ++i) assign[i] = -1;
    }
    if (const uint64_t pad = *reinterpret_cast<uint64_t*>(_addr(SPAD_INSTANCE_PTR))) {
        *reinterpret_cast<uint8_t*>(pad + SPAD_KEYBOARD_BLOCKED_1) = 0;
        *reinterpret_cast<uint8_t*>(pad + SPAD_KEYBOARD_BLOCKED_2) = 0;
    }
    using GetInstance = uint64_t(__fastcall*)();
    if (const uint64_t gameUi = reinterpret_cast<GetInstance>(_addr(SGAMEUI_GET_INSTANCE))()) {
        *reinterpret_cast<uint8_t*>(gameUi + SGAMEUI_TITLE_BYTE_1) = 0;
        *reinterpret_cast<uint8_t*>(gameUi + SGAMEUI_TITLE_BYTE_2) = 0;
    }
}

// Runs the savedata load Press Start would have run. Returns true while it is
// in progress: the lobby stays off screen so the native prompts can show and
// take input, and no match can boot on unloaded settings.
bool PumpBootSavedataLoad()
{
    if (g_saveLoad == SaveLoad::Done) return false;
    using GetInstance = void*(__fastcall*)();
    using ConfigQuery = bool(__fastcall*)(void*);
    void* config = reinterpret_cast<GetInstance>(_addr(SGAMECONFIG_GET_INSTANCE))();
    if (!config) return true;
    const auto query = [config](uintptr_t function) {
        return reinterpret_cast<ConfigQuery>(_addr(function))(config);
    };

    if (g_saveLoad == SaveLoad::NotStarted) {
        if (query(SGAMECONFIG_IS_SAVEDATA_LOADED)) {
            g_saveLoad = SaveLoad::Done;
            TrainingBoot_MarkNativeConfigLoaded();
            return false;
        }
        // uMenuTitle::setup enables storage; the lobby retires that menu
        // before it runs. sGameConfig starts enabled, so this is a backstop.
        if (!query(SGAMECONFIG_IS_STORAGE_ENABLED)) {
            using SetEnabled = void(__fastcall*)(void*, bool);
            reinterpret_cast<SetEnabled>(_addr(SGAMECONFIG_SET_STORAGE_ENABLED))(config, true);
            HookLog("LobbyFlow: enabled savedata storage before the boot load\n");
        }
        using Spawn = void(__fastcall*)(void*, int32_t);
        reinterpret_cast<Spawn>(_addr(SGAMECONFIG_SPAWN_BOOT_PREMENU))(config, 0);
        if (!query(SGAMECONFIG_PREMENU_ALIVE)) {
            HookLog("LobbyFlow: WARNING - the savedata load could not be started\n");
            g_saveLoad = SaveLoad::Done;
            return false;
        }
        g_saveLoad = SaveLoad::Running;
        HookLog("LobbyFlow: loading savedata through the title pre-menu\n");
        return true;
    }

    if (query(SGAMECONFIG_PREMENU_ALIVE)) {
        uint8_t* preMenu = *reinterpret_cast<uint8_t**>(
            static_cast<uint8_t*>(config) + SGAMECONFIG_PREMENU);
        int32_t* state = preMenu ? reinterpret_cast<int32_t*>(preMenu + PREMENU_STATE) : nullptr;
        if (state && (*state == kPreMenuNetworkNotice || *state == kPreMenuNetworkNoticeWait)) {
            if (*state == kPreMenuNetworkNoticeWait) {
                using Cancel = void(__fastcall*)(void*);
                reinterpret_cast<Cancel>(_addr(PREMENU_CANCEL_MESSAGE))(preMenu);
            }
            *state = kPreMenuTerminate;
            HookLog("LobbyFlow: skipped the native online-unavailable notice\n");
        }
        return true;
    }
    g_saveLoad = SaveLoad::Done;
    // Whatever the outcome, the game has made its decision about this save
    // (applied, recreated, or play without saving); a battle boot must not
    // read savedata.bin again behind it.
    TrainingBoot_MarkNativeConfigLoaded();
    HookLog("LobbyFlow: savedata load finished (%s)\n",
            query(SGAMECONFIG_IS_SAVEDATA_LOADED) ? "applied" : "not applied");
    return false;
}

// Saves the game's own save after a reserve unit was edited in the lobby,
// once the player is done with the team screen and no match is being set up.
// Returns true while the save is being written.
bool PumpReserveSave()
{
    if (!g_reserveSavePending && !g_reserveSaveRunning) return false;
    using GetInstance = void*(__fastcall*)();
    using ConfigQuery = bool(__fastcall*)(void*);
    void* config = reinterpret_cast<GetInstance>(_addr(SGAMECONFIG_GET_INSTANCE))();
    if (!config) return false;
    const auto query = [config](uintptr_t function) {
        return reinterpret_cast<ConfigQuery>(_addr(function))(config);
    };
    uint8_t& loaded = *(static_cast<uint8_t*>(config) + SGAMECONFIG_SAVEDATA_LOADED);

    if (g_reserveSaveRunning) {
        if (query(SGAMECONFIG_PREMENU_ALIVE)) return true;
        g_reserveSaveRunning = false;
        if (loaded) {
            HookLog("LobbyFlow: reserve units saved\n");
        } else {
            // The game marks the save as not loaded while it writes, and with
            // that mark the next title area resets every setting. A save that
            // did not finish must not leave it behind.
            loaded = 1;
            HookLog("LobbyFlow: WARNING - saving the reserve units did not finish\n");
        }
        return false;
    }

    if (g_phase != Phase::Lobby || g_mainMenuReleaseAt || !g_ui || g_ui->EditingTeam())
        return false;
    g_reserveSavePending = false;
    if (!loaded || !query(SGAMECONFIG_IS_STORAGE_ENABLED) || query(SGAMECONFIG_PREMENU_ALIVE)) {
        // Playing without a save, or the game is busy with it: the edit
        // stays in memory and goes out with the game's next save.
        HookLog("LobbyFlow: reserve units changed; no save written (loaded=%d)\n", loaded);
        return false;
    }
    using Spawn = void(__fastcall*)(void*, int32_t, char, int32_t);
    reinterpret_cast<Spawn>(_addr(SGAMECONFIG_SPAWN_SAVE_PREMENU))(config, kPreMenuSaveMode, 1, 0);
    if (!query(SGAMECONFIG_PREMENU_ALIVE)) {
        loaded = 1;
        HookLog("LobbyFlow: WARNING - the reserve unit save could not be started\n");
        return false;
    }
    g_reserveSaveRunning = true;
    HookLog("LobbyFlow: saving the edited reserve units\n");
    return true;
}

// Hands the title area back to the game with its main menu open.
void ReleaseToMainMenu(uint64_t titleArea)
{
    HookLog("LobbyFlow: leaving the lobby for the main menu\n");
    if (g_service && g_service->Room().inRoom) g_service->Leave();
    // The rebuilt title area starts the main menu theme itself; if it is
    // already playing it carries straight on.
    const bool themePlaying = g_bgm == Bgm::MainMenu;
    if (g_bgm == Bgm::Room) SetBgm(Bgm::None);
    g_bgm = Bgm::MainMenu;
    Native_Shutdown();
    InstallMainMenuHooks();
    g_releasedTitleArea = titleArea;
    g_releasedTitleTick.store(GetTickCount64(), std::memory_order_relaxed);
    g_reopenRequested.store(false, std::memory_order_relaxed);
    g_onlineChosen = false;
    g_releaseNeedsInput = true;
    g_releasedToMainMenu = true;
    // The first visit of a session lands on Online, the way back to the
    // lobby; later visits keep wherever the player left the cursor.
    static bool firstVisit = true;
    if (firstVisit) {
        firstVisit = false;
        using GetInstance = uint64_t(__fastcall*)();
        if (const uint64_t gameUi = reinterpret_cast<GetInstance>(_addr(SGAMEUI_GET_INSTANCE))())
            *reinterpret_cast<int32_t*>(gameUi + SGAMEUI_MAINMENU_CURSOR) = MAINMENU_ITEM_ONLINE;
    }
    BeginTitleReload(titleArea, kBootStateMainMenu, themePlaying);
}

// ---------------------------------------------------------------------------
// Match start
// ---------------------------------------------------------------------------
void SetPhase(Phase phase)
{
    g_phase = phase;
    g_phaseStartTick = GetTickCount64();
    // An accepted invite does not pull the room out from under a match.
    if (g_service)
        g_service->HoldRoomChange(phase == Phase::Launching || phase == Phase::InMatch ||
                                  phase == Phase::Training || phase == Phase::Returning);
}

void DropMatchConnection()
{
    // Before Netplay_Init the game-side ENet host is still ours to destroy.
    if (g_matchHost && !Netplay_IsActive()) enet_host_destroy(g_matchHost);
    g_matchHost = nullptr;
    g_matchPeer = nullptr;
    SteamRoom_DisconnectPeer();
}

// `notice` is the reason, shown to the player unless `quiet` (it is still
// logged, and a failure still gives the seat up).
void AbortMatchStart(const char* notice, bool quiet = false)
{
    HookLog("LobbyFlow: match start aborted: %s\n", notice ? notice : "(cancelled)");
    DropMatchConnection();
    if (g_service) {
        g_service->FinishMatch(false, false);
        // A failure with both players still seated would pair them again on
        // the next frame and fail the same way; the seat is given up instead.
        if (notice) g_service->Stand();
    }
    if (g_ui) {
        g_ui->SetBusy(nullptr);
        if (notice && !quiet) g_ui->ShowNotice(notice);
    }
    SetPhase(Phase::Lobby);
}

void FillBootConfig(TrainingBootConfig& config, const Team& p1, const Team& p2, int32_t stageId)
{
    config = TrainingBoot_GetDefaultConfig();
    for (int i = 0; i < 3; ++i) {
        config.p1Chars[i] = p1.chars[i];
        config.p1Colors[i] = p1.colors[i];
        config.p1Assists[i] = p1.assists[i];
        config.p2Chars[i] = p2.chars[i];
        config.p2Colors[i] = p2.colors[i];
        config.p2Assists[i] = p2.assists[i];
    }
    config.simpleMode[0] = false;
    config.simpleMode[1] = false;
    config.stageId = stageId;
    config.timerValue = 99;
}

// Delay and rollback cannot both be 0, and each setter refuses a 0 while the
// other value is still 0. Whatever the last match (or watching one) left
// behind, the non-zero one goes in first: a chosen delay of 0 used to be
// turned into 1 because the rollback window was applied after it.
void ApplyNetplaySettings(int32_t delay, int32_t rollback)
{
    if (delay > 0) {
        Controller_SetDelayFrames(delay);
        Controller_SetRollbackFrames(rollback);
    } else {
        Controller_SetRollbackFrames(rollback);
        Controller_SetDelayFrames(delay);
    }
}

// A team's members that are RANDOM ALL, as bits 0..2.
uint8_t RandomAllMask(const Team& team)
{
    uint8_t mask = 0;
    for (int i = 0; i < 3; ++i)
        if (team.chars[i] == lobby::kCharRandomAll) mask |= static_cast<uint8_t>(1u << i);
    return mask;
}

// g_rerollMask for the two teams locked in on the select screen: player 1's
// RANDOM ALL members in bits 0..2, player 2's in bits 3..5.
uint32_t SelectRerollMask(int localTeam)
{
    const uint32_t mine = charsel::LocalRandomMask(), theirs = charsel::RemoteRandomMask();
    return localTeam == 0 ? mine | (theirs << 3) : theirs | (mine << 3);
}

// The local player's input delay for the match that is starting: their own
// pick, where "Auto" is worked out from the ping measured on this connection
// (up since both players accepted the match: the figure the prompt showed).
// The other player's pick plays no part. Each side runs its own delay.
// The picks of the match last started from a room, for the per-game summary
// (LobbyFlow_GetDelayPicks). Kept apart from g_pairing, which is gone by the
// time the last game of a match is summed up.
bool g_matchPicksKnown = false;
int g_matchLocalPick = kDelayPickAuto, g_matchOpponentPick = kDelayPickAuto;

int32_t LocalMatchDelay()
{
    int32_t delay = 2, rollback = 0;
    const uint32_t rtt = SteamTransport_GetRTT();
    LaunchMenu_GetAutomaticNetplaySettings(rtt, &delay, &rollback);
    if (g_pairing.localDelayPick > kDelayPickAuto) delay = g_pairing.localDelayPick - 1;
    g_matchLocalPick = g_pairing.localDelayPick;
    g_matchOpponentPick = g_pairing.opponentDelayPick;
    g_matchPicksKnown = true;
    HookLog("LobbyFlow: delay picks local=%d opponent=%d measured ping=%u ms -> local delay %d\n",
            g_pairing.localDelayPick, g_pairing.opponentDelayPick, rtt, delay);
    return delay;
}

// Player 1 owns the match parameters: both rosters as published in the room,
// and the stage. This mirrors what the launcher's host sends before it starts
// the game. The rollback window is the same in every match.
bool SendLaunchAsHost()
{
    const uint32_t rtt = SteamTransport_GetRTT();
    const int32_t delay = LocalMatchDelay(), rollback = kNetplayRollbackFrames;
    ApplyNetplaySettings(delay, rollback);

    // Player 2 takes the rollback window from this; the delay is only told.
    DelayPacket settings = {};
    settings.type = PACKET_DELAY;
    settings.delay = delay;
    settings.rollbackFrames = rollback;
    settings.effective_frame = -1;

    // Random members are drawn here for the set that is starting. The ones
    // asked for as "random all" are drawn again before each later game.
    Team localTeam = g_pairing.localTeam, opponentTeam = g_pairing.opponentTeam;
    g_rerollMask = 0;
    for (int i = 0; i < 3; ++i) {
        if (localTeam.chars[i] == lobby::kCharRandomAll) g_rerollMask |= 1u << i;
        if (opponentTeam.chars[i] == lobby::kCharRandomAll) g_rerollMask |= 8u << i;
    }
    // From the select screen the teams arrive drawn: which members were
    // RANDOM ALL comes with each player's locked-in team.
    if (g_charSelUsed && charsel::LocalLockedIn() && charsel::RemoteLockedIn())
        g_rerollMask = SelectRerollMask(g_pairing.localSide);
    g_rerollSeed = RandomSeed();
    uint32_t randomState = RandomSeed();
    ResolveRandomMembers(localTeam, randomState);
    ResolveRandomMembers(opponentTeam, randomState);
    for (int side = 0; side < 2; ++side) {
        const Team& asked = side ? g_pairing.opponentTeam : g_pairing.localTeam;
        const Team& drawn = side ? opponentTeam : localTeam;
        if (memcmp(&asked, &drawn, sizeof(Team)) != 0)
            HookLog("LobbyFlow: P%d random members drawn: %d/%d/%d -> %d/%d/%d\n", side + 1,
                    asked.chars[0], asked.chars[1], asked.chars[2], drawn.chars[0],
                    drawn.chars[1], drawn.chars[2]);
    }

    // The set is played under the room's rules as they are now, whatever the
    // host changes them to before it ends.
    const RoomSettings& rules = g_service->Room().settings;
    g_launchFirstTo = rules.firstTo;
    g_launchRotation = rules.rotation;
    SetFormatPacket format = {};
    format.type = PACKET_SET_FORMAT;
    format.firstTo = g_launchFirstTo;
    format.rotation = static_cast<int32_t>(g_launchRotation);
    format.rerollMask = g_rerollMask;
    format.rerollSeed = g_rerollSeed;

    LaunchTrainingPacket launch = {};
    launch.type = PACKET_LAUNCH_TRAINING;
    for (int i = 0; i < 3; ++i) {
        launch.p1Chars[i] = localTeam.chars[i];
        launch.p1Colors[i] = localTeam.colors[i];
        launch.p1Assists[i] = localTeam.assists[i];
        launch.p2Chars[i] = opponentTeam.chars[i];
        launch.p2Colors[i] = opponentTeam.colors[i];
        launch.p2Assists[i] = opponentTeam.assists[i];
    }
    launch.stageId = PickMatchStage(g_pairing.localStage, g_pairing.opponentStage);
    // From the select screen the stage is the one picked on it.
    if (g_charSelUsed && charsel::StageDecided()) launch.stageId = charsel::StageId();
    HookLog("LobbyFlow: stage %d from preferences local=%d opponent=%d\n", launch.stageId,
            g_pairing.localStage, g_pairing.opponentStage);

    ENetPacket* settingsPacket =
        enet_packet_create(&settings, sizeof(settings), ENET_PACKET_FLAG_RELIABLE);
    ENetPacket* launchPacket =
        enet_packet_create(&launch, sizeof(launch), ENET_PACKET_FLAG_RELIABLE);
    ENetPacket* formatPacket =
        enet_packet_create(&format, sizeof(format), ENET_PACKET_FLAG_RELIABLE);
    if (!settingsPacket || !launchPacket || !formatPacket ||
        enet_peer_send(g_matchPeer, 0, formatPacket) != 0) {
        if (settingsPacket) enet_packet_destroy(settingsPacket);
        if (launchPacket) enet_packet_destroy(launchPacket);
        if (formatPacket) enet_packet_destroy(formatPacket);
        return false;
    }
    if (enet_peer_send(g_matchPeer, 0, settingsPacket) != 0) {
        enet_packet_destroy(settingsPacket);
        enet_packet_destroy(launchPacket);
        return false;
    }
    if (enet_peer_send(g_matchPeer, 0, launchPacket) != 0) {
        enet_packet_destroy(launchPacket);
        return false;
    }
    enet_host_flush(g_matchHost);

    // Same match options the receiving side derives from the packet.
    TrainingBoot_SetCpuMode(TRAINING_CPU_NONE);
    TrainingBoot_SetFiveBarStart(false);
    TrainingBootConfig config;
    FillBootConfig(config, localTeam, opponentTeam, launch.stageId);
    TrainingBoot_SetConfig(config);
    HookLog("LobbyFlow: sent launch as P1 ping=%u ms settings=%dD/%dR stage=%d\n", rtt, delay,
            rollback, launch.stageId);
    return true;
}

// ---------------------------------------------------------------------------
// Spectating
// ---------------------------------------------------------------------------
const Member* LocalRoomMember()
{
    if (!g_service) return nullptr;
    const RoomState& room = g_service->Room();
    for (int i = 0; i < room.memberCount; ++i)
        if (room.members[i].isLocal) return &room.members[i];
    return nullptr;
}

// Once per frame wherever the game is: the feed runs on the room's published
// state, for the two players as much as for anyone watching.
void PumpSpectate()
{
    SpectateRoom view = {};
    if (g_service && g_service->Room().inRoom) {
        const RoomState& room = g_service->Room();
        view.localId = SteamRoom_GetLocalId();
        for (int i = 0; i < room.memberCount && view.count < kSpectateRoomMembers; ++i) {
            const Member& member = room.members[i];
            SpectateRoomMember& out = view.members[view.count++];
            out.id = member.id;
            out.slot = member.side < 2 ? member.slot : -1;
            out.fighting = member.status == MemberStatus::Fighting;
            out.selecting = member.selecting;
            out.watchSlot = member.watchSlot;
            out.watchSeq = member.watchSeq;
            out.upstream = member.upstream;
        }
    }
    const uint64_t upstream = Spectate_Pump(view);
    if (g_service && Spectate_GetState() != SpectateState::Off) g_service->SetUpstream(upstream);
}

void StopSpectating()
{
    if (g_replaying) Replay_Close();
    Spectate_Stop();
    if (g_service && !g_replaying) g_service->StopWatching();
    g_replaying = false;
    TrainingBoot_SetSpectatorBoot(false);
    g_spectating = false;
    g_watchIdleTick = 0;
    g_feedLostTick = 0;
    g_watchLine[0] = '\0';
    g_watchInfo.valid = false;
}

void UpdateWatchInfo(const RoomState& room, int slot)
{
    SpectatorInfo info = {};
    info.valid = true;
    info.feedPing = -1;
    const Member* local = nullptr;
    for (int i = 0; i < room.memberCount; ++i)
        if (room.members[i].isLocal) local = &room.members[i];
    const auto put = [](SpectatorInfo::Person& person, const Member& member) {
        person.id = member.id;
        snprintf(person.name, sizeof(person.name), "%s", member.name);
        person.local = member.isLocal;
    };
    for (int i = 0; i < room.memberCount; ++i) {
        const Member& member = room.members[i];
        if (local && local->upstream && member.id == local->upstream) {
            info.feedId = member.id;
            snprintf(info.feed, sizeof(info.feed), "%s", member.name);
            info.feedPing = member.pingMs;
        }
        if (member.watchSlot == slot && info.watcherCount < SpectatorInfo::kMax)
            put(info.watchers[info.watcherCount++], member);
    }
    // Front of the line first; the room derives each place.
    for (int place = 1; place <= room.memberCount; ++place) {
        for (int i = 0; i < room.memberCount; ++i) {
            const Member& member = room.members[i];
            if (member.queueSlot == slot && member.queuePos == place &&
                info.queueCount < SpectatorInfo::kMax)
                put(info.queue[info.queueCount++], member);
        }
    }
    memcpy(&g_watchInfo, &info, sizeof(info));
}

void SelectScoreText(char* out, size_t size, int firstTo, int p1, int p2)
{
    if (firstTo == 1) out[0] = '\0';
    else if (firstTo > 0) snprintf(out, size, "FT%d    %d - %d", firstTo, p1, p2);
    else snprintf(out, size, "%d - %d", p1, p2);
}

// Who is being watched, for the overlay and the in-battle name plates.
void UpdateWatchText()
{
    const int slot = Spectate_Slot();
    if (!g_service || slot < 0) return;
    const RoomState& room = g_service->Room();
    UpdateWatchInfo(room, slot);
    const Member* players[2] = {nullptr, nullptr};
    for (int i = 0; i < room.memberCount; ++i) {
        const Member& member = room.members[i];
        if (member.slot == slot && member.side < 2) players[member.side] = &member;
    }
    if (!players[0] || !players[1]) return; // keep the last names once they have left
    for (int side = 0; side < 2; ++side) {
        snprintf(g_watchNames[side], sizeof(g_watchNames[side]), "%s", players[side]->name);
        g_watchIds[side] = players[side]->id;
    }
    char line[sizeof(g_watchLine)];
    const int firstTo = SetFirstTo(*players[0], room.settings.firstTo);
    // The set score alone: the name plates under the life bars say who is
    // playing. A first-to-1 has no score to show.
    if (g_charSelInMatch)
        SelectScoreText(line, sizeof(line), firstTo, players[0]->setWins, players[1]->setWins);
    else if (firstTo == 1)
        line[0] = '\0';
    else
        snprintf(line, sizeof(line), "%d - %d", players[0]->setWins, players[1]->setWins);
    memcpy(g_watchLine, line, sizeof(g_watchLine));
}

void BeginSpectateLaunch(const TrainingBootConfig& config, int cpuMode, bool fiveBars)
{
    TrainingBoot_PrepareNextBoot(true);
    TrainingBoot_SetSpectatorBoot(true);
    TrainingBoot_SetCpuMode(static_cast<TrainingBootCpuMode>(cpuMode));
    TrainingBoot_SetFiveBarStart(fiveBars);
    TrainingBoot_SetConfig(config);
    SetNetworkHandles(nullptr, nullptr);
    // A netplay session without a peer; every frame it simulates is final,
    // so nothing is ever predicted or rolled back.
    Netplay_InitSpectator();
    Controller_SetDelayFrames(1);
    Controller_SetRollbackFrames(0);
    FrameStepper_InitNetplay();
    g_spectating = true;
    g_feedLostTick = 0;
    g_leaveSeatOnReturn.store(false, std::memory_order_relaxed);
    ResetSet(1);
    UpdateWatchText();
    g_ui->SetBusy("Loading the match...");
    SetPhase(Phase::Launching);
    HookLog("LobbyFlow: launching setup %d's match as a spectator\n", Spectate_Slot() + 1);
}

void BeginWatchSelect();
void WatchSelectFrame();

// The REPLAYS screen opened a replay: its game is put in the log and booted
// as a watched match is.
void UpdateReplayLaunch()
{
    uint32_t gameId = 0;
    // -replay=<file>: opened here once the top menu stands idle, as if picked
    // from the REPLAYS screen.
    if (g_phase == Phase::Lobby && !g_spectating && !g_mainMenuReleaseAt && !g_entrancePending &&
        g_updateFlow == UpdateFlow::Idle && !g_updateOfferPending &&
        !(g_service && g_service->Room().inRoom) && g_ui->CanShowStartupTip())
        Replay_CommandLineOpen();
    if (g_phase != Phase::Lobby || !Replay_TakeLaunch(&gameId)) return;
    TrainingBootConfig config;
    int cpuMode = 0;
    bool fiveBars = false;
    if (!Spectate_StartLocal(gameId) || !Spectate_TakeLaunch(&config, &cpuMode, &fiveBars)) {
        HookLog("LobbyFlow: the replay could not be started\n");
        Replay_Close();
        Spectate_Stop();
        g_ui->ShowNotice("This replay could not be played.");
        return;
    }
    g_replaying = true;
    const char* names[2] = {"", ""};
    Replay_GetNames(&names[0], &names[1]);
    for (int side = 0; side < 2; ++side) {
        snprintf(g_watchNames[side], sizeof(g_watchNames[side]), "%s", names[side]);
        g_watchIds[side] = 0;
    }
    g_watchLine[0] = '\0';
    BeginSpectateLaunch(config, cpuMode, fiveBars);
}

// The room publishes who watches what (the screens set it); this follows.
void UpdateSpectateJoin(bool cancelPressed)
{
    if (g_phase != Phase::Lobby && g_phase != Phase::WatchJoining) return;
    const Member* local = LocalRoomMember();
    const RoomState& room = g_service->Room();
    int wanted = local && room.inRoom ? local->watchSlot : -1;
    if (g_phase == Phase::Lobby) {
        if (g_watchOptOutRequested.exchange(false, std::memory_order_acq_rel))
            g_service->SetWatchIntent(-1);
        // The player asked to watch a setup's matches (with or without a
        // place in its queue): each one is joined as it comes up. From the
        // moment both players are ready, not only once they fight, so the
        // links to them are up before the match is.
        const int intent = local && room.inRoom && local->slot < 0 ? g_service->WatchIntent() : -1;
        if (wanted < 0 && intent >= 0 && intent < room.settings.slotCount &&
            room.slots[intent] >= SlotState::Starting) {
            g_service->Watch(intent);
            wanted = intent;
        }
        if (wanted < 0) return;
        Spectate_Start(wanted);
        g_watchIdleTick = 0;
        g_watchLiveTick = 0;
        g_ui->SetBusy("Preparing to spectate...");
        SetPhase(Phase::WatchJoining);
        return;
    }

    const ULONGLONG now = GetTickCount64();
    const char* failure = nullptr;
    bool stop = wanted < 0 || cancelPressed; // seated by a queue, left, or changed their mind
    bool neverStarted = false;
    if (!stop) {
        const SlotState state = room.slots[wanted];
        if (state == SlotState::InProgress && !g_watchLiveTick) g_watchLiveTick = now;
        if (state >= SlotState::Starting) g_watchIdleTick = 0;
        else if (!g_watchIdleTick) g_watchIdleTick = now;
        else if (now - g_watchIdleTick > 4000) {
            // The two were ready and then were not: nothing to report.
            if (g_watchLiveTick) failure = "That match has ended.";
            else stop = neverStarted = true;
        }
        // The clock starts with the match: before that the players are
        // still loading and there is nothing to receive.
        if (!failure && g_watchLiveTick && now - g_watchLiveTick > 30000)
            failure = "Could not join the match as a spectator.";
    }
    if (stop || failure) {
        // Not this match again by itself: neither after a cancel nor in a
        // loop after a failure.
        if (!neverStarted) g_service->SetWatchIntent(-1);
        HookLog("LobbyFlow: stopped joining as a spectator (%s)\n", failure ? failure : "cancelled");
        StopSpectating();
        g_ui->SetBusy(nullptr);
        if (failure) g_ui->ShowNotice(failure);
        SetPhase(Phase::Lobby);
        return;
    }
    TrainingBootConfig config;
    int cpuMode = 0;
    bool fiveBars = false;
    if (Spectate_TakeLaunch(&config, &cpuMode, &fiveBars)) {
        BeginSpectateLaunch(config, cpuMode, fiveBars);
    } else if (Spectate_PreSelectOpen()) {
        // The two are on the character select their match starts from: watch
        // that, and boot the match from it when they do.
        BeginWatchSelect();
    }
}

// ---------------------------------------------------------------------------
// Character select (the game's own screen, native_charsel.h)
// ---------------------------------------------------------------------------
// The local player's team index in a running match.
int MatchLocalTeam() { return Netplay_IsHost() ? 0 : 1; }

void SendCharSelPacket(const CharSelPacket& packet)
{
    // Into the log spectators follow, before the first game as after it.
    if (!g_charSelInMatch) Spectate_RecSelect(g_pairing.localSide, packet);
    if (g_charSelInMatch) {
        // From a match: over its own session, and into the log its
        // spectators follow.
        CharSelExtPacket out = {};
        out.type = PACKET_EXTENSION;
        out.magic = kCharSelExtMagic;
        out.generation = FrameStepper_GetBattleGeneration();
        memcpy(out.inner, &packet, sizeof(packet));
        Netplay_SendExtensionPacket(&out, sizeof(out), true);
        Spectate_RecSelect(MatchLocalTeam(), packet);
        return;
    }
    if (!g_matchHost || !g_matchPeer) return;
    ENetPacket* out = enet_packet_create(&packet, sizeof(packet), ENET_PACKET_FLAG_RELIABLE);
    if (!out) return;
    if (enet_peer_send(g_matchPeer, 0, out) != 0) {
        enet_packet_destroy(out);
        return;
    }
    enet_host_flush(g_matchHost);
}

// From the match connection, before the launch.
void OnCharSelPacket(const CharSelPacket& packet)
{
    if (charsel::Active()) {
        charsel::OnPeerPacket(packet);
        Spectate_RecSelect(1 - g_pairing.localSide, packet);
    } else if (!g_charSelArea && !(packet.flags & CHARSEL_LEFT)) {
        // The other player went to the screen: this one follows at the next
        // lobby frame, and what they sent is drawn once it is up.
        g_charSelPeerAsked = true;
        g_charSelPeerFirst = packet;
    }
}

// The room's rule for the select screen (WACKY TEAMS, advanced settings). Both
// players read it from the room when the screen opens.
void ApplySelectRules(charsel::Config& config)
{
    if (!g_service || !g_service->Room().inRoom) return;
    const RoomSettings& rules = g_service->Room().settings;
    config.allowSpecial = config.allowDuplicates = lobby::FreePicksActive(rules);
}

// Takes this player from the room to the select screen. Both players pick
// there from nothing, whichever of them asked for it; the team in use only
// comes back if the clock runs out.
bool BeginCharSelect()
{
    const Member* local = LocalRoomMember();
    charsel::Config config = {};
    config.localTeam = g_pairing.localSide;
    // Having chosen START in the prompt no longer stands: the team is the
    // one picked on the screen.
    if (local && local->ready) g_service->SetReady(false);
    config.team = g_ui->Prefs().team;
    config.teamRandomMask = RandomAllMask(config.team);
    uint32_t randomState = RandomSeed();
    ResolveRandomMembers(config.team, randomState);
    config.seconds = kCharSelSeconds;
    config.stageSeconds = kCharSelStageSeconds;
    ApplySelectRules(config);

    // The lobby's units die with the title area; the select screen gets a
    // fresh set for the preset list, drawn in front of its own sprites.
    Native_Shutdown();
    if (!charsel::Begin(config)) {
        HookLog("LobbyFlow: the character select could not be opened; using the team screen\n");
        g_ui->SetNativeCharSelect(false);
        g_ui->SetBusy(nullptr);
        return false;
    }
    Native_SetDepthBase(kCharSelDepthBase);
    g_titleNeedsSetup = true;
    SetBgm(Bgm::None); // the screen plays its own
    g_ui->SetBusy(nullptr);
    g_ui->ClosePresetPicker();
    g_charSelArea = true;
    g_charSelUsed = true;
    g_charSelStartTick = GetTickCount64();
    g_presetHoldFrames = 0;
    // The room's spectators can follow from here: the slot shows as starting
    // and the feed opens with the screen.
    g_service->SetSelecting(true);
    Spectate_RecPreSelectBegin();
    // Brings the other player along before this side has anything to show.
    CharSelPacket hello = {};
    hello.type = PACKET_CHARSEL;
    SendCharSelPacket(hello);
    if (g_charSelPeerAsked) charsel::OnPeerPacket(g_charSelPeerFirst);
    g_charSelPeerAsked = false;
    g_charSelWanted = false;
    HookLog("LobbyFlow: character select opened as P%d\n", g_pairing.localSide + 1);
    return true;
}

// Back to the room from the select screen without a match. The pairing has
// already been given up (AbortMatchStart).
void LeaveCharSelect()
{
    g_service->SetSelecting(false);
    Spectate_RecEnd(); // no game came of it: spectators are told
    charsel::End(false);
    g_charSelArea = false;
    g_charSelUsed = false;
    g_charSelWanted = false;
    g_charSelPeerAsked = false;
    g_ui->ClosePresetPicker();
    Native_Shutdown();
    Native_SetDepthBase(0);
    using GetInstance = uint64_t(__fastcall*)();
    if (const uint64_t gameUi = reinterpret_cast<GetInstance>(_addr(SGAMEUI_GET_INSTANCE))())
        *reinterpret_cast<int32_t*>(gameUi + SGAMEUI_BOOT_STATE) = kBootStateTitle;
    if (!RequestTitleArea()) HookLog("LobbyFlow: sArea is unavailable; cannot return to title\n");
    g_titleNeedsSetup = true;
    g_charSelReturn = true;
    HookLog("LobbyFlow: left the character select for the room\n");
}

// Who is playing and the set score so far, for the replays of the games that
// follow.
void UpdateReplayInfo()
{
    const bool p1 = g_pairing.localSide == 0;
    const char* local = g_service ? g_service->LocalName() : "";
    Replay_SetMatchInfo(p1 ? local : g_pairing.opponentName, p1 ? g_pairing.opponentName : local,
                        g_setFirstTo, g_setWins[p1 ? 0 : 1], g_setWins[p1 ? 1 : 0]);
}

void BeginLaunch()
{
    // The select screen stays up, frozen, while the boot runs; the boot gets
    // the player's own control-type setting and the pad table back first.
    if (g_charSelArea) charsel::ReleaseSettings();
    // The lobby stays on screen (busy overlay) until the boot commits; see
    // LobbyFlow_OnBattleBootCommitted.
    TrainingBoot_SetSpectatorBoot(false);
    g_spectating = false;
    if (g_service) g_service->SetSelecting(false);
    Spectate_RecBegin(); // from here on this match can be watched
    TrainingBoot_PrepareNextBoot(true);
    SetNetworkHandles(g_matchHost, g_matchPeer);
    FrameStepper_InitNetplay();
    // Spectators are told of the game once the boot commits
    // (LobbyFlow_OnBattleBootCommitted).
    g_matchHost = nullptr; // owned by netplay from here on
    g_matchPeer = nullptr;
    g_leaveSeatOnReturn.store(false, std::memory_order_relaxed);
    if (g_service) {
        // Without word from player 1 (an older build), the room's as seen here.
        const RoomSettings& rules = g_service->Room().settings;
        const int firstTo = g_launchFirstTo >= 0 ? g_launchFirstTo : rules.firstTo;
        ResetSet(firstTo);
        g_service->BeginSet(firstTo, g_launchFirstTo >= 0 ? g_launchRotation : rules.rotation);
        // The room sees the team actually being played, random members
        // included; the player's own choice goes back up on return
        // (LobbyUi::ReturnToRoom).
        const TrainingBootConfig& boot = TrainingBoot_GetConfig();
        const bool p1 = g_pairing.localSide == 0;
        Team playing = {};
        for (int i = 0; i < 3; ++i) {
            playing.chars[i] = p1 ? boot.p1Chars[i] : boot.p2Chars[i];
            playing.colors[i] = p1 ? boot.p1Colors[i] : boot.p2Colors[i];
            playing.assists[i] = p1 ? boot.p1Assists[i] : boot.p2Assists[i];
        }
        g_service->SetTeam(playing);
        g_service->SetLocalStatus(MemberStatus::Fighting);
    }
    UpdateReplayInfo();
    SetPhase(Phase::Launching);
    HookLog("LobbyFlow: launching match vs %s as P%d\n", g_pairing.opponentName,
            g_pairing.localSide + 1);
    EnvironmentLog_Modules(); // an overlay may have joined the process since start-up
    Native_LogPadPaths();
    EnvironmentLog_Controllers();
}

// A team a room match can be played with: three different characters of the
// roster. The launch packet's own check is the launcher's, whose training
// matches also allow an empty slot, the same character twice and Galactus.
// A team from Character Select can have those too where the room's advanced
// settings allow them (WACKY TEAMS), but never nobody.
static bool IsRoomLaunchTeam(const int32_t chars[3])
{
    const bool fromSelect = g_charSelUsed && g_service && g_service->Room().inRoom;
    const bool special = fromSelect && lobby::FreePicksActive(g_service->Room().settings);
    const bool duplicates = special;
    bool anyone = false;
    for (int i = 0; i < 3; ++i) {
        const bool specialMember = chars[i] == 0 || chars[i] == 51;
        if (specialMember ? !special : (chars[i] < 1 || chars[i] > 50)) return false;
        if (chars[i] == 0) continue;
        anyone = true;
        for (int j = 0; j < i && !duplicates; ++j)
            if (chars[j] == chars[i]) return false;
    }
    return anyone;
}

// Services the fresh connection until the launch parameters are exchanged.
// Returns true when the match can launch.
bool PumpHandshake(bool bothReady)
{
    const ULONGLONG now = GetTickCount64();
    // The connection is up while the players are still answering the
    // pre-match prompts; the exchange is only on the clock once both are done.
    if (!bothReady) g_bothReadyTick = 0;
    else if (!g_bothReadyTick) g_bothReadyTick = now;
    if (g_bothReadyTick && now - g_bothReadyTick > kHandshakeTimeoutMs) {
        AbortMatchStart("Could not properly sync with the other player.");
        return false;
    }
    const ULONGLONG elapsed = now - g_phaseStartTick; // age of the connection

    if (g_matchIsHost) {
        // Let Steam's route settle so the automatic settings see a real ping,
        // and hold the launch until both players have finished their prompts.
        const bool pingKnown = SteamTransport_GetRTT() != 0;
        if (!bothReady || elapsed < kPingSettleMs || (!pingKnown && elapsed < kPingWaitLimitMs)) {
            ENetEvent event;
            while (enet_host_service(g_matchHost, &event, 0) > 0) {
                if (event.type == ENET_EVENT_TYPE_RECEIVE) {
                    if (event.packet->dataLength == sizeof(CharSelPacket) &&
                        *reinterpret_cast<uint32_t*>(event.packet->data) == PACKET_CHARSEL) {
                        CharSelPacket packet;
                        memcpy(&packet, event.packet->data, sizeof(packet));
                        OnCharSelPacket(packet);
                    }
                    enet_packet_destroy(event.packet);
                } else if (event.type == ENET_EVENT_TYPE_DISCONNECT) {
                    AbortMatchStart("Connection to opponent has been lost.", true);
                    return false;
                }
            }
            return false;
        }
        if (!SendLaunchAsHost()) {
            AbortMatchStart("Failed to create game session.");
            return false;
        }
        return true;
    }

    ENetEvent event;
    while (enet_host_service(g_matchHost, &event, 0) > 0) {
        if (event.type == ENET_EVENT_TYPE_DISCONNECT) {
            AbortMatchStart("Connection to opponent has been lost.", true);
            return false;
        }
        if (event.type != ENET_EVENT_TYPE_RECEIVE) continue;
        const uint32_t type = event.packet->dataLength >= sizeof(uint32_t)
            ? *reinterpret_cast<uint32_t*>(event.packet->data) : UINT32_MAX;
        bool launch = false;
        if (type == PACKET_DELAY && event.packet->dataLength == sizeof(DelayPacket)) {
            const auto& settings = *reinterpret_cast<const DelayPacket*>(event.packet->data);
            if (settings.delay >= 0 && settings.delay <= 15 && settings.rollbackFrames >= 0 &&
                settings.rollbackFrames <= 16 &&
                (settings.delay != 0 || settings.rollbackFrames != 0)) {
                const int32_t delay = LocalMatchDelay();
                ApplyNetplaySettings(delay, settings.rollbackFrames);
                HookLog("LobbyFlow: own delay %d, P1's rollback window %d (P1 plays at delay %d)\n",
                        delay, settings.rollbackFrames, settings.delay);
            }
        } else if (type == PACKET_SET_FORMAT &&
                   event.packet->dataLength == sizeof(SetFormatPacket)) {
            const auto& format = *reinterpret_cast<const SetFormatPacket*>(event.packet->data);
            if (format.firstTo >= 0 && format.firstTo <= lobby::kMaxFirstTo &&
                lobby::IsRotation(format.rotation) && format.rerollMask <= 0x3F) {
                g_launchFirstTo = format.firstTo;
                g_launchRotation = static_cast<Rotation>(format.rotation);
                g_rerollMask = format.rerollMask;
                g_rerollSeed = format.rerollSeed;
                HookLog("LobbyFlow: P1 set rules FT%d rotation %d\n", format.firstTo,
                        format.rotation);
            }
        } else if (type == PACKET_CHARSEL && event.packet->dataLength == sizeof(CharSelPacket)) {
            CharSelPacket packet;
            memcpy(&packet, event.packet->data, sizeof(packet));
            OnCharSelPacket(packet);
        } else if (type == PACKET_LAUNCH_TRAINING &&
                   event.packet->dataLength == sizeof(LaunchTrainingPacket)) {
            LaunchTrainingPacket packet;
            memcpy(&packet, event.packet->data, sizeof(packet));
            // Validates the rosters and installs the boot configuration.
            launch = IsRoomLaunchTeam(packet.p1Chars) && IsRoomLaunchTeam(packet.p2Chars) &&
                     ApplyTrainingLaunchPacket(packet);
            if (!launch)
                HookLog("LobbyFlow: the launch names a team or a stage no room match has "
                        "(P1 %d/%d/%d, P2 %d/%d/%d, stage %d)\n", packet.p1Chars[0],
                        packet.p1Chars[1], packet.p1Chars[2], packet.p2Chars[0],
                        packet.p2Chars[1], packet.p2Chars[2], packet.stageId);
            // The other player's team is the one they locked in on the select
            // screen, as this player's own is below.
            if (launch && g_charSelUsed && charsel::RemoteLockedIn()) {
                const Team theirs = charsel::RemoteTeam();
                const bool p1 = g_pairing.localSide != 0; // the other player's side
                for (int i = 0; i < 3; ++i) {
                    const int32_t character = p1 ? packet.p1Chars[i] : packet.p2Chars[i];
                    const int32_t color = p1 ? packet.p1Colors[i] : packet.p2Colors[i];
                    const int32_t assist = p1 ? packet.p1Assists[i] : packet.p2Assists[i];
                    if (character != theirs.chars[i] || color != theirs.colors[i] ||
                        assist != theirs.assists[i]) {
                        HookLog("LobbyFlow: the launch names a different team for the other "
                                "player (member %d: %d/%d/%d, they picked %d/%d/%d)\n", i,
                                character, color, assist, theirs.chars[i], theirs.colors[i],
                                theirs.assists[i]);
                        launch = false;
                    }
                }
            }
            // A team picked on the select screen is this player's own: the
            // launch must carry exactly what they locked in.
            if (launch && g_charSelUsed && charsel::LocalLockedIn()) {
                const Team mine = charsel::LocalTeam();
                const bool p1 = g_pairing.localSide == 0;
                if (charsel::StageDecided() && packet.stageId != charsel::StageId()) {
                    HookLog("LobbyFlow: the launch names stage %d, the screen showed %d\n",
                            packet.stageId, charsel::StageId());
                    launch = false;
                }
                for (int i = 0; i < 3; ++i) {
                    const int32_t character = p1 ? packet.p1Chars[i] : packet.p2Chars[i];
                    const int32_t color = p1 ? packet.p1Colors[i] : packet.p2Colors[i];
                    const int32_t assist = p1 ? packet.p1Assists[i] : packet.p2Assists[i];
                    if (character != mine.chars[i] || color != mine.colors[i] ||
                        assist != mine.assists[i]) {
                        HookLog("LobbyFlow: the launch names a different team for this player "
                                "(member %d: %d/%d/%d, picked %d/%d/%d)\n", i, character, color,
                                assist, mine.chars[i], mine.colors[i], mine.assists[i]);
                        launch = false;
                    }
                }
            }
            if (!launch) {
                enet_packet_destroy(event.packet);
                AbortMatchStart("Could not properly sync with the other player.");
                return false;
            }
        }
        enet_packet_destroy(event.packet);
        // Stop reading immediately: everything after the launch packet belongs
        // to the netplay service thread.
        if (launch) return true;
    }
    return false;
}

// Opens the match connection to the player in the opposite seat: the start
// of Phase::Connecting. The training room does this too, on the spot, so the
// other player's call is answered while this one is still on the way back.
bool OpenMatchConnection(const MatchPairing& pairing)
{
    g_pairing = pairing;
    g_matchIsHost = pairing.localSide == 0;
    g_launchSent = false;
    g_launchFirstTo = -1;
    g_rerollMask = 0;
    if (!SteamRoom_ConnectPeer(pairing.opponentId, g_matchIsHost)) return false;
    g_bothReadyTick = 0;
    HookLog("LobbyFlow: pairing found slot=%d side=%d opponent=%llu\n", pairing.slot,
            pairing.localSide, static_cast<unsigned long long>(pairing.opponentId));
    return true;
}

void UpdateMatchStart(bool cancelPressed)
{
    if (g_phase == Phase::Lobby) {
        MatchPairing pairing;
        if (!g_service->FindPairing(pairing)) return;
        if (!OpenMatchConnection(pairing)) {
            g_service->FinishMatch(false, false);
            g_service->Stand(); // do not retry every frame
            g_ui->ShowNotice("Failed to create game session.");
            return;
        }
        // No overlay: the connection is made behind the pre-match prompts so
        // they can show the ping actually measured between the two players.
        SetPhase(Phase::Connecting);
        return;
    }

    if (g_phase == Phase::Connecting) {
        MatchPairing current;
        const bool stillPaired = g_service->FindPairing(current) &&
                                 current.opponentId == g_pairing.opponentId;
        if (!stillPaired) {
            // Someone gave their seat up; the prompts already say so.
            AbortMatchStart(nullptr);
            return;
        }
        if (current.bothReady) {
            // Both got through the prompts before the connection was up.
            char busy[128];
            snprintf(busy, sizeof(busy), "Connecting to %.48s...",
                     ShownText(TextFilterKind::Name, g_pairing.opponentId,
                               g_pairing.opponentName).c_str());
            g_ui->SetBusy(busy);
        }
        if (SteamRoom_TakePeerFailed() ||
            GetTickCount64() - g_phaseStartTick > kConnectTimeoutMs) {
            AbortMatchStart("Connection to battle could not be made.");
            return;
        }
        bool isHost = false;
        if (SteamLobby_TakeNetworkHandles(&g_matchHost, &g_matchPeer, &isHost)) {
            g_matchIsHost = isHost;
            SetPhase(Phase::Handshake);
            HookLog("LobbyFlow: match connection established (%s)\n", isHost ? "P1" : "P2");
        }
        return;
    }

    if (g_phase != Phase::Handshake) return;
    MatchPairing current;
    const bool paired = g_service->FindPairing(current) &&
                        current.opponentId == g_pairing.opponentId;
    if (!paired && !g_matchIsHost) {
        // Player 1 marks itself as fighting the moment it launches, and the
        // room can show that before the launch packet has been read here:
        // the pairing then looks gone when it has in fact just started.
        // Whatever the room says, a launch that is already on the wire wins.
        if (PumpHandshake(false)) {
            BeginLaunch();
            return;
        }
        if (g_phase != Phase::Handshake) return; // the pump found the link dead
        // Still opposite us and fighting: the launch is on its way. Give it
        // a few seconds before believing the room over the connection.
        const Member* local = LocalRoomMember();
        bool launching = false;
        const RoomState& room = g_service->Room();
        for (int i = 0; local && i < room.memberCount; ++i) {
            const Member& member = room.members[i];
            launching |= member.id == g_pairing.opponentId && member.slot == local->slot &&
                         member.status == MemberStatus::Fighting;
        }
        const ULONGLONG now = GetTickCount64();
        if (!launching) g_launchWaitTick = 0;
        else if (!g_launchWaitTick) g_launchWaitTick = now;
        if (launching && now - g_launchWaitTick < 5000) return;
    }
    if (paired) g_launchWaitTick = 0;
    if (!paired) {
        g_launchWaitTick = 0;
        const Member* local = LocalRoomMember();
        HookLog("LobbyFlow: pairing with %llu is gone (local slot=%d status=%d)\n",
                static_cast<unsigned long long>(g_pairing.opponentId), local ? local->slot : -9,
                local ? static_cast<int>(local->status) : -1);
        AbortMatchStart(nullptr);
        return;
    }
    // Teams, preferred stages and delay picks are chosen in the prompts, after
    // the connection: what the room says now is what the match starts with.
    g_pairing.localTeam = current.localTeam;
    g_pairing.opponentTeam = current.opponentTeam;
    g_pairing.localStage = current.localStage;
    g_pairing.opponentStage = current.opponentStage;
    g_pairing.localDelayPick = current.localDelayPick;
    g_pairing.opponentDelayPick = current.opponentDelayPick;
    // The prompts show this in place of the room's estimate, and "Auto" is
    // worked out from it on both sides.
    if (const uint32_t rtt = SteamTransport_GetRTT())
        g_service->SetMeasuredPing(g_pairing.opponentId, static_cast<int>(rtt));
    bool bothReady = current.bothReady;
    if (g_charSelUsed) {
        // The teams are the ones locked in on the select screen, and nothing
        // starts before both are.
        if (charsel::LocalLockedIn()) g_pairing.localTeam = charsel::LocalTeam();
        if (charsel::RemoteLockedIn()) g_pairing.opponentTeam = charsel::RemoteTeam();
        // ...and the stage select and the versus sequence have played out
        // here. Player 1 launches at that point; player 2 boots when its own
        // sequence is through (CharSelFrame).
        bothReady = bothReady && charsel::LocalLockedIn() && charsel::RemoteLockedIn() &&
                    charsel::StageDecided() && charsel::EnterRequested();
    } else if (g_charSelWanted || g_charSelPeerAsked) {
        // CHARACTER SELECT, from either player, now that the connection the
        // screen is shared over is up. Without the screen the team panel
        // takes over and the prompts go on as before.
        const bool opened = BeginCharSelect();
        g_charSelWanted = false;
        g_charSelPeerAsked = false;
        if (opened) return;
    }
    if (bothReady && !g_bothReadyTick) g_ui->SetBusy("Preparing the battle...");
    // Player 2 always listens: player 1 launches as soon as it sees both
    // ready, which can be a moment before this side's view of the room agrees.
    if (PumpHandshake(bothReady)) BeginLaunch();
}

// A player's set score over a room match in its two parts: the format
// ("FT3"; empty for a set with no length) and the score ("0 - 0",
// player 1's wins first). Both empty, and false, when there is none to show
// (not playing a room match, a first-to-1, or turned off with F4 or the
// settings screen's SCORE DISPLAY).
bool ScoreParts(char* format, size_t formatSize, char* score, size_t scoreSize)
{
    format[0] = score[0] = '\0';
    if (g_phase != Phase::InMatch || g_spectating || g_setFirstTo == 1 ||
        !g_scoreDisplay.load(std::memory_order_relaxed))
        return false;
    if (g_setFirstTo > 0) snprintf(format, formatSize, "FT%d", g_setFirstTo);
    snprintf(score, scoreSize, "%d - %d", g_setWins[g_pairing.localSide == 0 ? 0 : 1],
             g_setWins[g_pairing.localSide == 0 ? 1 : 0]);
    return true;
}

SpectateSelectScore PlayerSelectScore()
{
    const int p1 = g_pairing.localSide == 0 ? 0 : 1;
    return {g_setFirstTo + 1, {g_setWins[p1], g_setWins[1 - p1]}};
}

// The lobby's own part of the select screen, drawn over it: the preset list
// (it opens on the button the game's own reserve-unit picker is taken with,
// Start; slotState246 tests trigger bit 0x8, while the cursor is on the
// roster, and picking a team there completes the local side at once), and
// who is picking the stage.
void CharSelScreenFrame(const Input& input)
{
    if (charsel::GetStatus() != charsel::Status::Selecting) return;
    Canvas* canvas = Native_BeginFrame();
    const bool offered = canvas && charsel::CanPickPreset();
    if (g_ui->PresetPickerOpen() && !offered) g_ui->ClosePresetPicker();
    if (g_ui->PresetPickerOpen()) {
        Team picked = {};
        if (g_ui->UpdatePresetPicker(input, &picked)) {
            // RANDOM ALL members of the preset: drawn here for this game,
            // and again for each later one.
            const uint8_t randomMask = RandomAllMask(picked);
            uint32_t randomState = RandomSeed();
            ResolveRandomMembers(picked, randomState);
            if (!charsel::ApplyLocalTeam(picked, randomMask))
                HookLog("LobbyFlow: the picked preset could not be put on the select screen\n");
        }
        if (!g_ui->PresetPickerOpen()) g_presetHoldFrames = 3;
    } else if (offered && input.menu && !g_presetHoldFrames) {
        g_ui->OpenPresetPicker();
    }
    if (g_presetHoldFrames > 0 && !g_ui->PresetPickerOpen()) --g_presetHoldFrames;
    charsel::SetPresetListOpen(g_ui->PresetPickerOpen() || g_presetHoldFrames > 0);
    if (g_ui->TakePrefsDirty()) SavePrefs(g_ui->Prefs());
    Native_PlaySfx(g_ui->TakeSfx());
    if (canvas) {
        // The set score, under the status bar: the screen's clock has the
        // top centre. First, so the preset list is in front of it.
        if (g_charSelInMatch && g_scoreDisplay.load(std::memory_order_relaxed)) {
            const auto score = PlayerSelectScore();
            char line[48];
            SelectScoreText(line, sizeof(line), g_setFirstTo, score.wins[0], score.wins[1]);
            if (line[0]) canvas->Text(line, 640.0f, kSelectOverlayY, 0.68f, A_MC, kWhite);
        }
        if (g_ui->PresetPickerOpen()) {
            g_ui->DrawPresetPicker(*canvas);
        } else if (const int picker = charsel::StagePicker(); picker >= 0) {
            // Who the stage select belongs to: the coin toss is not visible
            // otherwise, and only that player's pad moves it.
            const bool mine = picker == g_pairing.localSide;
            char line[160];
            snprintf(line, sizeof(line), "PLAYER %d (%.40s) IS SELECTING THE STAGE", picker + 1,
                     ShownText(TextFilterKind::Name,
                               mine ? SteamRoom_GetLocalId() : g_pairing.opponentId,
                               mine ? g_service->LocalName() : g_pairing.opponentName).c_str());
            // Over the stage page, under the screen's clock.
            canvas->Text(line, 640.0f, kStagePickerTextY, 0.74f, A_MC,
                         mine ? Color{1.0f, 0.9f, 0.2f, 1.0f} : Color{1.0f, 1.0f, 1.0f, 0.95f});
        }
        Native_EndFrame();
    }
}

// ---------------------------------------------------------------------------
// The preset list on the game's own arcade and training select screens
// ---------------------------------------------------------------------------
// Offline, from the game's main menu, the screen is the game's own and no
// session is open on it. The list is the same one, on the same button, and a
// team picked from it goes in as it does in a room match. In training the
// dummy's team can be picked from it as well, on its side of the screen.
bool g_offlineSelect = false; // the lobby's units are up on that screen

void CloseOfflineSelect()
{
    if (!g_offlineSelect) return;
    g_offlineSelect = false;
    g_presetHoldFrames = 0;
    if (g_ui) g_ui->ClosePresetPicker();
    charsel::SetOfflinePresetListOpen(false);
    // With the screen's area gone its units went with it, ours included.
    if (charsel::OfflineAreaAlive()) Native_Shutdown();
    else Native_Invalidate();
    Native_SetDepthBase(0);
    HookLog("LobbyFlow: offline character select: preset list closed\n");
}

// The screen asked for another area in its own tick (backing out): the
// area's units are still alive at this point, whatever sArea says is pending.
void OnOfflineSelectLeaving()
{
    if (!g_offlineSelect) return;
    g_offlineSelect = false;
    g_presetHoldFrames = 0;
    if (g_ui) g_ui->ClosePresetPicker();
    Native_Shutdown();
    Native_SetDepthBase(0);
    HookLog("LobbyFlow: offline character select left; preset list closed\n");
}

void OfflineCharSelFrame()
{
    // ...and from a room's GO TO TRAINING MODE.
    const bool enabled = g_ui && !g_charSelArea &&
                         (g_training ? g_phase == Phase::Training && !g_challengerUp
                                     : g_releasedToMainMenu && g_phase == Phase::Lobby);
    if (!enabled || !charsel::OfflineScreenUp()) {
        charsel::SetOfflinePresets(enabled, false, &OnOfflineSelectLeaving);
        CloseOfflineSelect();
        return;
    }
    if (!g_offlineSelect) {
        g_offlineSelect = true;
        g_presetHoldFrames = 0;
        g_ui->ClosePresetPicker();
        Native_SetDepthBase(kCharSelDepthBase);
        HookLog("LobbyFlow: offline character select: preset list offered\n");
    }
    Canvas* canvas = Native_BeginFrame();
    charsel::SetOfflinePresets(true, canvas != nullptr, &OnOfflineSelectLeaving);
    Input input = {};
    if (!EscMenuImGui_IsOpen()) Native_ReadInput(input, false);
    const int side = canvas ? charsel::OfflinePresetSide() : -1;
    if (g_ui->PresetPickerOpen() && side < 0) g_ui->ClosePresetPicker();
    if (g_ui->PresetPickerOpen()) {
        Team picked = {};
        if (g_ui->UpdatePresetPicker(input, &picked)) {
            uint32_t randomState = RandomSeed();
            ResolveRandomMembers(picked, randomState);
            if (!charsel::ApplyOfflineTeam(side, picked))
                HookLog("LobbyFlow: the picked preset could not be put on the select screen\n");
        }
        if (!g_ui->PresetPickerOpen()) g_presetHoldFrames = 3;
    } else if (side >= 0 && input.menu && !g_presetHoldFrames) {
        g_ui->OpenPresetPicker();
    }
    if (g_presetHoldFrames > 0 && !g_ui->PresetPickerOpen()) --g_presetHoldFrames;
    charsel::SetOfflinePresetListOpen(g_ui->PresetPickerOpen() || g_presetHoldFrames > 0);
    if (g_ui->TakePrefsDirty()) SavePrefs(g_ui->Prefs());
    Native_PlaySfx(g_ui->TakeSfx());
    if (canvas) {
        if (g_ui->PresetPickerOpen()) g_ui->DrawPresetPicker(*canvas);
        Native_EndFrame();
    }
}

// The spectator overlay's two lines at the level chosen: the set score, and
// under it the state of the feed. Full has both; compact
// only the feed's state, and only when it is lost or waiting (not catching
// up: that passes on its own, and often); none neither. The out-of-sync
// warning is given at every level, the picture being wrong then. `line` is
// left empty and `note` null for what is not shown; false if nothing is.
bool WatchOverlayText(char* line, size_t size, const char** note, bool* desynced)
{
    line[0] = '\0';
    *note = nullptr;
    *desynced = false;
    if (g_phase != Phase::InMatch || !g_spectating) return false;
    if (g_replaying) return false; // a replay draws its own bar (Replay_DrawOverlay)
    const int level = g_spectatorOverlay.load(std::memory_order_relaxed);
    const SpectateStatus status = Spectate_GetStatus();
    *desynced = status.desynced;
    if (level == 2) {
        SpectateSelectScore score;
        if (g_charSelInMatch && Spectate_GetSelectScore(&score) &&
            score.format <= lobby::kMaxFirstTo + 1) {
            SelectScoreText(line, size, score.format - 1, score.wins[0], score.wins[1]);
        } else {
            memcpy(line, g_watchLine, size < sizeof(g_watchLine) ? size : sizeof(g_watchLine));
            line[size - 1] = '\0';
        }
    }
    const bool trouble = status.feedLost || (status.waiting && !status.catchingUp);
    // (The character select has its own status bar where the note would be.)
    if (status.desynced || (!g_charSelArea && (level == 2 || (level == 1 && trouble))))
        *note = status.desynced ? "DESYNCED"
              : status.feedLost ? "RECONNECTING..."
              : status.catchingUp ? "CATCHING UP..."
              : status.waiting ? "WAITING FOR THE MATCH..." : "SPECTATING";
    return line[0] || *note;
}

// Both sides of a watched select screen as the feed has them, and who is
// picking the stage.
void FeedWatchedSelect()
{
    for (int team = 0; team < 2; ++team) {
        CharSelPacket side;
        uint32_t version = 0;
        if (!Spectate_GetSelect(team, &side, &version) || version == g_selectSeen[team]) continue;
        g_selectSeen[team] = version;
        side.type = PACKET_CHARSEL;
        charsel::OnTeamPacket(team, side);
    }
    if (charsel::GetStatus() != charsel::Status::Selecting) return;
    if (Canvas* canvas = Native_BeginFrame()) {
        if (const int picker = charsel::StagePicker(); picker >= 0) {
            char line[160];
            snprintf(line, sizeof(line), "PLAYER %d (%.40s) IS SELECTING THE STAGE", picker + 1,
                     ShownText(TextFilterKind::Name, g_watchIds[picker],
                               g_watchNames[picker]).c_str());
            canvas->Text(line, 640.0f, kStagePickerTextY, 0.74f, A_MC,
                         Color{1.0f, 1.0f, 1.0f, 0.95f});
        }
        // The spectator overlay, as the battle HUD draws it (hkBtScoreUpdate)
        // but under the status bar: the screen's clock has the top centre.
        char players[sizeof(g_watchLine)];
        const char* note = nullptr;
        bool desynced = false;
        if (WatchOverlayText(players, sizeof(players), &note, &desynced)) {
            if (players[0])
                canvas->Text(players, 640.0f, kSelectOverlayY, 0.68f, A_MC, kWhite);
            if (note)
                canvas->Text(note, 640.0f, kSelectOverlayY + 21.0f, 0.5f, A_MC,
                             desynced ? Color{1.0f, 0.43f, 0.35f, 1.0f}
                                      : Color{0.47f, 0.86f, 1.0f, 1.0f});
        }
        Native_EndFrame();
    }
}

// ---------------------------------------------------------------------------
// Watching the select screen a match starts from
// ---------------------------------------------------------------------------
// A spectator in the room follows the two players onto their select screen:
// the same screen in watch mode (both sides from the feed, no pad), left for
// the battle when the players launch or for the room when they back out.
void LeaveWatchSelect(const char* notice)
{
    charsel::End(false);
    g_charSelArea = false;
    g_charSelUsed = false;
    g_charSelWatchJoin = false;
    Native_Shutdown();
    Native_SetDepthBase(0);
    StopSpectating();
    using GetInstance = uint64_t(__fastcall*)();
    if (const uint64_t gameUi = reinterpret_cast<GetInstance>(_addr(SGAMEUI_GET_INSTANCE))())
        *reinterpret_cast<int32_t*>(gameUi + SGAMEUI_BOOT_STATE) = kBootStateTitle;
    if (!RequestTitleArea()) HookLog("LobbyFlow: sArea is unavailable; cannot return to title\n");
    g_titleNeedsSetup = true;
    g_charSelReturn = true;
    if (notice && notice[0]) snprintf(g_pendingNotice, sizeof(g_pendingNotice), "%s", notice);
    SetPhase(Phase::Lobby);
    HookLog("LobbyFlow: left the watched character select for the room\n");
}

void BeginWatchSelect()
{
    charsel::Config config = {};
    config.watch = true;
    config.seconds = kCharSelSeconds;
    config.stageSeconds = kCharSelStageSeconds;
    ApplySelectRules(config);
    Native_Shutdown();
    if (!charsel::Install() || !charsel::Begin(config)) {
        // The room stays up; the match is joined when its first game starts.
        return;
    }
    Native_SetDepthBase(kCharSelDepthBase);
    g_titleNeedsSetup = true;
    SetBgm(Bgm::None);
    g_ui->SetBusy(nullptr);
    g_ui->ClosePresetPicker();
    g_charSelArea = true;
    g_charSelWatchJoin = true;
    g_charSelStartTick = GetTickCount64();
    g_watchSelectIdleTick = 0;
    g_selectSeen[0] = g_selectSeen[1] = 0;
    Spectate_OnPreSelectApplied();
    UpdateWatchText();
    HookLog("LobbyFlow: watching setup %d's character select\n", Spectate_Slot() + 1);
}

void WatchSelectFrame()
{
    g_service->Pump();
    PumpSpectate();
    const ULONGLONG now = GetTickCount64();

    if (g_phase == Phase::Launching) {
        // The players launched: the first game is booted from here, where
        // this screen's own versus sequence ends (or soon after, should it
        // have fallen behind theirs).
        if (TrainingBoot_HasNetworkFailed()) {
            TrainingBoot_RestoreLocalBindings();
            FrameStepper_EndNetplaySession();
            SetNetworkHandles(nullptr, nullptr);
            TrainingBoot_PrepareNextBoot(false);
            LeaveWatchSelect("Could not join the match as a spectator.");
            return;
        }
        if (!charsel::EnterRequested() && now - g_phaseStartTick < 12000) {
            FeedWatchedSelect();
            return;
        }
        BootIntoTraining();
        if (TrainingBoot_HasBooted()) {
            charsel::End(true);
            g_charSelArea = false;
            g_charSelUsed = false;
            g_charSelWatchJoin = false;
            Native_SetDepthBase(0);
            LobbyFlow_OnBattleBootCommitted();
        }
        return;
    }

    // Seated by a queue, stopped watching, or the screen did not come up.
    const Member* local = LocalRoomMember();
    const RoomState& room = g_service->Room();
    const int slot = Spectate_Slot();
    Input input = {};
    Native_ReadInput(input, false);
    if (input.cancel) g_service->SetWatchIntent(-1); // not this match again by itself
    if (input.cancel || !local || !room.inRoom || local->watchSlot != slot || slot < 0 ||
        charsel::GetStatus() == charsel::Status::Failed ||
        charsel::GetStatus() == charsel::Status::RemoteLeft || Spectate_PreSelectEnded()) {
        LeaveWatchSelect("");
        return;
    }
    // The slot is no longer on its way to a match (someone stood up).
    if (room.slots[slot] >= SlotState::Starting) g_watchSelectIdleTick = 0;
    else if (!g_watchSelectIdleTick) g_watchSelectIdleTick = now;
    else if (now - g_watchSelectIdleTick > 4000) {
        LeaveWatchSelect("");
        return;
    }
    if (now - g_charSelStartTick >
        static_cast<ULONGLONG>(kCharSelSeconds + kCharSelStageSeconds) * 1000 + kCharSelGraceMs) {
        LeaveWatchSelect("");
        return;
    }

    TrainingBootConfig config;
    int cpuMode = 0;
    bool fiveBars = false;
    if (Spectate_TakeLaunch(&config, &cpuMode, &fiveBars)) {
        // The boot reads the control-type setting and writes the pad table.
        charsel::ReleaseSettings();
        BeginSpectateLaunch(config, cpuMode, fiveBars);
        g_ui->SetBusy(nullptr);
        return;
    }
    FeedWatchedSelect();
}

// One game tick with the select screen's area up: the room, the match
// connection and the pairing are kept going from here, since no title area
// is running to do it.
void CharSelFrame()
{
    if (g_charSelWatchJoin) {
        WatchSelectFrame();
        return;
    }
    g_service->Pump();
    // The feed for anyone watching this screen from the room.
    if (g_phase != Phase::Launching) PumpSpectate();

    if (g_phase == Phase::Launching) {
        // What the title area's hook does for a match started from the room.
        if (TrainingBoot_HasNetworkFailed()) {
            HookLog("LobbyFlow: battle boot failed from the character select; back to the room\n");
            TrainingBoot_RestoreLocalBindings();
            FrameStepper_EndNetplaySession();
            SetNetworkHandles(nullptr, nullptr);
            TrainingBoot_PrepareNextBoot(false);
            g_service->FinishMatch(false, false);
            SetPhase(Phase::Lobby);
            LeaveCharSelect();
            return;
        }
        PumpSpectate();
        // The battle is entered where the game would have entered it: when
        // the screen's versus sequence is through on this client.
        if (!charsel::EnterRequested()) {
            // (Well inside the 30 s the other side's boot waits for this one.)
            if (GetTickCount64() - g_phaseStartTick > 15000) {
                HookLog("LobbyFlow: the versus sequence did not finish; booting anyway\n");
            } else {
                return;
            }
        }
        BootIntoTraining();
        if (TrainingBoot_HasBooted()) {
            charsel::End(true);
            g_charSelArea = false;
            g_charSelUsed = false;
            Native_SetDepthBase(0);
            LobbyFlow_OnBattleBootCommitted();
        }
        return;
    }

    Input input = {};
    Native_ReadInput(input, false);
    UpdateMatchStart(false);
    if (g_phase == Phase::Launching) return; // the boot starts on the next tick
    if (g_phase != Phase::Handshake) {
        // The pairing is gone (the opponent stood up, the connection dropped).
        LeaveCharSelect();
        return;
    }

    switch (charsel::GetStatus()) {
    case charsel::Status::Failed:
        AbortMatchStart("The character select could not be opened.");
        LeaveCharSelect();
        return;
    case charsel::Status::LocalLeft: {
        // Backing out of the screen is giving the seat up, as in the prompts.
        CharSelPacket left = {};
        left.type = PACKET_CHARSEL;
        left.flags = CHARSEL_LEFT;
        SendCharSelPacket(left);
        g_service->Stand();
        AbortMatchStart(nullptr);
        LeaveCharSelect();
        return;
    }
    case charsel::Status::RemoteLeft:
        AbortMatchStart(nullptr);
        LeaveCharSelect();
        return;
    default:
        break;
    }
    if (GetTickCount64() - g_charSelStartTick >
        static_cast<ULONGLONG>(kCharSelSeconds + kCharSelStageSeconds) * 1000 + kCharSelGraceMs) {
        AbortMatchStart("Could not properly sync with the other player.");
        LeaveCharSelect();
        return;
    }

    CharSelPacket out;
    if (charsel::TakeOutbound(&out)) SendCharSelPacket(out);
    if (charsel::LocalLockedIn()) {
        const Member* local = LocalRoomMember();
        if (local && !local->ready) g_service->SetReady(true);
    }

    CharSelScreenFrame(input);
}

// ---------------------------------------------------------------------------
// Training from the room
// ---------------------------------------------------------------------------
// To the game's own training mode by way of its character select, as from
// its Offline menu: the player picks both teams there (the lobby's preset
// list is offered on it, OfflineCharSelFrame) and everything after is the
// game's. The lobby's part is the room behind it.
void BeginTraining()
{
    MatchPairing pairing;
    if (g_phase != Phase::Lobby || g_spectating || g_mainMenuReleaseAt || g_charSelWanted ||
        g_updateFlow != UpdateFlow::Idle || !g_service->Room().inRoom ||
        g_service->FindPairing(pairing))
        return; // a match is already on its way, or the room is gone
    using GetInstance = void*(__fastcall*)();
    void* battleSetting = reinterpret_cast<GetInstance>(_addr(SBATTLESETTING_GET_INSTANCE))();
    void* gameUi = reinterpret_cast<GetInstance>(_addr(SGAMEUI_GET_INSTANCE))();
    const uint64_t area = *reinterpret_cast<uint64_t*>(_addr(SAREA_INSTANCE_PTR));
    if (!battleSetting || !gameUi || !area) return;
    // The game reads one pad for player 1 offline: the one this was picked with.
    FollowActivePad();
    TrainingBoot_SetFiveBarStart(false); // a watched match may have left it on
    // The lobby's units die with the title area.
    Native_Shutdown();
    using SetInt = void(__fastcall*)(void*, int32_t);
    reinterpret_cast<SetInt>(_addr(SBATTLESETTING_SET_BATTLE_TYPE))(battleSetting,
                                                                   kBattleTypeTraining);
    reinterpret_cast<SetInt>(_addr(SGAMEUI_SET_CSS_STATE))(gameUi, 0);
    using RequestTransition = void(__fastcall*)(uint64_t, void*);
    (*reinterpret_cast<RequestTransition*>(*reinterpret_cast<uint64_t*>(area) +
                                           SAREA_VT_REQUEST_TRANSITION))(
        area, reinterpret_cast<void*>(_addr(ACHRSELECT_DTI)));
    g_titleNeedsSetup = true;
    SetBgm(Bgm::None); // the select screen plays its own
    g_ui->ClosePresetPicker();
    g_training = true;
    g_trainingTitleTick = g_trainingBeginTick = GetTickCount64();
    g_trainingDialed = false;
    g_challengerSeenTick = 0;
    g_trainingExitRequested.store(false, std::memory_order_relaxed);
    g_service->SetTraining(true);
    SetPhase(Phase::Training);
    HookLog("LobbyFlow: going to training mode from the room\n");
}

// Back to the room, from wherever the training room has got to. The title
// hook finds g_training set and shows the room as it now is.
void LeaveTraining(const char* reason)
{
    HookLog("LobbyFlow: leaving training mode (%s)\n", reason);
    Challenger_End();
    g_challengerUp = false;
    CloseOfflineSelect(); // the preset list, if this is its character select
    charsel::SetOfflinePresets(false, false, nullptr);
    TrainingBoot_PrepareNextBoot(false);
    g_titleNeedsSetup = true;
    using GetInstance = uint64_t(__fastcall*)();
    if (const uint64_t gameUi = reinterpret_cast<GetInstance>(_addr(SGAMEUI_GET_INSTANCE))())
        *reinterpret_cast<int32_t*>(gameUi + SGAMEUI_BOOT_STATE) = kBootStateTitle;
    if (!RequestTitleArea()) HookLog("LobbyFlow: sArea is unavailable; cannot return to title\n");
    SetPhase(Phase::Returning);
}

// Once per game tick in the training room. The room goes on behind it: the
// queue moves and seats the player (SteamRoomService::RunQueue), and a
// pairing is what the lobby's pre-match prompts start from.
void TrainingFrame()
{
    g_service->Pump();
    PumpSpectate();
    // The title area it was entered from is still the one running: nothing
    // is asked of the area manager until the select screen has taken over.
    if (GetTickCount64() - g_trainingTitleTick < 200) return;
    if (g_challengerUp) {
        if (Challenger_Tick()) return;
        g_challengerUp = false;
        LeaveTraining("a challenger");
        return;
    }
    // The preset list on the game's select screen, as from its main menu.
    OfflineCharSelFrame();
    if (g_trainingExitRequested.exchange(false, std::memory_order_acq_rel)) {
        LeaveTraining("Return to Lobby");
        return;
    }
    if (!g_service->Room().inRoom) {
        LeaveTraining("the room is gone");
        return;
    }
    if (g_service->RoomChangeWaiting()) {
        LeaveTraining("an invite was accepted");
        return;
    }
    using GetInstance = uint64_t(__fastcall*)();
    const uint64_t action = reinterpret_cast<GetInstance>(_addr(0x140001A90))();
    // The fight is on: sAction is in its fighting step and the characters
    // are there (the step is still the last battle's while the next loads).
    using CountCharacters = int32_t(__fastcall*)(uint64_t);
    const uint64_t characters = reinterpret_cast<GetInstance>(_addr(0x140001AA0))();
    const bool fighting = action && *reinterpret_cast<int32_t*>(action + 0xD8) == 5 &&
                          characters &&
                          reinterpret_cast<CountCharacters>(_addr(0x140058EE0))(characters) > 0 &&
                          !charsel::OfflineAreaAlive();
    // The select screen is up and nothing has been asked for in its place.
    // The banner is tried there too, as the game's own fight request shows
    // it on that screen; its layout is the battle's, and if that is not
    // loaded the player goes back without it.
    const bool selecting = charsel::OfflineScreenUp();

    MatchPairing pairing;
    const bool paired = g_service->FindPairing(pairing);
    if (g_trainingDialed && (!paired || pairing.opponentId != g_pairing.opponentId)) {
        // They gave the seat up again, or someone else has it now.
        HookLog("LobbyFlow: the challenger left the seat; staying in training mode\n");
        DropMatchConnection();
        g_trainingDialed = false;
        g_challengerSeenTick = 0;
    }
    if (!paired) {
        g_challengerSeenTick = 0;
        return;
    }
    const ULONGLONG now = GetTickCount64();
    if (!g_challengerSeenTick) {
        g_challengerSeenTick = now;
        HookLog("LobbyFlow: challenger %llu at setup %d while in training mode\n",
                static_cast<unsigned long long>(pairing.opponentId), pairing.slot + 1);
    }
    // Their game calls the moment they sit down, and gives up on a call that
    // is not answered in time: it is answered from here, not from the room.
    if (!g_trainingDialed) g_trainingDialed = OpenMatchConnection(pairing);
    if (fighting || selecting) {
        // The preset list comes off the select screen first.
        if (selecting) {
            CloseOfflineSelect();
            charsel::SetOfflinePresets(false, false, nullptr);
        }
        if (Challenger_Begin()) {
            g_challengerUp = true;
            Native_FocusGameWindow();
        } else {
            LeaveTraining("a challenger, no banner");
        }
        return;
    }
    if (now - g_challengerSeenTick > (charsel::OfflineAreaAlive() ? 1000 : kChallengerWaitMs))
        LeaveTraining("a challenger, the fight is not running");
}

// ---------------------------------------------------------------------------
// Title hold
// ---------------------------------------------------------------------------
void EnsureObjects()
{
    if (!g_service) {
        g_service.reset(new SteamRoomService());
        // Launched from a Steam invite ("+connect_lobby <id>"): go straight in.
        if (const char* invite = strstr(GetCommandLineA(), "+connect_lobby")) {
            const uint64_t lobbyId = strtoull(invite + strlen("+connect_lobby"), nullptr, 10);
            if (lobbyId) {
                // Queued, not joined here: Steam may not be up yet, and the
                // join then waits for it instead of being lost.
                HookLog("LobbyFlow: joining invited lobby %llu\n",
                        static_cast<unsigned long long>(lobbyId));
                SteamLobby_QueueJoin(lobbyId);
            }
        }
    }
    if (!g_ui) {
        g_ui.reset(new LobbyUi(*g_service, kRosterSource, LoadPrefs(), kSettingsSource,
                               kReplaySource));
        // CHARACTER SELECT in the start prompt is the game's own screen when
        // its hooks went in, the team screen otherwise.
        g_ui->SetNativeCharSelect(charsel::Install());
        // The result screen's menu in a room match (native_result.h).
        resultmenu::Install();
    }
    // Lobby test build: bring up the second player's game now that this one has
    // finished starting (no-op otherwise, and only ever once).
    LocalLobby_SpawnSecondInstance();
}

// "v0.5.1" for either "0.5.1" or a "v0.5.1" release tag.
void FormatVersion(char* out, size_t size, const char* version)
{
    snprintf(out, size, "%s%s", (version[0] == 'v' || version[0] == 'V') ? "" : "v", version);
}

void OfferUpdate()
{
    char installed[32], latest[72];
    FormatVersion(installed, sizeof(installed), UMVC3HOOK_VERSION);
    FormatVersion(latest, sizeof(latest), Updater_LatestVersion());
    g_ui->OfferUpdate(installed, latest);
    g_updateFlow = UpdateFlow::Offered;
}

// Each fresh visit to the online menu: check once per session, quietly in
// the background, then offer while one is available.
void PumpUpdate()
{
    // The lobby is drawing and the release check has an answer, so an update
    // can be offered from here: this start no longer needs the one at launch.
    const UpdateCheck known = Updater_PollOnlineCheck();
    if (known != UpdateCheck::Idle && known != UpdateCheck::Checking) Updater_StartCompleted();
    switch (g_updateFlow) {
    case UpdateFlow::Idle:
    case UpdateFlow::Offered:
        if (g_updateOfferPending && Updater_PollOnlineCheck() == UpdateCheck::Idle) {
            Updater_BeginOnlineCheck();
            g_updateFlow = UpdateFlow::Checking;
        } else if (g_updateOfferPending && Updater_PollOnlineCheck() == UpdateCheck::Available) {
            g_updateOfferPending = false;
            OfferUpdate();
        } else {
            g_updateOfferPending = false;
        }
        if (g_updateFlow == UpdateFlow::Offered && g_ui->TakeUpdateAccepted()) {
            // Out of any room first: a match must not start under the update.
            if (g_service->Room().inRoom) g_service->Leave();
            Updater_BeginDownload();
            g_updateFlow = UpdateFlow::Downloading;
        }
        break;
    case UpdateFlow::Checking: {
        const UpdateCheck check = Updater_PollOnlineCheck();
        if (check == UpdateCheck::Checking) break;
        g_updateFlow = UpdateFlow::Idle;
        // Nothing waited on the check, so the player may have moved into a
        // room by now; the offer is then kept for the next visit instead.
        if (check == UpdateCheck::Available && !g_service->Room().inRoom) OfferUpdate();
        g_updateOfferPending = false;
        break;
    }
    case UpdateFlow::Downloading: {
        if (g_ui->TakeUpdateCancelled()) {
            Updater_CancelDownload();
            g_ui->SetUpdateProgress(nullptr);
            g_ui->ShowNotice("The update was cancelled.");
            g_updateFlow = UpdateFlow::Idle;
            break;
        }
        const UpdateProgress& progress = Updater_PollDownload();
        UpdateView view = {};
        snprintf(view.stage, sizeof(view.stage), "%s", progress.stage);
        view.fraction = progress.total ? static_cast<float>(progress.downloaded) / progress.total : -1.0f;
        view.cancellable = true;
        const double mib = 1024.0 * 1024.0;
        if (progress.total)
            snprintf(view.status, sizeof(view.status), "%u%%  |  %.2f / %.2f MiB  |  %.0f KiB/s",
                     static_cast<unsigned>(progress.downloaded * 100 / progress.total),
                     progress.downloaded / mib, progress.total / mib, progress.bytesPerSecond / 1024.0);
        else if (progress.downloaded)
            snprintf(view.status, sizeof(view.status), "%.2f MiB downloaded  |  %.0f KiB/s",
                     progress.downloaded / mib, progress.bytesPerSecond / 1024.0);

        if (progress.state == UpdateProgress::Failed) {
            g_ui->SetUpdateProgress(nullptr);
            char notice[300];
            snprintf(notice, sizeof(notice), "The update could not be downloaded.\n%s", progress.error);
            g_ui->ShowNotice(notice);
            g_updateFlow = UpdateFlow::Idle;
        } else if (progress.state == UpdateProgress::Ready) {
            snprintf(view.stage, sizeof(view.stage), "Restarting the game to install the update...");
            view.status[0] = '\0';
            view.fraction = 1.0f;
            view.cancellable = false;
            g_ui->SetUpdateProgress(&view);
            // Shown for one frame first, then the swap and restart.
            g_updateFlow = UpdateFlow::Installing;
        } else {
            g_ui->SetUpdateProgress(&view);
        }
        break;
    }
    case UpdateFlow::Installing: {
        // Does not return when it works: the game restarts on the new ASI.
        char error[256];
        if (!Updater_InstallAndRestart(error, sizeof(error))) {
            g_ui->SetUpdateProgress(nullptr);
            g_ui->ShowNotice(error);
            g_updateFlow = UpdateFlow::Idle;
        }
        break;
    }
    }
}

void RunLobbyFrame(uint64_t titleArea)
{
    g_service->Pump();

    Input input = {};
    const bool wantsKey = g_ui->WantsKey();
    if (wantsKey) Hotkey_HoldOff();
    Native_ReadInput(input, g_ui->TextEntryActive(), wantsKey);
    if (g_ui->TextEntryActive()) {
        // Where the field was drawn last frame, a line below its middle
        // (UI space is 1280x720).
        float caretX = 0.0f, caretY = 0.0f;
        g_ui->TextCaret(&caretX, &caretY);
        Ime_SetCaret(caretX / 1280.0f, (caretY + 18.0f) / 720.0f);
    }
    // MAIN MENU was picked: the lobby stays up, inert, until black covers it.
    if (g_mainMenuReleaseAt) input = Input{};
    g_ui->Update(input);
    PumpUpdate();
    // Once per start, on the idle top menu and after any update offer, while
    // Timestone.ini holds no answer.
    static bool askedAutoUpload = false;
    if (!askedAutoUpload && !g_mainMenuReleaseAt && !g_entrancePending && g_phase == Phase::Lobby &&
        g_updateFlow == UpdateFlow::Idle && !g_updateOfferPending && g_ui->CanShowStartupTip()) {
        askedAutoUpload = true;
        if (!LogUpload_AutoAnswered()) g_ui->AskAutoUpload();
    }
    static bool checkedSteamInput = false;
    static ULONGLONG recheckPadAt = 0;
    if ((!checkedSteamInput || recheckPadAt) && !g_mainMenuReleaseAt && !g_entrancePending &&
        g_phase == Phase::Lobby && g_ui->CanShowStartupTip()) {
        if (recheckPadAt) {
            if (Native_HasLobbyPad()) {
                HookLog("Steam Input: lobby pad available after rescan\n");
                recheckPadAt = 0;
            } else if (GetTickCount64() >= recheckPadAt) {
                recheckPadAt = 0;
                HookLog("Steam Input: no lobby pad after rescan\n");
                g_ui->ShowNotice("Steam sees a controller, but Marvel hasn't detected it.\n"
                                 "If Steam Input is enabled, try disabling it and restart.\n"
                                 "Steam Library > Marvel 3 > Properties > Controller\n"
                                 "Keep Steam Input enabled if your controller needs it.");
            }
        } else {
            checkedSteamInput = true;
            const auto check = SteamLobby_CheckSteamInput();
            if (check != SteamPadCheck::None && !Native_HasLobbyPad()) {
                XInputDiscovery_RequestRescan();
                recheckPadAt = GetTickCount64() + 2500;
            } else if (check == SteamPadCheck::Emulated) {
                g_ui->ShowNotice("Steam Input is on. It can cause input lag and dropped inputs.\n"
                                 "Please disable it, and restart.\n"
                                 "Right-click Marvel 3 in Steam > Properties > Controller > Disable Steam Input.\n");
            }
        }
    }
    if (g_ui->TakePrefsDirty()) SavePrefs(g_ui->Prefs());
    const uint32_t sfx = g_ui->TakeSfx();
    if (sfx & SFX_MATCH_FOUND) Native_FocusGameWindow();
    Native_PlaySfx(sfx);

    if (g_ui->TakeMainMenuRequested() && !g_mainMenuReleaseAt) {
        StartBlack();
        g_mainMenuReleaseAt = GetTickCount64() + kOnlineFadeOutMs;
    }
    // The title area is not rebuilt, and no match set up, over a save that
    // is still being written.
    const bool saving = PumpReserveSave();
    if (g_mainMenuReleaseAt && GetTickCount64() >= g_mainMenuReleaseAt && !saving) {
        g_mainMenuReleaseAt = 0;
        ReleaseToMainMenu(titleArea);
        return;
    }

    // GO TO TRAINING MODE: like a match, not booted over a save being written.
    g_trainingWanted |= g_ui->TakeTrainingRequested();
    if (g_trainingWanted && !saving) {
        g_trainingWanted = false;
        BeginTraining();
        // The select screen's area was just asked for: nothing more of the
        // lobby is drawn in this one.
        if (g_phase == Phase::Training) return;
    }

    if (g_ui->TakeCharSelectRequested()) {
        // Opened once the match connection is up (UpdateMatchStart); the
        // prompt holds still under this until then.
        g_charSelWanted = true;
        g_ui->SetBusy("Opening character select...");
    }
    PumpSpectate();
    UpdateSpectateJoin(input.cancel);
    UpdateReplayLaunch();
    UpdateMatchStart(input.cancel);
    // The select screen's area was just asked for: nothing more of the lobby
    // is drawn in this one.
    if (g_charSelArea) return;
    if (g_charSelWanted && g_phase == Phase::Lobby) {
        // The pairing went away before the screen could open.
        g_charSelWanted = false;
        g_ui->SetBusy(nullptr);
    }

    if (Canvas* canvas = Native_BeginFrame()) {
        if (g_entrancePending) {
            // First frame the lobby can be seen on this visit: play the
            // screen's slide-in now, after most of any fade from black.
            g_entrancePending = false;
            // The reserve units may have been edited on the license screen
            // since the last visit: read them again, and bring a team that
            // is one of them up to date.
            g_presetsLoaded = false;
            g_ui->RefreshPreset();
            g_ui->PlayEntrance(g_fadeHold.load(std::memory_order_relaxed) ? kEntranceFadeDelay : 0);
        }
        g_ui->Draw(*canvas);
        Native_EndFrame();
        g_nativeWaitFrames.store(0, std::memory_order_relaxed);
        // The game's own music: the main menu theme on the lobby's menus,
        // the native lobby track once inside a room. Started only once the
        // lobby is on screen, well after the title area's sound has loaded.
        if (g_phase != Phase::Launching) {
            const WantedBgm wanted = CurrentWantedBgm();
            SetBgm(wanted.bgm, wanted.track);
        }
        if (g_menuThemeKickFrames && --g_menuThemeKickFrames == 0 && g_bgm == Bgm::MainMenu) {
            using GetInstance = void*(__fastcall*)();
            if (void* sound = reinterpret_cast<GetInstance>(_addr(GSOUND_GET_INSTANCE))())
                ReleaseMenuThemeLayers(sound);
        }
        // The lobby is on screen: lift the black left by the transition into
        // it (not the one that is covering it on the way out).
        if (!g_mainMenuReleaseAt) LiftBlack();
    } else {
        const uint32_t waited = g_nativeWaitFrames.fetch_add(1, std::memory_order_relaxed) + 1;
        if (waited == kNativeFailedFrames)
            HookLog("LobbyFlow: native lobby UI did not start within %u frames\n", waited);
    }
}

} // namespace

// ---------------------------------------------------------------------------
// Public interface
// ---------------------------------------------------------------------------
void LobbyFlow_Enable()
{
    g_enabled = true;
    HookLog("LobbyFlow: in-game lobby enabled\n");
}

bool LobbyFlow_IsEnabled()
{
    return g_enabled;
}

bool LobbyFlow_IsLobbyVisible()
{
    // If the native UI never came up, stop claiming the screen so the plugin's
    // own pause menu (and its Exit Game button) is reachable again.
    if (g_nativeWaitFrames.load(std::memory_order_relaxed) >= kNativeFailedFrames) return false;
    return g_enabled && !g_releasedToMainMenu && !g_charSelArea &&
           (g_phase == Phase::Lobby || g_phase == Phase::WatchJoining ||
            g_phase == Phase::Connecting || g_phase == Phase::Handshake);
}

bool LobbyFlow_GetScoreText(char* format, size_t formatSize, char* score, size_t scoreSize)
{
    if (!g_enabled || g_charSelArea) {
        format[0] = score[0] = '\0';
        return false;
    }
    return ScoreParts(format, formatSize, score, scoreSize);
}

bool LobbyFlow_GetSpectatorOverlayText(char* line, size_t size, const char** note, bool* desynced)
{
    return g_enabled && !g_charSelArea && WatchOverlayText(line, size, note, desynced);
}

// Under the spectator overlay's "CATCHING UP..." (and shown when that is): a
// bar of how far the picture here is into the game, with that time (m:ss, as
// the replay bar has it) to its left and to its right the game's length so far, which is where the
// players are. Drawn here because the battle HUD has text widgets only.
static void DrawCatchUpBar()
{
    char players[sizeof(g_watchLine)];
    const char* note = nullptr;
    bool desynced = false;
    if (g_charSelArea || !WatchOverlayText(players, sizeof(players), &note, &desynced) || !note)
        return;
    const SpectateStatus status = Spectate_GetStatus();
    if (!status.catchingUp || status.desynced || status.feedLost || status.frames <= 0) return;

    const ImGuiIO& io = ImGui::GetIO();
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    ImFont* font = ImGui::GetFont();
    const float unit = io.DisplaySize.y / 720.0f; // sizes are for a 720-line picture
    const float centre = io.DisplaySize.x * 0.5f, y = 62.0f * unit;
    const float left = centre - 90.0f * unit, right = centre + 90.0f * unit;
    const float thick = 4.0f * unit, size = 13.0f * unit;
    const ImU32 cyan = IM_COL32(120, 220, 255, 255), white = IM_COL32(255, 255, 255, 235);
    const int32_t frame = status.frame < 0 ? 0 : status.frame > status.frames ? status.frames
                                                                              : status.frame;
    const float here = left + (right - left) * (frame / static_cast<float>(status.frames));
    draw->AddRectFilled(ImVec2(left - unit, y - thick * 0.5f - unit),
                        ImVec2(right + unit, y + thick * 0.5f + unit), IM_COL32(0, 0, 0, 160),
                        thick * 0.5f + unit);
    draw->AddRectFilled(ImVec2(left, y - thick * 0.5f), ImVec2(right, y + thick * 0.5f),
                        IM_COL32(255, 255, 255, 70), thick * 0.5f);
    draw->AddRectFilled(ImVec2(left, y - thick * 0.5f), ImVec2(here, y + thick * 0.5f), cyan,
                        thick * 0.5f);
    const auto seconds = [&](int32_t frames, float x, bool rightAligned) {
        char text[16];
        snprintf(text, sizeof(text), "%d:%02d", frames / 3600, frames / 60 % 60);
        const ImVec2 extent = font->CalcTextSizeA(size, 3.4e38f, 0.0f, text);
        const ImVec2 at(rightAligned ? x - extent.x : x, y - extent.y * 0.5f);
        draw->AddText(font, size, ImVec2(at.x + unit, at.y + unit), IM_COL32(0, 0, 0, 200), text);
        draw->AddText(font, size, at, white, text);
    };
    seconds(frame, left - 8.0f * unit, true);
    seconds(status.frames, right + 8.0f * unit, false);
}

void LobbyFlow_DrawOverlay()
{
    if (!g_enabled) return;

    const ULONGLONG now = GetTickCount64();
    float black = 0.0f;
    if (g_fadeHold.load(std::memory_order_acquire)) {
        const ULONGLONG elapsed = now - g_fadeOutStart.load(std::memory_order_relaxed);
        black = elapsed >= kOnlineFadeOutMs ? 1.0f
                                            : static_cast<float>(elapsed) / kOnlineFadeOutMs;
        if (elapsed > kOnlineFadeLimitMs) g_fadeHold.store(false, std::memory_order_release);
    } else if (const ULONGLONG fadeIn = g_fadeInStart.load(std::memory_order_acquire)) {
        const ULONGLONG elapsed = now - fadeIn;
        if (elapsed >= kOnlineFadeInMs)
            g_fadeInStart.store(0, std::memory_order_relaxed);
        else
            black = 1.0f - static_cast<float>(elapsed) / kOnlineFadeInMs;
    }
    if (black > 0.0f)
        ImGui::GetBackgroundDrawList()->AddRectFilled(
            ImVec2(0.0f, 0.0f), ImGui::GetIO().DisplaySize,
            IM_COL32(0, 0, 0, static_cast<int>(black * 255.0f + 0.5f)));

    // (A spectator's overlay is not drawn here: the battle HUD and the
    // watched select screen draw it in the game's own font.)
    // (Nor a player's set score: LobbyFlow_GetScoreText.)
    DrawCatchUpBar();

    const uint32_t waited = g_nativeWaitFrames.load(std::memory_order_relaxed);
    if (waited < kNativeSlowFrames) return;
    const bool failed = waited >= kNativeFailedFrames;
    const ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::Begin("##LobbyStartup", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize |
                 ImGuiWindowFlags_NoInputs);
    if (failed) {
        ImGui::TextUnformatted("The in-game lobby could not start.");
        ImGui::TextUnformatted("Details are in Timestone.log.");
        ImGui::TextUnformatted("Launch with -launcher to use the launcher.");
    } else {
        ImGui::TextUnformatted("Starting lobby...");
    }
    ImGui::End();
}

// Each player's delay pick for the match last started from a room, as text:
// "auto" (worked out from the ping on that player's side) or the delay.
bool LobbyFlow_GetDelayPicks(char* local, size_t localSize, char* opponent, size_t opponentSize)
{
    if (!g_enabled || !g_matchPicksKnown) return false;
    const auto write = [](char* out, size_t size, int pick) {
        if (pick > kDelayPickAuto) snprintf(out, size, "%d", pick - 1);
        else snprintf(out, size, pick == kDelayPickAuto ? "auto" : "none");
    };
    write(local, localSize, g_matchLocalPick);
    write(opponent, opponentSize, g_matchOpponentPick);
    return true;
}

bool LobbyFlow_InRoomMatch()
{
    return g_enabled && (g_phase == Phase::Launching || g_phase == Phase::InMatch);
}

bool LobbyFlow_InTraining()
{
    return g_enabled && g_phase == Phase::Training;
}

bool LobbyFlow_GetTrainingStatus(char* text, size_t size)
{
    if (!text || !size) return false;
    text[0] = '\0';
    if (!g_enabled || g_phase != Phase::Training || g_challengerUp || !g_service) return false;
    const Member* local = LocalRoomMember();
    if (!local) return false;
    if (local->queueSlot >= 0 && local->queuePos >= 1) {
        int waiting = 0;
        const RoomState& room = g_service->Room();
        for (int i = 0; i < room.memberCount; ++i)
            waiting += room.members[i].queueSlot == local->queueSlot;
        snprintf(text, size, "QUEUE POSITION %d / %d", local->queuePos, waiting);
    } else if (local->slot >= 0) {
        // Seated: left empty, for the game's own fight request message.
    } else {
        snprintf(text, size, "NOT IN A QUEUE");
    }
    return true;
}

void LobbyFlow_RequestLeaveTraining()
{
    g_trainingExitRequested.store(true, std::memory_order_release);
}

bool LobbyFlow_RoomAllowsHotkeys()
{
    // Not once the set is decided: the players are on their way back to the
    // lobby, and a restart then would start a game the set does not have.
    return g_enabled && g_service && g_service->Room().inRoom &&
           lobby::HotkeysActive(g_service->Room().settings) && !g_setOver;
}

void LobbyFlow_EnterTitleFromLogo()
{
    if (g_titleRequested) return;
    InstallTitleInitHook();
    if (RequestTitleArea()) {
        g_titleRequested = true;
        HookLog("LobbyFlow: requested the title area from the logo sequence\n");
    }
}

bool LobbyFlow_TitleTick(uint64_t titleArea)
{
    EnsureFramePacing();
    // On its way out to the character select: the game tick has the lobby.
    if (g_charSelArea) return false;
    if (g_phase == Phase::Training) {
        // Likewise on its way to the training mode's select screen.
        g_trainingTitleTick = GetTickCount64();
        if (g_trainingTitleTick - g_trainingBeginTick < 5000) return false;
        // The select screen never came: the room is put back up in this
        // title area (below, as when coming back from training).
        HookLog("LobbyFlow: the training select screen did not open; back to the room\n");
        SetPhase(Phase::Returning);
    }
    if (g_phase == Phase::Launching) {
        if (TrainingBoot_HasNetworkFailed()) {
            // The opponent vanished between the handshake and the battle boot.
            HookLog("LobbyFlow: battle boot failed; staying in the lobby\n");
            TrainingBoot_RestoreLocalBindings();
            FrameStepper_EndNetplaySession();
            SetNetworkHandles(nullptr, nullptr);
            TrainingBoot_PrepareNextBoot(false);
            if (g_spectating) StopSpectating();
            else g_service->FinishMatch(false, false);
            g_ui->SetBusy(nullptr);
            SetPhase(Phase::Lobby);
            return false;
        }
        PumpSpectate();
        // Keep the room on screen under the busy overlay while the boot waits
        // for the native config load and the initial settings exchange.
        g_service->Pump();
        g_ui->Update(Input{});
        if (Canvas* canvas = Native_BeginFrame()) {
            g_ui->Draw(*canvas);
            Native_EndFrame();
        }
        return true; // keep driving BootIntoTraining until it commits
    }

    // Reopening from the main menu: wait for the rebuilt title area.
    if (TitleReloadPending(titleArea)) return false;

    if (g_titleNeedsSetup) {
        // Everything from a previous visit died with the area change.
        g_titleNeedsSetup = false;
        g_entrancePending = true;
        // Back from a netplay match: P2 gets the player's own bindings again.
        TrainingBoot_RestoreLocalBindings();
        Native_Invalidate();
        RetireNativeTitleUnits(titleArea);
        ApplyPressStartState();
        EnsureObjects();
        if (g_training) {
            // Back from the training room: the seat or the place in line was
            // kept all along, and a challenger's prompts start by themselves.
            g_training = false;
            g_service->SetTraining(false);
            if (g_service->Room().inRoom) {
                g_ui->ReturnToRoom();
                g_entrancePending = false;
            }
            // With a challenger the match connection is already being made
            // (TrainingFrame); the connecting phase sees to it from here,
            // and to a challenger who has left in the meantime.
            SetPhase(g_trainingDialed ? Phase::Connecting : Phase::Lobby);
            g_trainingDialed = false;
        } else if ((g_phase == Phase::Returning || g_phase == Phase::InMatch) && g_spectating) {
            // Back from watching: nothing of the match was ours.
            const bool replay = g_replaying;
            StopSpectating();
            ResetSet(1);
            if (replay) g_ui->ReturnToReplays();
            else g_ui->ReturnToRoom();
            g_entrancePending = false;
            SetPhase(Phase::Lobby);
        } else if (g_phase == Phase::Returning || g_phase == Phase::InMatch) {
            // Only a set played to its end goes on the room record.
            g_service->FinishMatch(g_setOver, g_setWins[0] > g_setWins[1]);
            if (g_leaveSeatOnReturn.exchange(false, std::memory_order_acq_rel)) {
                // Walking out of a match is walking away from the slot: no
                // seat, and no place in its queue either.
                g_service->Stand();
                g_service->LeaveQueue();
                g_service->SetWatchIntent(-1); // nor watching it
                HookLog("LobbyFlow: left the match by choice; seat given up\n");
            }
            ResetSet(1);
            g_ui->ReturnToRoom();
            g_entrancePending = false; // back from a match: the room is simply there
            SetPhase(Phase::Lobby);
        }
        if (g_charSelReturn) {
            // Back from the character select without a match: the room is
            // simply there again.
            g_charSelReturn = false;
            g_ui->ReturnToRoom();
            g_entrancePending = false;
        }
        if (g_pendingNotice[0]) {
            g_ui->ShowNotice(g_pendingNotice);
            g_pendingNotice[0] = '\0';
        }
        // A fresh visit, not back from a match: check for (or re-offer) an update.
        if (g_entrancePending) g_updateOfferPending = true;
        HookLog("LobbyFlow: title area ready for the lobby (area=%llx)\n",
                static_cast<unsigned long long>(titleArea));
        EnvironmentLog_Memory("lobby");
    }
    // The area can respawn its menu units on a later frame of the same visit.
    RetireNativeTitleUnits(titleArea);
    HideNativeMenuChrome();

    if (PumpBootSavedataLoad()) return false;

    // The lobby is about to run: startup is over (dllmain.cpp).
    HookLog_MarkGameLoaded();
    RunLobbyFrame(titleArea);
    return g_phase == Phase::Launching;
}

bool LobbyFlow_ShouldSkipSystemCue(uint32_t cue)
{
    return g_keepMenuTheme && (cue == kCueMenuThemeA || cue == kCueMenuThemeB);
}

bool LobbyFlow_IsReleasedToMainMenu()
{
    return g_enabled && g_releasedToMainMenu;
}

bool LobbyFlow_CanReopen()
{
    return LobbyFlow_IsReleasedToMainMenu() && TitleAreaIsRunning();
}

void LobbyFlow_RequestReopen()
{
    g_reopenRequested.store(true, std::memory_order_release);
}

bool LobbyFlow_ReleasedTitleTick(uint64_t titleArea)
{
    EnsureFramePacing();
    g_releasedTitleArea = titleArea;
    g_releasedTitleTick.store(GetTickCount64(), std::memory_order_relaxed);
    // Leaving the lobby: the outgoing area idles until the rebuilt one runs.
    if (TitleReloadPending(titleArea)) return true;
    if (g_releaseNeedsInput) {
        // First frame of the rebuilt area, with the main menu in place.
        g_releaseNeedsInput = false;
        ApplyPressStartState();
        LiftBlack();
        HookLog("LobbyFlow: main menu ready (area=%llx)\n",
                static_cast<unsigned long long>(titleArea));
    }

    // An invite accepted on the main menu opens the lobby as Online does.
    // Once per invite: one that cannot be joined (Steam is down) must not
    // send the player back to the lobby every time they leave it.
    static uint64_t openedFor = 0;
    const uint64_t invited = SteamLobby_QueuedJoin();
    if (invited && invited != openedFor && !g_onlineChosen) {
        HookLog("LobbyFlow: invite accepted on the main menu; opening the lobby\n");
        openedFor = invited;
        g_onlineChosen = true;
        StartBlack();
    }

    // "Online" on the main menu: switch once the fade has covered the screen.
    if (g_onlineChosen &&
        GetTickCount64() - g_fadeOutStart.load(std::memory_order_relaxed) >= kOnlineFadeOutMs)
        g_reopenRequested.store(true, std::memory_order_release);
    if (!g_reopenRequested.exchange(false, std::memory_order_acq_rel)) return false;

    HookLog("LobbyFlow: reopening the lobby from the main menu\n");
    g_onlineChosen = false;
    g_releasedToMainMenu = false;
    g_titleNeedsSetup = true;
    SetPhase(Phase::Lobby);
    BeginTitleReload(titleArea, kBootStateTitle, g_bgm == Bgm::MainMenu);
    return true;
}

void LobbyFlow_OnBattleBootCommitted()
{
    if (!g_enabled) return;
    Native_Shutdown();
    g_titleNeedsSetup = true;
    if (g_ui) g_ui->SetBusy(nullptr);
    SetBgm(Bgm::None); // the battle brings its own music
    // A match's first game: spectators start loading it now, with us. Not
    // before, because only the boot has what the players exchange on the way
    // in (each one's voices, auto jump and control type); announced at the
    // launch, the game went out with whatever the last boot had left there.
    if (g_phase == Phase::Launching && !g_spectating)
        Spectate_RecGameAnnounce(FrameStepper_GetBattleGeneration());
    if (g_phase == Phase::Launching) SetPhase(Phase::InMatch);
    HookLog("LobbyFlow: battle boot committed; lobby units released\n");
}

const char* SetResultText()
{
    static char text[96];
    const bool won = g_setWins[0] > g_setWins[1];
    if (g_setFirstTo <= 1)
        snprintf(text, sizeof(text), won ? "You won the match." : "You lost the match.");
    else
        snprintf(text, sizeof(text), "You %s the set %d - %d.", won ? "won" : "lost", g_setWins[0],
                 g_setWins[1]);
    return text;
}

// Once per game tick while a room match runs: count a finished game, and end
// the set when it is decided.
void UpdateSet()
{
    if (g_resultSeen) {
        g_resultSeen = false;
        g_resultGoneTicks = 0;
        if (!g_gameCounted && ++g_resultTicks >= kResultCountTicks) {
            // Held long enough that no rollback can still undo the finish.
            g_gameCounted = true;
            const int32_t winTeam = g_resultWinTeam;
            if (winTeam == 0 || winTeam == 1) {
                ++g_setWins[winTeam == g_pairing.localSide ? 0 : 1];
                if (g_service) g_service->ReportSetScore(g_setWins[0]);
            }
            g_setOver = g_setFirstTo > 0 &&
                        (g_setWins[0] >= g_setFirstTo || g_setWins[1] >= g_setFirstTo);
            UpdateReplayInfo(); // the next game's replay starts from this score
            HookLog("LobbyFlow: game finished winTeam=%d (local side %d) set %d-%d of FT%d%s\n",
                    winTeam, g_pairing.localSide, g_setWins[0], g_setWins[1], g_setFirstTo,
                    g_setOver ? " (set over)" : "");
        }
    } else if (++g_resultGoneTicks >= kResultGoneTicks) {
        // A skipped frame or two must not re-arm the count: only a result
        // phase that has really gone (the rematch is under way) does.
        g_resultTicks = 0;
        g_gameCounted = false;
    }
    if (g_setOver && ++g_setOverTicks == kSetEndDelayTicks)
        LobbyFlow_RequestReturnToLobby(SetResultText());
}

// The local team's life, for the room's match slot. Read straight from the
// characters (life ratio of cChrStatus at uCharacter+0x1530), rounded to a
// few steps so a match does not publish hundreds of member-data updates.
constexpr uintptr_t PTR_SCHARACTER_INSTANCE = 0x140D44A70;
constexpr uintptr_t CCHRSTATUS_GET_LIFE_RATIO = 0x1400315C0; // (cChrStatus*) -> float
constexpr uint32_t kHealthSampleTicks = 180; // every 3 seconds
constexpr int kHealthStep = 4; // percent

void SampleTeamHealth()
{
    static uint32_t tick = 0;
    if (++tick % kHealthSampleTicks != 0 || !g_service) return;
    const uint64_t characters = *reinterpret_cast<uint64_t*>(_addr(PTR_SCHARACTER_INSTANCE));
    if (!characters) return;
    uint8_t percent[3] = {lobby::kHealthUnknown, lobby::kHealthUnknown, lobby::kHealthUnknown};
    using GetLifeRatio = float(__fastcall*)(uint64_t);
    const GetLifeRatio getRatio = reinterpret_cast<GetLifeRatio>(_addr(CCHRSTATUS_GET_LIFE_RATIO));
    // Team list as the plugin's checksum walks it: sCharacter+0x40 / +0x300,
    // nodes linked at +0x10 with the character at +0x08.
    uint64_t node = characters + (g_pairing.localSide == 0 ? 0x40 : 0x300) + 0x08;
    for (int guard = 0; node && guard < 16; ++guard) {
        const uint64_t character = *reinterpret_cast<uint64_t*>(node + 0x08);
        node = *reinterpret_cast<uint64_t*>(node + 0x10);
        if (!character) continue;
        // Helpers (Frank's zombies and the like) hang off a parent character.
        if (*reinterpret_cast<uint64_t*>(character + 0x6698)) continue;
        const int32_t member = *reinterpret_cast<int32_t*>(character + 0x2DAC); // mDefMemberId
        if (member < 0 || member > 2) continue;
        float ratio = getRatio(character + 0x1530);
        if (!(ratio > 0.0f)) ratio = 0.0f;
        if (ratio > 1.0f) ratio = 1.0f;
        int value = static_cast<int>(ratio * 100.0f + 0.5f);
        // Round up to the step, so only a dead character reads as zero.
        value = value <= 0 ? 0 : ((value + kHealthStep - 1) / kHealthStep) * kHealthStep;
        percent[member] = static_cast<uint8_t>(value > 100 ? 100 : value);
    }
    g_service->ReportHealth(percent);
}

void LobbyFlow_OnResultPhase(int32_t winTeam)
{
    if (!g_enabled || g_phase != Phase::InMatch) return;
    g_resultSeen = true;
    g_resultWinTeam = winTeam;
}

bool LobbyFlow_AllowResultRestart()
{
    if (!g_enabled || g_phase != Phase::InMatch) return true;
    return g_gameCounted && !g_setOver;
}

// A restart the other player sent during a room match. Nothing restarts one
// but the two choices on the result screen (UpdateResultMenu): player 1 asks,
// so only player 2 is ever told; and a rematch only after choosing it too.
// CHARACTER SELECT is either player's to choose alone.
bool LobbyFlow_AcceptsResultRestart(bool characterSelect)
{
    if (!g_enabled || g_phase != Phase::InMatch || g_spectating) return false;
    if (Netplay_IsHost() || !g_gameCounted || g_setOver) return false;
    return characterSelect || resultmenu::LocalChoice() == resultmenu::kRematch;
}

// A game of a room set is restarting with `config`: the members a player left
// to chance for every game are drawn again. Both players make the same draw
// for themselves, from the seed player 1 sent with the set's rules and the
// number of the game that is ending, so nothing has to be agreed in between.
void LobbyFlow_RerollRandomMembers(TrainingBootConfig& config)
{
    if (!g_enabled || g_phase != Phase::InMatch || g_spectating || !g_rerollMask) return;
    uint32_t state = g_rerollSeed ^ (FrameStepper_GetBattleGeneration() * 0x9E3779B9u);
    state ^= state >> 16;
    state *= 0x85EBCA6Bu;
    state ^= state >> 13;
    if (!state) state = 0x9E3779B9u;
    for (int side = 0; side < 2; ++side) {
        const uint32_t mask = (g_rerollMask >> (side * 3)) & 7u;
        if (!mask) continue;
        int32_t* chars = side ? config.p2Chars : config.p1Chars;
        int32_t* colors = side ? config.p2Colors : config.p1Colors;
        int32_t* assists = side ? config.p2Assists : config.p1Assists;
        Team team = {};
        for (int i = 0; i < 3; ++i) {
            // The character being replaced can come up again.
            team.chars[i] = (mask >> i) & 1u ? lobby::kCharRandomAll : chars[i];
            team.colors[i] = colors[i];
            team.assists[i] = assists[i];
        }
        ResolveRandomMembers(team, state, true);
        for (int i = 0; i < 3; ++i) {
            if (!((mask >> i) & 1u)) continue;
            chars[i] = team.chars[i];
            colors[i] = team.colors[i];
            assists[i] = team.assists[i];
            config.voiceLanguage[side][i] = TrainingBoot_GetVoiceLanguage(side, team.chars[i]);
        }
        HookLog("LobbyFlow: P%d random members drawn again: %d/%d/%d\n", side + 1, team.chars[0],
                team.chars[1], team.chars[2]);
        // The room sees the team now being played.
        if (side == g_pairing.localSide && g_service) g_service->SetTeam(team);
    }
}

// ---------------------------------------------------------------------------
// The result screen and the character select reached from it
// ---------------------------------------------------------------------------
// Closes the select screen's session when it was reached from a match.
static void EndMatchCharSelect(bool startingBattle)
{
    charsel::End(startingBattle);
    g_charSelArea = false;
    g_charSelUsed = false;
    g_charSelInMatch = false;
    g_selectBootTries = 0;
    if (g_ui) g_ui->ClosePresetPicker();
    Native_Shutdown();
    Native_SetDepthBase(0);
}

// The synchronized restart has reached the frame both players agreed on, and
// it is one that goes through the character select (RESTART_CHARSEL): the
// battle's area gives way to the select screen's, with the netplay session,
// the connection and the set as they are. A spectator follows the same way,
// with both sides of the screen shown from the feed.
bool LobbyFlow_BeginMatchCharSelect()
{
    if (!g_enabled || g_phase != Phase::InMatch || g_charSelArea || !g_ui) return false;
    // Only from the result phase. The restart packet that asks for this comes
    // from the other player: one sent in the middle of a game is not obeyed,
    // unless the room allows the hotkeys (F8 does exactly that).
    if (!LobbyFlow_RoomAllowsHotkeys()) {
        using GetInstance = uint64_t(__fastcall*)();
        const uint64_t action = reinterpret_cast<GetInstance>(_addr(0x140001A90))();
        const int32_t step = action ? *reinterpret_cast<int32_t*>(action + 0xD8) : 0;
        if (step < 8 || step > 11) {
            HookLog("LobbyFlow: character select asked for outside the result phase (step %d); "
                    "ignored\n", step);
            return false;
        }
    }
    charsel::Config config = {};
    config.seconds = kCharSelSeconds;
    config.stageSeconds = kCharSelStageSeconds;
    ApplySelectRules(config);
    // The teams just played were picked under the rules of that game. Should
    // the host have turned one off since, it still holds for this visit:
    // the team the clock falls back to has to be one the screen can take.
    // (Both players and the spectators boot from the same six characters, so
    // they all come to the same answer.)
    {
        const TrainingBootConfig& boot = TrainingBoot_GetConfig();
        for (int team = 0; team < 2; ++team) {
            const int32_t* chars = team == 0 ? boot.p1Chars : boot.p2Chars;
            for (int i = 0; i < 3; ++i) {
                if (chars[i] == 0 || chars[i] == 51) config.allowSpecial = true;
                for (int j = 0; j < i; ++j)
                    if (chars[i] != 0 && chars[i] == chars[j]) config.allowDuplicates = true;
            }
        }
    }
    if (g_spectating) {
        config.watch = true;
    } else {
        // What the clock running out falls back to: the team just played.
        config.localTeam = MatchLocalTeam();
        const TrainingBootConfig& boot = TrainingBoot_GetConfig();
        for (int i = 0; i < 3; ++i) {
            config.team.chars[i] = config.localTeam == 0 ? boot.p1Chars[i] : boot.p2Chars[i];
            config.team.colors[i] = config.localTeam == 0 ? boot.p1Colors[i] : boot.p2Colors[i];
            config.team.assists[i] = config.localTeam == 0 ? boot.p1Assists[i] : boot.p2Assists[i];
            // An empty member and Galactus have the one variant.
            if (config.team.chars[i] == 0 || config.team.chars[i] == 51) config.team.colors[i] = 0;
        }
    }
    // The result screen goes, as it does when the game leaves it itself.
    resultmenu::KillScreen();
    Native_Shutdown();
    if (!charsel::Install() || !charsel::Begin(config)) {
        // The other player's game is on its way to the screen regardless:
        // staying in a battle it has left would only hang both.
        HookLog("LobbyFlow: the character select could not be opened from the match\n");
        LobbyFlow_RequestReturnToLobby("The character select could not be opened.");
        return false;
    }
    TrainingBoot_BeginSelectRestart();
    // What the game's own CHARACTER SELECT does on its way out of a battle.
    using GetInstance = void*(__fastcall*)();
    if (void* gameUi = reinterpret_cast<GetInstance>(_addr(SGAMEUI_GET_INSTANCE))())
        *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(gameUi) + SGAMEUI_BOOT_STATE) =
            kBootStateTitle;
    if (void* sound = reinterpret_cast<GetInstance>(_addr(GSOUND_GET_INSTANCE))()) {
        using FadeOut = void(__fastcall*)(void*, int32_t);
        reinterpret_cast<FadeOut>(_addr(GSOUND_FADE_OUT_BGM))(sound, 2000);
    }
    Native_SetDepthBase(kCharSelDepthBase);
    g_charSelArea = true;
    g_charSelUsed = true;
    g_charSelInMatch = true;
    g_charSelWanted = false;
    g_charSelPeerAsked = false;
    g_charSelStartTick = GetTickCount64();
    g_presetHoldFrames = 0;
    g_selectBootTries = 0;
    g_selectSeen[0] = g_selectSeen[1] = 0;
    g_selectResultTick = 0;
    g_ui->ClosePresetPicker();
    if (g_spectating) Spectate_OnSelectApplied();
    else Spectate_RecSelectBegin(PlayerSelectScore());
    HookLog("LobbyFlow: character select opened from the match (%s, set %d-%d of FT%d)\n",
            g_spectating ? "watching" : MatchLocalTeam() == 0 ? "P1" : "P2", g_setWins[0],
            g_setWins[1], g_setFirstTo);
    return true;
}

// On the extension channel of the match's session: the other player's side
// of the result menu, and of the select screen reached from it.
bool LobbyFlow_HandleExtension(const void* data, size_t size)
{
    if (!g_enabled || !data || size < 2 * sizeof(uint32_t)) return false;
    uint32_t magic = 0;
    memcpy(&magic, static_cast<const uint8_t*>(data) + sizeof(uint32_t), sizeof(magic));
    if (magic == kResultMenuMagic) {
        if (size == sizeof(ResultMenuPacket)) {
            ResultMenuPacket packet;
            memcpy(&packet, data, sizeof(packet));
            resultmenu::OnPeerPacket(packet);
        }
        return true;
    }
    if (magic == kCharSelExtMagic) {
        if (size == sizeof(CharSelExtPacket) && g_charSelInMatch && !g_spectating &&
            charsel::Active()) {
            CharSelExtPacket packet;
            memcpy(&packet, data, sizeof(packet));
            if (packet.generation == FrameStepper_GetBattleGeneration()) {
                CharSelPacket inner;
                memcpy(&inner, packet.inner, sizeof(inner));
                charsel::OnPeerPacket(inner);
                Spectate_RecSelect(1 - MatchLocalTeam(), inner);
            }
        }
        return true;
    }
    return false;
}

// Both players are through the select screen (teams, stage, the versus
// sequence): the next game of the set is booted from it. Each player gets
// here on their own; the battle's start-up barrier brings them together.
static void FinishMatchCharSelect()
{
    TrainingBootConfig config = TrainingBoot_GetConfig();
    const int local = MatchLocalTeam();
    const Team mine = charsel::LocalTeam(), theirs = charsel::RemoteTeam();
    const Team& p1 = local == 0 ? mine : theirs;
    const Team& p2 = local == 0 ? theirs : mine;
    for (int i = 0; i < 3; ++i) {
        config.p1Chars[i] = p1.chars[i];
        config.p1Colors[i] = p1.colors[i];
        config.p1Assists[i] = p1.assists[i];
        config.p2Chars[i] = p2.chars[i];
        config.p2Colors[i] = p2.colors[i];
        config.p2Assists[i] = p2.assists[i];
        // Each player's voice choice for the character they now play, as
        // both know it from the start of the match.
        config.voiceLanguage[0][i] = TrainingBoot_GetVoiceLanguage(0, p1.chars[i]);
        config.voiceLanguage[1][i] = TrainingBoot_GetVoiceLanguage(1, p2.chars[i]);
    }
    config.stageId = charsel::StageId();
    // The boot reads the control-type setting and writes the pad table.
    charsel::ReleaseSettings();
    FrameStepper_SetRestartSeed(FrameStepper_GetRestartSeed());
    if (!TrainingBoot_FinishSelectRestart(config)) {
        if (++g_selectBootTries > 600)
            LobbyFlow_RequestReturnToLobby("Could not properly sync with the other player.");
        return;
    }
    // Spectators follow with what was picked.
    Spectate_RecRestart(FrameStepper_GetRestartSeed());
    // Members left to RANDOM ALL on the screen keep being drawn for each
    // later game; ones picked by hand are not. Both players work this out
    // from the same two locked-in teams.
    g_rerollMask = SelectRerollMask(local);
    if (g_service) g_service->SetTeam(mine);
    HookLog("LobbyFlow: next game from the character select: %d/%d/%d vs %d/%d/%d, stage %d\n",
            p1.chars[0], p1.chars[1], p1.chars[2], p2.chars[0], p2.chars[1], p2.chars[2],
            config.stageId);
    EndMatchCharSelect(true);
    LobbyFlow_OnBattleBootCommitted();
}

// A spectator's select screen: both sides as the feed has them, and the next
// game when the players have started it.
static void SpectatorSelectFrame(ULONGLONG now)
{
    TrainingBootConfig config;
    uint32_t seed = 0;
    switch (Spectate_SelectResult(&config, &seed)) {
    case SpectateSelectEnd::Over:
        LobbyFlow_RequestReturnToLobby("");
        return;
    case SpectateSelectEnd::Restart:
        if (!g_selectResultTick) g_selectResultTick = now;
        // Booted where this screen's own versus sequence ends; one that fell
        // behind the players' is not waited on for long.
        if (charsel::EnterRequested() || now - g_selectResultTick > 12000) {
            charsel::ReleaseSettings();
            FrameStepper_SetRestartSeed(seed);
            if (TrainingBoot_FinishSelectRestart(config)) {
                HookLog("LobbyFlow: spectator follows the players out of the character select\n");
                EndMatchCharSelect(true);
                LobbyFlow_OnBattleBootCommitted();
                return;
            }
            if (++g_selectBootTries > 600) {
                LobbyFlow_RequestReturnToLobby("");
                return;
            }
        }
        break;
    case SpectateSelectEnd::Running:
        break;
    }
    FeedWatchedSelect();
}

// One game tick with the select screen up in the middle of a match. What a
// match needs every tick (the room, the feed, a lost connection, the way
// back to the room) goes on in LobbyFlow_GameTick after this.
static void MatchCharSelFrame()
{
    if (g_returnRequested.load(std::memory_order_relaxed)) return; // on the way out
    const ULONGLONG now = GetTickCount64();
    switch (charsel::GetStatus()) {
    case charsel::Status::Failed:
        LobbyFlow_RequestReturnToLobby("The character select could not be opened.");
        return;
    case charsel::Status::LocalLeft: {
        // Backing out of the screen is leaving the match.
        CharSelPacket left = {};
        left.type = PACKET_CHARSEL;
        left.flags = CHARSEL_LEFT;
        SendCharSelPacket(left);
        LobbyFlow_RequestLeaveMatch();
        return;
    }
    case charsel::Status::RemoteLeft:
        LobbyFlow_RequestReturnToLobby(g_spectating ? "" : "Your opponent left the match.");
        return;
    default:
        break;
    }
    if (now - g_charSelStartTick >
        static_cast<ULONGLONG>(kCharSelSeconds + kCharSelStageSeconds) * 1000 + kCharSelGraceMs) {
        LobbyFlow_RequestReturnToLobby(g_spectating ? ""
            : "Could not properly sync with the other player.");
        return;
    }
    if (g_spectating) {
        SpectatorSelectFrame(now);
        return;
    }

    CharSelPacket out;
    if (charsel::TakeOutbound(&out)) SendCharSelPacket(out);
    if (charsel::LocalLockedIn() && charsel::RemoteLockedIn() && charsel::StageDecided() &&
        charsel::EnterRequested()) {
        FinishMatchCharSelect();
        return;
    }
    Input input = {};
    Native_ReadInput(input, false);
    CharSelScreenFrame(input);
}

// The result screen's menu, each tick of a room match's battle: the local
// side goes to the other player, and the two choices are acted on.
//   - REMATCH from both: the synchronized restart.
//   - CHARACTER SELECT from either: the restart through the select screen.
//   - MAIN MENU (confirmed in the game's own pop-up): that player leaves.
// One player (the host) asks for the first two; the restart packet tells the
// other. A game that decided the set is followed by neither.
static void UpdateResultMenu()
{
    ResultMenuPacket out;
    if (resultmenu::TakeOutbound(&out)) Netplay_SendExtensionPacket(&out, sizeof(out), true);
    const resultmenu::Choice mine = resultmenu::LocalChoice();
    const resultmenu::Choice theirs = resultmenu::RemoteChoice();
    if (mine == resultmenu::kMainMenu) {
        if (!g_returnRequested.load(std::memory_order_relaxed)) {
            HookLog("LobbyFlow: MAIN MENU chosen on the result screen; leaving the match\n");
            LobbyFlow_RequestLeaveMatch();
        }
        return;
    }
    if (resultmenu::TimedOut()) {
        // As MAIN MENU: out of the match, the seat and its queue. The other
        // player keeps theirs and whoever is next in line sits down.
        if (!g_returnRequested.load(std::memory_order_relaxed)) {
            HookLog("LobbyFlow: nothing chosen on the result screen in %u s; leaving the match "
                    "and the seat\n", kResultMenuSeconds);
            g_leaveSeatOnReturn.store(true, std::memory_order_release);
            LobbyFlow_RequestReturnToLobby(
                "You did not choose in time\nand were removed from the seat.");
        }
        return;
    }
    if (!Netplay_IsHost() || !LobbyFlow_AllowResultRestart() ||
        FrameStepper_IsMatchRestartPending())
        return;
    if (mine == resultmenu::kCharSelect || theirs == resultmenu::kCharSelect) {
        if (FrameStepper_RequestSelectRestart())
            HookLog("LobbyFlow: CHARACTER SELECT chosen on the result screen (P1 %d, P2 %d)\n",
                    mine, theirs);
    } else if (mine == resultmenu::kRematch && theirs == resultmenu::kRematch) {
        if (FrameStepper_RequestMatchRestart())
            HookLog("LobbyFlow: both players chose REMATCH\n");
    }
}

void LobbyFlow_GameTick()
{
    if (!g_enabled) return;
    charsel::Tick();
    // The select screen reached from a match is part of the match: everything
    // below goes on under it.
    const bool matchSelect = g_charSelArea && g_charSelInMatch;
    // The result screen's menu is the players' while a battle is running.
    // No time limit after the game that decided the set (nothing is chosen),
    // nor in a room whose host turned it off (ADVANCED SETTINGS).
    const bool resultTimer = !(g_service && g_service->Room().inRoom &&
                               g_service->Room().settings.noRematchTimer);
    resultmenu::Tick(g_phase == Phase::InMatch && !g_charSelArea && Netplay_IsActive(),
                     MatchLocalTeam(), g_spectating, FrameStepper_GetBattleGeneration(),
                     !g_spectating && resultTimer && LobbyFlow_AllowResultRestart()
                         ? kResultMenuSeconds : 0);
    if (g_phase == Phase::Training) {
        TrainingFrame();
        return;
    }
    if (g_charSelArea && !matchSelect) {
        CharSelFrame();
        return;
    }

    if (g_phase == Phase::InMatch || g_phase == Phase::Returning) {
        // Keep the room alive (membership, chat backlog) while fighting, at a
        // rate that stays out of the match's way.
        static uint32_t tick = 0;
        if (g_service && (g_phase == Phase::Returning || ++tick % 20 == 0)) {
            SlowSection slow("the room service pump (Steam lobby callbacks, every 20th tick)");
            g_service->Pump();
        }
    }
    // In the title area the lobby frame pumps the feed; everywhere else, here.
    if (g_phase == Phase::InMatch || g_phase == Phase::Returning) {
        SlowSection slow("the spectator feed pump (PumpSpectate)");
        PumpSpectate();
    }
    if (g_phase != Phase::InMatch) {
        g_returnRequested.store(false, std::memory_order_relaxed);
        // The game's own arcade or training select, from its main menu.
        OfflineCharSelFrame();
        return;
    }

    if (g_spectating && !g_replaying) UpdateWatchText();
    if (matchSelect) MatchCharSelFrame();
    if (g_replaying) {
        // The pad runs the replay (not while the pause menu has it).
        Input input = {};
        if (!EscMenuImGui_IsOpen()) Native_ReadInput(input, false);
        ReplayControls controls = {};
        controls.pause = input.confirm;
        controls.back = input.left;
        controls.forward = input.right;
        controls.faster = input.pageRight;
        controls.normal = input.pageLeft;
        Replay_PlayControls(controls);
    } else if (g_spectating) {
        const Member* local = LocalRoomMember();
        const ULONGLONG now = GetTickCount64();
        if (local && local->slot >= 0) {
            // A queue reached the front: the seat comes before the show.
            HookLog("LobbyFlow: seated while watching; back to the room\n");
            LobbyFlow_RequestReturnToLobby("");
        } else if (!Spectate_GetStatus().feedLost) {
            g_feedLostTick = 0;
        } else if (!g_feedLostTick) {
            g_feedLostTick = now;
        } else if (now - g_feedLostTick > 10000) {
            LobbyFlow_RequestReturnToLobby("The connection to the match was lost.");
        }
    } else {
        UpdateSet();
        if (!g_charSelArea) {
            SampleTeamHealth();
            UpdateResultMenu();
        }
        if (Netplay_TakePeerDisconnected())
            LobbyFlow_RequestReturnToLobby(Netplay_PeerLeftByChoice()
                ? "Your opponent left the match." : "Connection to opponent has been lost.");
    }
    // An invite to another room was accepted: leave the match as if from its
    // menu; the room is changed once back at the title.
    if (g_service && g_service->RoomChangeWaiting() &&
        !g_returnRequested.load(std::memory_order_relaxed)) {
        HookLog("LobbyFlow: invite accepted during the match; leaving it\n");
        LobbyFlow_RequestLeaveMatch();
    }
    if (!g_returnRequested.exchange(false, std::memory_order_acq_rel)) return;
    // After a decided set the other player leaving is the normal ending, and
    // both players leave at almost the same moment: whoever is a frame behind
    // sees a disconnect first. Whatever asked for the return (netplay reports
    // a lost peer through more than one path), it is not an error. The result
    // goes in the room's chat; no modal stands between the players and the
    // next match's prompt.
    if (g_setOver) {
        g_returnReason[0] = '\0';
        if (g_service) g_service->PostSystemLine(SetResultText());
    }

    HookLog("LobbyFlow: leaving the match (%s)\n", g_returnReason[0] ? g_returnReason : "requested");
    // An empty reason is this player's own way out: the menus, backing out
    // of the character select, an accepted invite.
    Spectate_RecNoResult(g_returnReason[0] ? g_returnReason : "this player left the match");
    GameUI_SetBattlePaused(false); // a replay may be standing still
    // From the select screen between two games: its session goes first.
    if (g_charSelArea) EndMatchCharSelect(false);
    FrameStepper_EndNetplaySession();
    // Netplay destroyed the ENet host; never leave the launch config pointing at it.
    SetNetworkHandles(nullptr, nullptr);
    TrainingBoot_PrepareNextBoot(false);
    snprintf(g_pendingNotice, sizeof(g_pendingNotice), "%s", g_returnReason);
    g_returnReason[0] = '\0';
    g_titleNeedsSetup = true;
    // Come back to the bare title screen, the state the lobby is known to
    // take over cleanly, not to a main menu that would have to be removed.
    using GetInstance = uint64_t(__fastcall*)();
    if (const uint64_t gameUi = reinterpret_cast<GetInstance>(_addr(SGAMEUI_GET_INSTANCE))())
        *reinterpret_cast<int32_t*>(gameUi + SGAMEUI_BOOT_STATE) = kBootStateTitle;
    if (!RequestTitleArea()) HookLog("LobbyFlow: sArea is unavailable; cannot return to title\n");
    SetPhase(Phase::Returning);
}

bool LobbyFlow_IsSpectating()
{
    return g_enabled && g_spectating;
}

bool LobbyFlow_PlayerInCharSelect()
{
    return g_enabled && g_charSelArea && !g_spectating && !g_charSelWatchJoin;
}

namespace {

// One character name for the presence line, empty for an empty slot.
void CopyTeamName(char* out, size_t size, int32_t id)
{
    snprintf(out, size, "%s", id >= 1 && id <= 50 ? RosterCharacterName(id) : "");
}

} // namespace

void LobbyFlow_FillPresence(PresenceSnapshot* out)
{
    if (!g_enabled || !out) return;

    if (g_releasedToMainMenu) {
        out->activity = PresenceActivity::OfflineMenu;
        return;
    }
    if (!g_service) {
        out->activity = PresenceActivity::LobbyMenu;
        return;
    }

    const RoomState& room = g_service->Room();
    if (room.inRoom) {
        out->lobbyId = room.id;
        snprintf(out->roomName, sizeof(out->roomName), "%s", room.settings.name);
        out->memberCount = room.memberCount;
        out->memberLimit = room.settings.maxMembers;
        // The host publishes both limits as lobby data: "private" for an
        // invitation-only room and "vis" for a friends-only one (lobby_room.cpp).
        // RoomSettings::visibility is never filled by RefreshRoom, so it cannot
        // answer this.
        out->roomPublic = strcmp(SteamRoom_GetData("private"), "1") != 0 &&
                          strcmp(SteamRoom_GetData("vis"), "1") != 0;
    }

    const Member* local = LocalRoomMember();
    if (local) {
        out->seat = local->side < 2 ? local->slot : -1;
        out->queuePos = local->queueSlot >= 0 && local->queuePos >= 1 ? local->queuePos : -1;
    }

    switch (g_phase) {
    case Phase::Lobby:
    case Phase::Returning:
        out->activity = room.inRoom ? PresenceActivity::InRoom : PresenceActivity::LobbyMenu;
        break;
    case Phase::Connecting:
    case Phase::Handshake:
        out->activity = PresenceActivity::InRoom;
        out->startingMatch = true;
        break;
    case Phase::WatchJoining:
        out->activity = PresenceActivity::Spectating;
        break;
    case Phase::Training:
        out->activity = PresenceActivity::Training;
        break;
    case Phase::Launching:
    case Phase::InMatch:
        out->activity = g_spectating ? PresenceActivity::Spectating : PresenceActivity::InMatch;
        break;
    }

    if (out->activity == PresenceActivity::Spectating) {
        // Names are only current once the feed is up; while still joining
        // they may belong to an earlier match, so the line is left out.
        if (g_spectating) {
            snprintf(out->watchP1, sizeof(out->watchP1), "%s", g_watchNames[0]);
            snprintf(out->watchP2, sizeof(out->watchP2), "%s", g_watchNames[1]);
        }
    } else if (out->activity == PresenceActivity::InMatch) {
        snprintf(out->opponent, sizeof(out->opponent), "%s", g_pairing.opponentName);
        // The teams actually being played: random members are drawn into the
        // boot config at launch (as BeginLaunch reports them to the room), and
        // g_pairing keeps the players' own choices.
        const TrainingBootConfig& boot = TrainingBoot_GetConfig();
        const bool p1 = g_pairing.localSide == 0;
        for (int i = 0; i < 3; ++i) {
            CopyTeamName(out->localTeam[i], sizeof(out->localTeam[i]),
                         p1 ? boot.p1Chars[i] : boot.p2Chars[i]);
            CopyTeamName(out->opponentTeam[i], sizeof(out->opponentTeam[i]),
                         p1 ? boot.p2Chars[i] : boot.p1Chars[i]);
        }
        out->firstTo = g_setFirstTo;
        out->winsLocal = g_setWins[0];
        out->winsOpponent = g_setWins[1];
    }
}

bool LobbyFlow_GetWatchedNames(const char** p1, const char** p2, uint64_t* ids)
{
    if (!g_enabled || !g_spectating || !g_watchNames[0][0] || !g_watchNames[1][0]) return false;
    if (p1) *p1 = g_watchNames[0];
    if (p2) *p2 = g_watchNames[1];
    if (ids) memcpy(ids, g_watchIds, sizeof(g_watchIds));
    return true;
}

void LobbyFlow_RequestLeaveMatch()
{
    if (!LobbyFlow_InRoomMatch()) return;
    if (g_spectating) {
        // Only the watching ends; a place in a queue is kept, and the room
        // does not send the player straight back in.
        g_watchOptOutRequested.store(true, std::memory_order_release);
        LobbyFlow_RequestReturnToLobby("");
        return;
    }
    g_leaveSeatOnReturn.store(true, std::memory_order_release);
    LobbyFlow_RequestReturnToLobby("");
}

void LobbyFlow_RequestReturnToLobby(const char* reason)
{
    if (!LobbyFlow_InRoomMatch()) return;
    if (!g_returnRequested.load(std::memory_order_relaxed))
        snprintf(g_returnReason, sizeof(g_returnReason), "%s", reason ? reason : "");
    g_returnRequested.store(true, std::memory_order_release);
}

bool LobbyFlow_WantsText()
{
    return LobbyFlow_IsLobbyVisible() && g_ui && g_ui->TextEntryActive();
}

int LobbyFlow_GetSpectatorOverlay()
{
    return g_spectatorOverlay.load(std::memory_order_relaxed);
}

bool LobbyFlow_SetSpectatorOverlay(int level)
{
    if (level < 0 || level > 2) return false;
    g_spectatorOverlay.store(level, std::memory_order_relaxed);
    char path[MAX_PATH] = {};
    LaunchMenuUtils::GetSettingsPath(path, sizeof(path));
    const char value[2] = {static_cast<char>('0' + level), '\0'};
    if (!path[0] || !IniSafe_WriteString("Lobby", "SpectatorOverlayLevel", value, path)) {
        HookLog("LobbyFlow: failed to save the spectator overlay setting\n");
        return false;
    }
    return true;
}

bool LobbyFlow_GetScoreDisplay()
{
    return g_scoreDisplay.load(std::memory_order_relaxed);
}

bool LobbyFlow_SetScoreDisplay(bool shown)
{
    g_scoreDisplay.store(shown, std::memory_order_relaxed);
    char path[MAX_PATH] = {};
    LaunchMenuUtils::GetSettingsPath(path, sizeof(path));
    if (!path[0] || !IniSafe_WriteString("Lobby", "ScoreDisplay", shown ? "1" : "0", path)) {
        HookLog("LobbyFlow: failed to save the score display setting\n");
        return false;
    }
    return true;
}

void LobbyFlow_CycleSpectatorOverlay()
{
    const int level = (LobbyFlow_GetSpectatorOverlay() + 2) % 3;
    LobbyFlow_SetSpectatorOverlay(level);
    HookLog("LobbyFlow: spectator overlay %s\n",
            level == 2 ? "full" : level == 1 ? "compact" : "none");
}

SpectatorInfo LobbyFlow_GetSpectatorInfo()
{
    SpectatorInfo info;
    memcpy(&info, &g_watchInfo, sizeof(info));
    for (auto* person : {info.watchers, info.queue})
        for (int i = 0; i < SpectatorInfo::kMax; ++i) person[i].name[sizeof(person[i].name) - 1] = '\0';
    info.feed[sizeof(info.feed) - 1] = '\0';
    if (info.watcherCount > SpectatorInfo::kMax) info.watcherCount = SpectatorInfo::kMax;
    if (info.queueCount > SpectatorInfo::kMax) info.queueCount = SpectatorInfo::kMax;
    return info;
}
