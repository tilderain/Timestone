#pragma once

#include <cstdint>
#include <enet/enet.h>

struct LaunchTrainingPacket;

enum LaunchOption {
    LAUNCH_CANCELLED = -1,
    LAUNCH_NORMAL = 0,
    LAUNCH_TRAINING = 1,
    LAUNCH_DUAL_TRAINING = 2,
};

// Character display names (index = game character ID)
extern const char* kCharNames[];
extern const int kCharNameCount;

// Stage entries: display name -> game stage ID
struct StageEntry {
    const char* name;
    int32_t id;
};

extern const StageEntry kStages[];
extern const int kStageCount;
// True for a stage id in kStages: the only ones a launch or a feed may name.
bool IsKnownStage(int32_t stageId);

// Configuration from the launch dialog
struct LaunchDialogConfig {
    // Character IDs for P1 and P2 (point, assist1, assist2)
    int32_t p1Chars[3];
    int32_t p2Chars[3];
    int32_t p1Colors[3];
    int32_t p2Colors[3];
    int32_t p1Assists[3];
    int32_t p2Assists[3];
    bool    simpleMode[2];
    int32_t stageId;
    // Network host config
    char    hostIp[64];
    int     hostPort;
    bool    hostEnabled;
    // enet handles (set by host/connect threads)
    ENetHost* enetHost;
    ENetPeer* enetPeer;
};

// Shows a Win32 dialog while native startup is held at the boot-logo boundary.
// Blocks until the user makes a selection.
// Returns LAUNCH_CANCELLED if the user closes the window.
LaunchOption ShowLaunchMenu();
// Publish the first visible/painted launch window before gameplay hook setup.
void LaunchMenu_NotifyWindowShown();

bool ConfirmLaunchDisclaimer();

// Returns the launch option chosen at startup.
LaunchOption GetLaunchOption();

// Set launch option (e.g. from command-line args for spawned instance)
void SetLaunchOption(LaunchOption opt);

// Configure a dialog-free dual-training autotest launch. The selected
// character is placed in every slot on both teams. A non-zero hostPort
// overrides the saved network port.
void ConfigureCommandLineDualTraining();
bool ConfigureAutoTestDualTraining(int32_t characterId, int32_t hostPort = 0);
bool IsAutoTestLaunchEnabled();

// Get the dialog config (characters, stage, network settings)
const LaunchDialogConfig& GetLaunchDialogConfig();

// Set enet handles from outside (used by auto-host/connect in dual training mode)
void SetNetworkHandles(ENetHost* host, ENetPeer* peer);

// Game-thread handoff of a dual-training peer accepted by the startup worker.
void UpdateLaunchNetworkConnection();

// Send the host's selected training configuration after the peer connects.
void SendTrainingLaunchPacket();

// Delay/rollback the launcher would pick for a measured round-trip ping.
void LaunchMenu_GetAutomaticNetplaySettings(uint32_t pingMs, int32_t* delay,
                                            int32_t* rollback);

// Apply a host-selected training configuration received by an auto-connected
// dual-training client before its training boot sequence begins.
bool ApplyTrainingLaunchPacket(const LaunchTrainingPacket& packet);

// Persist only the local player's online selection to ConnectRoster. Offline
// advanced/dual-training sessions use Roster.P1/P2 instead. Stage is unchanged.
void SaveRosterToIni(const int32_t chars[2][3],
                     const int32_t colors[2][3],
                     const int32_t assists[2][3], const bool simpleMode[2]);

// Idempotently notify the peer, leave Steam, and close the active network session.
void CleanupNetworkOnExit();

// The part of leaving that others are waiting on, for an exit that may never
// reach the cleanup above (a crash, an abort, a failed device): leaves the
// lobby, which also hands it to another member, and tells the opponent.
// Runs once, on its own thread, and is given half a second.
void SayGoodbyeOnExit();

// Arm a fresh launch-menu process after gameplay has been selected. Dual
// training is intentionally excluded because its two processes exit independently.
void EnableReturnToLaunchMenuOnExit();

// Perform one-time exit cleanup and start the fresh launch-menu process when armed.
void PrepareForGameExit();

// Prevent a relaunch when Windows is ending the user session.
void DisableReturnToLaunchMenuOnExit();
