#pragma once

// Glue between the game and the in-game lobby.
//
// The lobby lives in the title area (aTitle): the plugin already owns that
// area's move callback for its boot-to-battle path, and it is also where the
// game naturally returns after a battle. While held there, the lobby screens
// are drawn with native UI units; a match is started through the same
// aChrSelectBlank transition the launcher flow uses, and leaving a match
// requests aTitle again so the player lands back in their room.

#include <cstddef>
#include <cstdint>

struct PresenceSnapshot;

// On by default; -launcher or [Launch] NativeLobby=0 opts out. Must be called
// before the title area is reached.
void LobbyFlow_Enable();
bool LobbyFlow_IsEnabled();

// True while lobby screens are on screen and own menu input.
bool LobbyFlow_IsLobbyVisible();

// aTitleLogo hold: once boot archives are resident, skip the logos and the
// opening movie and request the title area directly.
void LobbyFlow_EnterTitleFromLogo();

// Replaces aTitle::move while the plugin has not booted a battle. Returns
// true when a match handshake has finished and BootIntoTraining should run.
bool LobbyFlow_TitleTick(uint64_t titleArea);
// "Main Menu" in the lobby hands the title area back to the game: the native
// main menu is spawned and aTitle::move runs untouched until the lobby is
// reopened (the plugin's Esc menu offers that while the title area is up).
bool LobbyFlow_IsReleasedToMainMenu();
// True while released and the title area is the one running.
bool LobbyFlow_CanReopen();
// Safe from the render thread; takes effect on the next title-area frame.
void LobbyFlow_RequestReopen();
// Released-state replacement for LobbyFlow_TitleTick. Returns true when the
// lobby took the title area back this frame (skip the native move).
bool LobbyFlow_ReleasedTitleTick(uint64_t titleArea);
// BootIntoTraining committed and queued the battle transition: the lobby's
// units must be gone before the area changes under them.
void LobbyFlow_OnBattleBootCommitted();

// Called from the hooked sMvc3Main::move every frame.
void LobbyFlow_GameTick();
// The synchronized restart that goes through the character select has come
// due (framestepper.cpp, RESTART_CHARSEL): asks for the select screen's area
// in place of the battle's. False if it could not; the match is then left.
bool LobbyFlow_BeginMatchCharSelect();
// A packet from the match session's extension channel. True if it was one of
// the lobby's (the result menu, the select screen reached from a match).
bool LobbyFlow_HandleExtension(const void* data, size_t size);

// Spectating: who is watching, the setup's queue in order, and who the feed
// comes from with the room's ping estimate to them (-1 when unknown).
// `valid` is false when not watching.
struct SpectatorInfo {
    static constexpr int kMax = 8;
    // Names are as their players wrote them: ShownText (text_filter.h) with
    // the id is what to draw.
    struct Person {
        uint64_t id;
        char name[64];
        bool local;
    };
    bool valid;
    uint64_t feedId;
    char feed[64]; // empty until someone feeds us
    int feedPing;
    int watcherCount;
    Person watchers[kMax];
    int queueCount;
    Person queue[kMax];
};
SpectatorInfo LobbyFlow_GetSpectatorInfo();
// What is drawn over a match being watched: 2 full (the set
// score, the feed's state under it, the name plates under the life bars),
// 1 compact (the name plates, and the feed's state when it is lost or waiting),
// 0 none (only the out-of-sync warning). Any thread.
int LobbyFlow_GetSpectatorOverlay();
// Sets it and saves the choice; false if it could not be saved.
bool LobbyFlow_SetSpectatorOverlay(int level);
// Full, compact, none, full... (F3 while watching). Game thread.
void LobbyFlow_CycleSpectatorOverlay();
// A player's set score for the battle HUD to draw, in its two parts: the
// format ("FT3"; empty for a set with no length) and the score ("0 - 0").
// Both empty, and false, when there is none to show. Game thread.
bool LobbyFlow_GetScoreText(char* format, size_t formatSize, char* score, size_t scoreSize);
// Whether the set score is drawn over a room match being played. Any thread.
bool LobbyFlow_GetScoreDisplay();
// Sets it and saves the choice; false if it could not be saved.
bool LobbyFlow_SetScoreDisplay(bool shown);

// True from match launch until the player is back in the lobby.
bool LobbyFlow_InRoomMatch();
bool LobbyFlow_GetDelayPicks(char* local, size_t localSize, char* opponent, size_t opponentSize);
// Called from the result-phase hooks every frame the winner outro or result
// screen runs, with sAction's winning team (negative for a draw).
void LobbyFlow_OnResultPhase(int32_t winTeam);
// False while a rematch must not be started from the result phase: the game
// just finished has not been counted yet, or it decided the set.
// The host of the room being played in turned ALLOW HOTKEYS on (advanced
// settings) and the room is not public: F11, F8 and the delay keys work in
// its matches.
bool LobbyFlow_RoomAllowsHotkeys();
bool LobbyFlow_AllowResultRestart();
// True for a restart the other player may ask of this one in a room match:
// what the two choices on the result screen come to, and nothing else.
bool LobbyFlow_AcceptsResultRestart(bool characterSelect);
// A game of a room set is restarting with this configuration: draws the team
// members that are random for every game again, the same on both players.
struct TrainingBootConfig;
void LobbyFlow_RerollRandomMembers(TrainingBootConfig& config);
// Ask to leave the current match and return to the room. Safe from the
// render thread; the transition happens on the next game tick.
void LobbyFlow_RequestReturnToLobby(const char* reason);
// The player chose "Return to Lobby": as above, and they also give up their
// seat at the match slot (and with it any place in line).
void LobbyFlow_RequestLeaveMatch();

// GO TO TRAINING MODE in the lobby menu: the player is in the game's training
// mode with the room kept up behind it, and is taken back to the room when a
// match is waiting for them.
bool LobbyFlow_InTraining();
// What the battle HUD says of the room meanwhile, where the game has its
// "FIGHT REQUEST ON": the place in the queue, or left empty from a seat, for
// which the game's own message is shown. False when not in training from a
// room. Game thread.
bool LobbyFlow_GetTrainingStatus(char* text, size_t size);
// Ask to go back to the room from there. Safe from the render thread.
void LobbyFlow_RequestLeaveTraining();

// True while the local game is watching someone's room match.
bool LobbyFlow_IsSpectating();
// The shared character select is up and the local player is one of the two
// picking on it (not a spectator). Any thread.
bool LobbyFlow_PlayerInCharSelect();
// The two players of the match being watched, player 1 first: their names
// as they wrote them and, in `ids` (two, may be null), their Steam ids for
// ShownText. A replay knows no ids: they are 0.
bool LobbyFlow_GetWatchedNames(const char** p1, const char** p2, uint64_t* ids = nullptr);
// The spectator overlay's top-centre text for the battle HUD to draw, at the
// level chosen: `line` (the set score; empty when not
// shown) and `note` (the feed's state; null when not shown). False when
// there is neither. Game thread.
bool LobbyFlow_GetSpectatorOverlayText(char* line, size_t size, const char** note,
                                       bool* desynced);

// Discord rich presence: what the player is doing, in the lobby's own terms
// (phase, room, set, teams). Game thread; leaves `out` untouched when the
// lobby is disabled or `out` is null.
void LobbyFlow_FillPresence(PresenceSnapshot* out);

// ImGui fallback drawn from the overlay pass: tells the player the lobby is
// still starting, or that the native UI could not be brought up.
void LobbyFlow_DrawOverlay();

// True when a request for this system cue should be dropped: the menu theme
// is already playing and is being carried across a title-area reload.
bool LobbyFlow_ShouldSkipSystemCue(uint32_t cue);

// A text field (room name, preset name, chat) is open: typed characters and
// the input method go to it (lobby_ime.h).
bool LobbyFlow_WantsText();
