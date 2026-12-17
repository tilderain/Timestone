//Hacked up implementation of a packet sender. For some reason it spams critical sections for "thread safety"
//instead of using a single queue. :(

#include "netplay.h"
#include "rollback.h"
#include "rollback_diagnostics.h"
#include "controller.h"
#include "LaunchMenu.h"
#include "steam_lobby.h"
#include "steam_transport.h"
#include <cstring>
#include <cstdio>
#include <atomic>
#include <Windows.h>
#include <bcrypt.h>

extern void HookLog(const char* fmt, ...);
extern "C" uint32_t FrameStepper_GetBattleGeneration();

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
static ENetHost*            g_host   = nullptr;
static ENetPeer*            g_peer   = nullptr;
static bool                 g_active = false;

// Thread-safe queues protected by Win32 critical sections
// (MinGW-w64 win32 threading model does not support std::mutex)
static InputPacket              g_outboundPacket = {};
static bool                     g_outboundNew    = false;
static bool                     g_outboundValid  = false;
static uint64_t                 g_outboundLastSendMs = 0;
// A frame and a half: a game that is publishing a packet every frame never
// reaches it, so resends happen only while the game is held up.
static constexpr uint64_t       INPUT_RESEND_INTERVAL_MS = 25;
static CRITICAL_SECTION         g_outboundCS;

static constexpr size_t         MAX_INBOUND_PACKETS = 256;
static InputPacket              g_inboundQueue[MAX_INBOUND_PACKETS] = {};
static int64_t                  g_inboundArrival[MAX_INBOUND_PACKETS] = {};
// Input repair mailboxes (under g_outboundCS; see netplay.h).
static InputPacket              g_repairPacket = {};
static bool                     g_repairNew = false;
static InputRequestPacket       g_outboundInputRequest = {};
static bool                     g_outboundInputRequestNew = false;
static InputRequestPacket       g_inboundInputRequest = {};
static bool                     g_inboundInputRequestNew = false;
// Input suggestions, under g_outboundCS like the two above.
static InputSuggestionPacket    g_outboundSuggestion = {};
static bool                     g_outboundSuggestionNew = false;
static uint32_t                 g_suggestionSequence = 0;
static InputSuggestionPacket    g_inboundSuggestion = {};
static bool                     g_inboundSuggestionNew = false;
static bool                     g_inboundSuggestionSeen = false;
// Frame clock for stamping outgoing input packets (under g_outboundCS).
static int32_t                  g_frameClockFrame = -1;
static int64_t                  g_frameClockStart = 0;
static size_t                   g_inboundHead = 0;
static size_t                   g_inboundCount = 0;
static CRITICAL_SECTION         g_inboundCS;

// Desync-check packet queue (separate from input packets).


static HANDLE               g_serviceThread  = nullptr;
// Process-lifetime wake handles, reused across sessions after the service exits.
static HANDLE               g_outboundWake = nullptr;
static WSAEVENT             g_socketWake = WSA_INVALID_EVENT;
static bool                g_eventDrivenService = false;
static uint32_t             g_recvCount = 0;
static uint32_t             g_lastRecv  = 0;
// The start-of-game handshake in one line a game: each side's flags as they
// changed, written once they have stood still for kReadyTraceQuietMs (ready,
// or stuck: the line then shows where). Before 2026-12-16 every change was a
// line, about nine a game. A send that fails is still said at once. Service
// thread only.
struct ReadyTrace {
    uint32_t generation = 0, seed = 0, opening = 0;
    char sent[96] = {}, received[96] = {};
    ULONGLONG changed = 0; // 0: nothing waiting to be written
    void Note(bool tx, uint32_t gen, uint32_t flags, uint32_t roundSeed, uint32_t openingMember)
    {
        if (changed && gen != generation) Write();
        if (gen != generation) { sent[0] = received[0] = 0; }
        generation = gen;
        if (roundSeed) seed = roundSeed;
        opening = openingMember;
        char* list = tx ? sent : received;
        const size_t used = strlen(list);
        snprintf(list + used, (tx ? sizeof(sent) : sizeof(received)) - used, "%s%X", used ? ">" : "", flags);
        changed = GetTickCount64();
    }
    void Write()
    {
        HookLog("Netplay: BattleReady gen=%u flags sent %s, received %s | seed=0x%08X opening=%u\n",
                generation, sent[0] ? sent : "none", received[0] ? received : "none", seed, opening);
        sent[0] = received[0] = 0;
        seed = 0;
        changed = 0;
    }
};
static constexpr ULONGLONG  kReadyTraceQuietMs = 3000;
static ReadyTrace           g_readyTrace;
static bool                 g_readyTxDiagValid = false;
static uint32_t             g_readyTxDiagGeneration = 0;
static uint32_t             g_readyTxDiagFlags = 0;
static uint32_t             g_readyTxDiagSeed = 0;
static uint32_t             g_readyTxDiagOpeningMember = 0;
static int                   g_readyTxDiagResult = 0;
static int                   g_readyTxDiagPeerState = -1;
static bool                 g_readyRxDiagValid = false;
static uint32_t             g_readyRxDiagGeneration = 0;
static uint32_t             g_readyRxDiagFlags = 0;
static uint32_t             g_readyRxDiagSeed = 0;
static uint32_t             g_readyRxDiagOpeningMember = 0;
static std::atomic<bool>    g_running { false };
static std::atomic<bool>    g_peerDisconnected { false };
static std::atomic<uint32_t> g_requestedTimeoutMs { 0 };
static std::atomic<bool>    g_playerDisconnectRequested { false };
static std::atomic<bool>    g_playerDisconnectSent { false };
static std::atomic<bool>    g_playerDisconnectSendSucceeded { false };
static std::atomic<bool>    g_playerDisconnectNotice { false };
// The peer said it was leaving, as opposed to the link simply going away.
static std::atomic<bool>    g_peerLeftByChoice { false };

// Delay + rollback control channel — small packets to keep both peers in sync.
static int32_t              g_outboundDelay    = -1;
static int32_t              g_outboundDelayFrame = -1;
static bool                 g_outboundDelayNew = false;
static int32_t              g_outboundRollback = -1;
static int32_t              g_outboundRollbackFrame = -1;
static bool                 g_outboundRollbackNew = false;
static int32_t              g_inboundDelay     = -1;
static int32_t              g_inboundDelayFrame = -1;
static bool                 g_inboundDelayNew  = false;
static int32_t              g_inboundRollback  = -1;
static int32_t              g_inboundRollbackFrame = -1;
static bool                 g_inboundRollbackNew = false;
static CRITICAL_SECTION     g_delayCS;

static BattleReadyPacket    g_outboundBattleReady = {};
static bool                 g_outboundBattleReadyNew = false;
static BattleReadyPacket    g_inboundBattleReady = {};
static bool                 g_inboundBattleReadyNew = false;
static CRITICAL_SECTION     g_battleReadyCS;
static LaunchTrainingPacket g_outboundLaunchTraining = {};
static bool                 g_outboundLaunchTrainingNew = false;
static LaunchTrainingPacket g_inboundLaunchTraining = {};
static bool                 g_inboundLaunchTrainingNew = false;
static CRITICAL_SECTION     g_launchTrainingCS;

static DesyncPacket             g_outboundDesync = {};
static bool                     g_outboundDesyncNew = false;
static DesyncPacket             g_inboundDesync = {};
static bool                     g_inboundDesyncNew = false;
static CRITICAL_SECTION         g_desyncCS;
static RestartMatchPacket       g_outboundRestart = {};
static bool                     g_outboundRestartNew = false;
static RestartMatchPacket       g_inboundRestart = {};
static bool                     g_inboundRestartNew = false;
static CRITICAL_SECTION         g_restartCS;
static SnapDumpPacket           g_outboundSnapDump = {};
static bool                     g_outboundSnapDumpNew = false;
static SnapDumpPacket           g_inboundSnapDump = {};
static bool                     g_inboundSnapDumpNew = false;
static CRITICAL_SECTION         g_snapDumpCS;
static AutoTestStartPacket      g_outboundAutoTestStart = {};
static bool                     g_outboundAutoTestStartNew = false;
static AutoTestStartPacket      g_inboundAutoTestStart = {};
static bool                     g_inboundAutoTestStartNew = false;
static CRITICAL_SECTION         g_autoTestStartCS;
// A client can report one checksum for every forced resimulated frame while
// the host's game thread is busy comparing or restarting a case. ENet is
// reliable, but this application queue must not discard the oldest reports.
static constexpr size_t         MAX_AUTOTEST_FRAME_PACKETS = 4096;
static AutoTestFramePacket      g_outboundAutoTestFrames[MAX_AUTOTEST_FRAME_PACKETS] = {};
static size_t                   g_outboundAutoTestFrameHead = 0;
static size_t                   g_outboundAutoTestFrameCount = 0;
static AutoTestFramePacket      g_inboundAutoTestFrames[MAX_AUTOTEST_FRAME_PACKETS] = {};
static size_t                   g_inboundAutoTestFrameHead = 0;
static size_t                   g_inboundAutoTestFrameCount = 0;
static CRITICAL_SECTION         g_autoTestFrameCS;
static bool                     g_outboundAutoTestComplete = false;
static bool                     g_inboundAutoTestComplete = false;
static CRITICAL_SECTION         g_autoTestCompleteCS;

static constexpr size_t         MAX_EXTENSION_PACKET_SIZE = 256;
static constexpr size_t         MAX_EXTENSION_PACKETS = 32;
struct ExtensionPacket {
    size_t size;
    bool reliable;
    uint8_t data[MAX_EXTENSION_PACKET_SIZE];
};
static ExtensionPacket          g_outboundExtension[MAX_EXTENSION_PACKETS] = {};
static size_t                   g_outboundExtensionHead = 0;
static size_t                   g_outboundExtensionCount = 0;
static ExtensionPacket          g_inboundExtension[MAX_EXTENSION_PACKETS] = {};
static size_t                   g_inboundExtensionHead = 0;
static size_t                   g_inboundExtensionCount = 0;
static std::atomic<bool>        g_inboundExtensionPending{false};
static CRITICAL_SECTION         g_extensionCS;

// Match id (netplay.h). Game thread only, but for the reset in Netplay_Init.
constexpr uint32_t kMatchIdMagic = 0x3144494D; // "MID1"
struct MatchIdPacket {
    uint32_t type;   // PACKET_EXTENSION
    uint32_t magic;  // kMatchIdMagic
    uint64_t half;
};
static uint64_t g_matchIdLocal = 0, g_matchIdPeer = 0;
static bool g_matchIdSent = false, g_matchIdLogged = false;

// One-time critical section initialization flag
static bool                 g_csInitialized  = false;

static constexpr int AVG_RTT_WINDOW_SIZE = 40;
static constexpr uint32_t RTT_SAMPLE_INTERVAL_MS = 16;
// Only the service thread accesses the history; other threads read snapshots.
static uint32_t g_rttHistory[AVG_RTT_WINDOW_SIZE] = {};
static size_t g_avgRttHistoryIndex = 0;
static size_t g_rttHistoryCount = 0;
static uint64_t g_rttHistorySum = 0;
static uint32_t g_lastRttSampleTick = 0;
static std::atomic<uint32_t> g_rtt{0};
static std::atomic<uint32_t> g_averageRtt{0};
static std::atomic<float> g_packetLoss{-1.0f};

static void Netplay_UpdateRTTHistory(uint32_t now);

// Reset hook defined in controller.cpp
extern "C" void Controller_ResetBuffers();

// ---------------------------------------------------------------------------
// Scoped critical section helper (lightweight replacement for std::lock_guard)
// ---------------------------------------------------------------------------
class ScopedCS {
    CRITICAL_SECTION* m_cs;
public:
    ScopedCS(CRITICAL_SECTION& cs) : m_cs(&cs) { EnterCriticalSection(m_cs); }
    ~ScopedCS() { LeaveCriticalSection(m_cs); }
};

static void MarkPeerDisconnected(ENetPeer* peer, bool disconnectNow)
{
    g_peerDisconnected = true;
    g_playerDisconnectNotice = true;
    // The game thread may not get another tick to consume queued diagnostics.
    if (disconnectNow && peer)
        enet_peer_disconnect_now(peer, 0);
    g_running = false;
    g_active = false;
    if (g_peer == peer)
        g_peer = nullptr;
    if (peer)
        peer->data = nullptr;
}

static bool DualTrainingControlPacketsAllowed()
{
    return GetLaunchOption() == LAUNCH_DUAL_TRAINING;
}

// ---------------------------------------------------------------------------
// Service thread: owns ALL ENet calls
// ---------------------------------------------------------------------------
static DWORD WINAPI Netplay_ServiceThread(LPVOID)
{
    HookLog("Netplay: Service thread started\n");

    while (g_running)
    {
        Rollback_FreezeWatchdogPoll();
        uint32_t timeoutMs = g_requestedTimeoutMs.exchange(0);
        if (timeoutMs != 0 && g_peer)
        {
            enet_peer_timeout(g_peer, 0, timeoutMs, timeoutMs);
            HookLog("Netplay: Peer timeout set to %u ms\n", timeoutMs);
        }

        if (g_playerDisconnectRequested.exchange(false))
        {
            bool sent = false;
            if (g_peer)
            {
                const PlayerDisconnectPacket disconnect = {PACKET_PLAYER_DISCONNECT};
                ENetPacket* packet = enet_packet_create(
                    &disconnect, sizeof(disconnect), ENET_PACKET_FLAG_RELIABLE);
                if (enet_peer_send(g_peer, 0, packet) == 0)
                {
                    enet_host_flush(g_host);
                    sent = true;
                }
                else
                {
                    enet_packet_destroy(packet);
                }
            }
            g_playerDisconnectSendSucceeded = sent;
            g_playerDisconnectSent = true;
        }

        // --- Periodic stats (every ~3 seconds) ---
        static uint32_t lastStatsTick = GetTickCount();
        uint32_t now = GetTickCount();
        if (now - lastStatsTick >= 5000)
        {
            HookLog("Netplay: received %u packets in last 5s (total %u)\n",
                    g_recvCount - g_lastRecv, g_recvCount);
            g_lastRecv = g_recvCount;
            lastStatsTick = now;
        }

        // --- Send outbound packet ---
        // Input delivery is unreliable. If both game threads wait for missing
        // input, neither publishes another history packet. Resend the exact
        // latest history once the game has gone longer than a frame without
        // publishing one. Timed on the performance counter: GetTickCount moves
        // in steps of about 16 ms, too coarse to tell a frame from a stall.
        LARGE_INTEGER outboundCounter, outboundFrequency;
        QueryPerformanceCounter(&outboundCounter);
        QueryPerformanceFrequency(&outboundFrequency);
        const uint64_t outboundNowMs = static_cast<uint64_t>(
            outboundCounter.QuadPart * 1000 / outboundFrequency.QuadPart);
        bool hasNewOutbound = false;
        InputPacket outPkt = {};
        bool hasRepair = false, hasInputRequest = false, hasSuggestion = false;
        InputPacket repairPkt = {};
        InputRequestPacket inputRequestPkt = {};
        InputSuggestionPacket suggestionPkt = {};
        {
            ScopedCS lock(g_outboundCS);
            if (g_outboundSuggestionNew) {
                suggestionPkt = g_outboundSuggestion;
                hasSuggestion = true;
                g_outboundSuggestionNew = false;
            }
            if (g_repairNew) {
                repairPkt = g_repairPacket;
                hasRepair = true;
                g_repairNew = false;
            }
            if (g_outboundInputRequestNew) {
                inputRequestPkt = g_outboundInputRequest;
                hasInputRequest = true;
                g_outboundInputRequestNew = false;
            }
            if (g_outboundValid &&
                (g_outboundNew ||
                 outboundNowMs - g_outboundLastSendMs >= INPUT_RESEND_INTERVAL_MS))
            {
                outPkt = g_outboundPacket;
                hasNewOutbound = true;
                g_outboundNew = false;
                g_outboundLastSendMs = outboundNowMs;
                // Where the game's frame clock stands as this copy leaves. A
                // game held up waiting for input stays at the end of its frame.
                if ((outPkt.flags & INPUT_FLAG_REAL) && g_frameClockFrame >= 0) {
                    LARGE_INTEGER qpc, frequency;
                    QueryPerformanceCounter(&qpc);
                    QueryPerformanceFrequency(&frequency);
                    int64_t phase = (qpc.QuadPart - g_frameClockStart) * 60 *
                                    INPUT_CLOCK_PHASE_ONE / frequency.QuadPart;
                    if (phase < 0) phase = 0;
                    if (phase > INPUT_CLOCK_PHASE_ONE) phase = INPUT_CLOCK_PHASE_ONE;
                    outPkt.flags = INPUT_FLAG_REAL | INPUT_FLAG_CLOCK |
                        (static_cast<uint32_t>(phase) << INPUT_CLOCK_PHASE_SHIFT) |
                        (static_cast<uint32_t>(g_frameClockFrame) << INPUT_CLOCK_FRAME_SHIFT);
                }
            }
        }

        // Update RTT history for average calculation
        Netplay_UpdateRTTHistory(now);

        // A suggestion is only worth anything early: it goes first.
        if (hasSuggestion && g_peer) {
            ENetPacket* packet = enet_packet_create(
                &suggestionPkt, sizeof(InputSuggestionPacket), ENET_PACKET_FLAG_UNSEQUENCED);
            if (enet_peer_send(g_peer, 0, packet) != 0) enet_packet_destroy(packet);
            enet_host_flush(g_host);
        }

        // Input repair: older input first, so the newest packet lands on it.
        if (hasRepair && g_peer) {
            ENetPacket* packet = enet_packet_create(
                &repairPkt, sizeof(InputPacket), ENET_PACKET_FLAG_UNSEQUENCED);
            if (enet_peer_send(g_peer, 0, packet) != 0) enet_packet_destroy(packet);
            enet_host_flush(g_host);
        }
        if (hasInputRequest && g_peer) {
            ENetPacket* packet = enet_packet_create(
                &inputRequestPkt, sizeof(InputRequestPacket), ENET_PACKET_FLAG_UNSEQUENCED);
            if (enet_peer_send(g_peer, 0, packet) != 0) enet_packet_destroy(packet);
            enet_host_flush(g_host);
        }

        if (hasNewOutbound && g_peer)
        {
            ENetPacket* packet = enet_packet_create(
                &outPkt, sizeof(InputPacket), ENET_PACKET_FLAG_UNSEQUENCED
            );
            if (enet_peer_send(g_peer, 0, packet) != 0) {
                enet_packet_destroy(packet);
            }
            enet_host_flush(g_host);
        }

        // --- Send delay/rollback control packet (if a new value is pending) ---
        bool hasNewDelay = false;
        bool hasNewRollback = false;
        int32_t delayVal = -1;
        int32_t delayFrame = -1;
        int32_t rollbackVal = -1;
        int32_t rollbackFrame = -1;
        {
            ScopedCS lock(g_delayCS);
            if (g_outboundDelayNew) {
                delayVal    = g_outboundDelay;
                delayFrame  = g_outboundDelayFrame;
                hasNewDelay = true;
                g_outboundDelayNew = false;
            }
            if (g_outboundRollbackNew) {
                rollbackVal = g_outboundRollback;
                rollbackFrame = g_outboundRollbackFrame;
                hasNewRollback = true;
                g_outboundRollbackNew = false;
            }
        }

        if (hasNewDelay && g_peer)
        {
            DelayPacket dp;
            dp.type           = PACKET_DELAY;
            dp.delay          = delayVal;
            dp.rollbackFrames = -1;
            dp.effective_frame = delayFrame;
            ENetPacket* packet = enet_packet_create(
                &dp, sizeof(DelayPacket), ENET_PACKET_FLAG_RELIABLE
            );
            if (enet_peer_send(g_peer, 0, packet) != 0) {
                enet_packet_destroy(packet);
            }
            enet_host_flush(g_host);
        }

        if (hasNewRollback && g_peer)
        {
            DelayPacket dp;
            dp.type = PACKET_DELAY;
            dp.delay = -1;
            dp.rollbackFrames = rollbackVal;
            dp.effective_frame = rollbackFrame;
            ENetPacket* packet = enet_packet_create(
                &dp, sizeof(DelayPacket), ENET_PACKET_FLAG_RELIABLE
            );
            if (enet_peer_send(g_peer, 0, packet) != 0) {
                enet_packet_destroy(packet);
            }
            enet_host_flush(g_host);
        }

        bool hasLaunchTraining = false;
        LaunchTrainingPacket launchTraining = {};
        {
            ScopedCS lock(g_launchTrainingCS);
            if (g_outboundLaunchTrainingNew)
            {
                launchTraining = g_outboundLaunchTraining;
                hasLaunchTraining = true;
                g_outboundLaunchTrainingNew = false;
            }
        }
        if (hasLaunchTraining && g_peer)
        {
            ENetPacket* packet = enet_packet_create(
                &launchTraining, sizeof(launchTraining), ENET_PACKET_FLAG_RELIABLE);
            if (enet_peer_send(g_peer, 0, packet) != 0)
                enet_packet_destroy(packet);
            enet_host_flush(g_host);
        }

        bool hasBattleReady = false;
        BattleReadyPacket readyPkt = {};
        {
            ScopedCS lock(g_battleReadyCS);
            if (g_outboundBattleReadyNew)
            {
                readyPkt = g_outboundBattleReady;
                hasBattleReady = true;
                g_outboundBattleReadyNew = false;
            }
        }
        if (hasBattleReady && g_peer)
        {
            ENetPacket* packet = enet_packet_create(
                &readyPkt, sizeof(BattleReadyPacket), ENET_PACKET_FLAG_RELIABLE
            );
            int sendResult = packet ? enet_peer_send(g_peer, 0, packet) : -1;
            const int peerState = (int)g_peer->state;
            if (!g_readyTxDiagValid ||
                g_readyTxDiagGeneration != readyPkt.generation ||
                g_readyTxDiagFlags != readyPkt.flags ||
                g_readyTxDiagSeed != readyPkt.round_seed ||
                g_readyTxDiagOpeningMember != readyPkt.opening_member ||
                g_readyTxDiagResult != sendResult ||
                g_readyTxDiagPeerState != peerState) {
                g_readyTrace.Note(true, readyPkt.generation, readyPkt.flags, readyPkt.round_seed,
                                  readyPkt.opening_member);
                if (sendResult != 0)
                    HookLog("Netplay: BattleReady TX gen=%u flags=0x%X seed=0x%08X "
                            "opening=%u result=%d peerState=%d\n",
                            readyPkt.generation, readyPkt.flags, readyPkt.round_seed,
                            readyPkt.opening_member, sendResult, peerState);
            }
            g_readyTxDiagValid = true;
            g_readyTxDiagGeneration = readyPkt.generation;
            g_readyTxDiagFlags = readyPkt.flags;
            g_readyTxDiagSeed = readyPkt.round_seed;
            g_readyTxDiagOpeningMember = readyPkt.opening_member;
            g_readyTxDiagResult = sendResult;
            g_readyTxDiagPeerState = peerState;
            if (sendResult != 0 && packet) {
                enet_packet_destroy(packet);
            }
            enet_host_flush(g_host);
        }
        else if (hasBattleReady)
        {
            if (!g_readyTxDiagValid || g_readyTxDiagGeneration != readyPkt.generation ||
                g_readyTxDiagFlags != readyPkt.flags || g_readyTxDiagPeerState != -1) {
                HookLog("Netplay: BattleReady TX dropped gen=%u flags=0x%X "
                        "because peer is null\n",
                        readyPkt.generation, readyPkt.flags);
            }
            g_readyTxDiagValid = true;
            g_readyTxDiagGeneration = readyPkt.generation;
            g_readyTxDiagFlags = readyPkt.flags;
            g_readyTxDiagSeed = readyPkt.round_seed;
            g_readyTxDiagOpeningMember = readyPkt.opening_member;
            g_readyTxDiagResult = -1;
            g_readyTxDiagPeerState = -1;
        }

        if (g_readyTrace.changed && GetTickCount64() - g_readyTrace.changed >= kReadyTraceQuietMs)
            g_readyTrace.Write();

        // --- Send desync screen control packet ---
        bool hasDesync = false;
        DesyncPacket desyncPkt = {};
        {
            ScopedCS lock(g_desyncCS);
            if (g_outboundDesyncNew)
            {
                desyncPkt = g_outboundDesync;
                hasDesync = true;
                g_outboundDesyncNew = false;
            }
        }
        if (hasDesync && g_peer)
        {
            ENetPacket* packet = enet_packet_create(
                &desyncPkt, sizeof(DesyncPacket), ENET_PACKET_FLAG_RELIABLE
            );
            if (enet_peer_send(g_peer, 0, packet) != 0)
                enet_packet_destroy(packet);
            enet_host_flush(g_host);
        }

        bool hasRestart = false;
        RestartMatchPacket restartPkt = {};
        {
            ScopedCS lock(g_restartCS);
            if (g_outboundRestartNew)
            {
                restartPkt = g_outboundRestart;
                hasRestart = true;
                g_outboundRestartNew = false;
            }
        }
        if (hasRestart && g_peer)
        {
            ENetPacket* packet = enet_packet_create(
                &restartPkt, sizeof(RestartMatchPacket), ENET_PACKET_FLAG_RELIABLE
            );
            if (enet_peer_send(g_peer, 0, packet) != 0)
                enet_packet_destroy(packet);
            enet_host_flush(g_host);
        }

        bool hasSnapDump = false;
        SnapDumpPacket snapDumpPacket = {};
        {
            ScopedCS lock(g_snapDumpCS);
            if (g_outboundSnapDumpNew)
            {
                snapDumpPacket = g_outboundSnapDump;
                hasSnapDump = true;
                g_outboundSnapDumpNew = false;
            }
        }
        if (hasSnapDump && g_peer && DualTrainingControlPacketsAllowed())
        {
            ENetPacket* packet = enet_packet_create(
                &snapDumpPacket, sizeof(SnapDumpPacket), ENET_PACKET_FLAG_RELIABLE
            );
            if (enet_peer_send(g_peer, 0, packet) != 0)
                enet_packet_destroy(packet);
            enet_host_flush(g_host);
        }

        bool hasAutoTestStart = false;
        AutoTestStartPacket autoTestStart = {};
        {
            ScopedCS lock(g_autoTestStartCS);
            if (g_outboundAutoTestStartNew)
            {
                autoTestStart = g_outboundAutoTestStart;
                hasAutoTestStart = true;
                g_outboundAutoTestStartNew = false;
            }
        }
        if (hasAutoTestStart && g_peer)
        {
            ENetPacket* packet = enet_packet_create(
                &autoTestStart, sizeof(autoTestStart), ENET_PACKET_FLAG_RELIABLE);
            if (enet_peer_send(g_peer, 0, packet) != 0)
                enet_packet_destroy(packet);
            enet_host_flush(g_host);
        }

        bool hasAutoTestComplete = false;
        {
            ScopedCS lock(g_autoTestCompleteCS);
            hasAutoTestComplete = g_outboundAutoTestComplete;
            g_outboundAutoTestComplete = false;
        }
        if (hasAutoTestComplete && g_peer)
        {
            AutoTestCompletePacket complete = {PACKET_AUTOTEST_COMPLETE};
            ENetPacket* packet = enet_packet_create(
                &complete, sizeof(complete), ENET_PACKET_FLAG_RELIABLE);
            if (enet_peer_send(g_peer, 0, packet) != 0)
                enet_packet_destroy(packet);
            enet_host_flush(g_host);
        }

        AutoTestFramePacket autoTestFrame = {};
        bool hasAutoTestFrame = false;
        {
            ScopedCS lock(g_autoTestFrameCS);
            if (g_outboundAutoTestFrameCount != 0)
            {
                autoTestFrame = g_outboundAutoTestFrames[g_outboundAutoTestFrameHead];
                g_outboundAutoTestFrameHead =
                    (g_outboundAutoTestFrameHead + 1) % MAX_AUTOTEST_FRAME_PACKETS;
                --g_outboundAutoTestFrameCount;
                hasAutoTestFrame = true;
            }
        }
        if (hasAutoTestFrame && g_peer)
        {
            ENetPacket* packet = enet_packet_create(
                &autoTestFrame, sizeof(autoTestFrame), ENET_PACKET_FLAG_RELIABLE);
            if (enet_peer_send(g_peer, 0, packet) != 0)
                enet_packet_destroy(packet);
            enet_host_flush(g_host);
        }

        ExtensionPacket extension = {};
        bool hasExtension = false;
        {
            ScopedCS lock(g_extensionCS);
            if (g_outboundExtensionCount != 0)
            {
                extension = g_outboundExtension[g_outboundExtensionHead];
                g_outboundExtensionHead =
                    (g_outboundExtensionHead + 1) % MAX_EXTENSION_PACKETS;
                --g_outboundExtensionCount;
                hasExtension = true;
            }
        }
        if (hasExtension && g_peer)
        {
            ENetPacket* packet = enet_packet_create(
                extension.data, extension.size, extension.reliable ? ENET_PACKET_FLAG_RELIABLE : 0);
            if (enet_peer_send(g_peer, 0, packet) != 0)
                enet_packet_destroy(packet);
            enet_host_flush(g_host);
        }

        // --- Service the host ---
        if (g_host)
        {
            if (g_eventDrivenService) {
                WSANETWORKEVENTS events{};
                WSAEnumNetworkEvents(g_host->socket, g_socketWake, &events);
            }
            ENetEvent event;
            while (enet_host_service(g_host, &event, g_eventDrivenService ? 0 : 1) > 0)
            {
                if (event.type == ENET_EVENT_TYPE_RECEIVE)
                {
                    if (event.packet->dataLength >= 4)
                    {
                        // Count all protocol packets. The old counter only
                        // counted input packets, making a working startup
                        // handshake look like a completely idle connection.
                        g_recvCount++;
                        uint32_t pktType = *(uint32_t*)event.packet->data;
                        switch (pktType)
                        {
                            case PACKET_LAUNCH_TRAINING:
                                if (event.packet->dataLength >= sizeof(LaunchTrainingPacket))
                                {
                                    const LaunchTrainingPacket* packet =
                                        (const LaunchTrainingPacket*)event.packet->data;
                                    if (packet->autoJump[0] <= 1 &&
                                        packet->autoJump[1] <= 1 &&
                                        packet->simpleMode[0] <= 1 &&
                                        packet->simpleMode[1] <= 1 &&
                                        packet->autoJumpValidMask <= 3 &&
                                        packet->voiceValidMask <= 3)
                                    {
                                        bool validVoice = true;
                                        for (int team = 0; team < 2; ++team) {
                                            for (int member = 0; member < 3; ++member) {
                                                if (packet->voiceLanguage[team][member] > 1)
                                                    validVoice = false;
                                            }
                                        }
                                        if (!validVoice)
                                            break;
                                        ScopedCS lock(g_launchTrainingCS);
                                        g_inboundLaunchTraining = *packet;
                                        g_inboundLaunchTrainingNew = true;
                                    }
                                }
                                break;
                            case PACKET_INPUT:
                                if (event.packet->dataLength >= sizeof(InputPacket))
                                {
                                    const InputPacket* inPkt = (const InputPacket*)event.packet->data;
                                    {
                                        ScopedCS lock(g_inboundCS);
                                        if (g_inboundCount == MAX_INBOUND_PACKETS)
                                        {
                                            g_inboundHead = (g_inboundHead + 1) % MAX_INBOUND_PACKETS;
                                            --g_inboundCount;
                                        }
                                        size_t tail = (g_inboundHead + g_inboundCount) % MAX_INBOUND_PACKETS;
                                        g_inboundQueue[tail] = *inPkt;
                                        LARGE_INTEGER arrival;
                                        QueryPerformanceCounter(&arrival);
                                        g_inboundArrival[tail] = arrival.QuadPart;
                                        ++g_inboundCount;
                                    }
                                }
                                break;

                            case PACKET_DELAY:
                                if (event.packet->dataLength >= sizeof(DelayPacket))
                                {
                                    const DelayPacket* dp = (const DelayPacket*)event.packet->data;
                                    {
                                        ScopedCS lock(g_delayCS);
                                        if (dp->delay >= 0) {
                                            g_inboundDelay = dp->delay;
                                            g_inboundDelayFrame = dp->effective_frame;
                                            g_inboundDelayNew = true;
                                        }
                                        if (dp->rollbackFrames >= 0) {
                                            g_inboundRollback = dp->rollbackFrames;
                                            g_inboundRollbackFrame = dp->effective_frame;
                                            g_inboundRollbackNew = true;
                                        }
                                    }
                                }
                                break;

                            case PACKET_BATTLE_READY:
                                if (event.packet->dataLength >= sizeof(BattleReadyPacket))
                                {
                                    const BattleReadyPacket* brp = (const BattleReadyPacket*)event.packet->data;
                                    if (!g_readyRxDiagValid ||
                                        g_readyRxDiagGeneration != brp->generation ||
                                        g_readyRxDiagFlags != brp->flags ||
                                        g_readyRxDiagSeed != brp->round_seed ||
                                        g_readyRxDiagOpeningMember != brp->opening_member) {
                                        g_readyTrace.Note(false, brp->generation, brp->flags,
                                                          brp->round_seed, brp->opening_member);
                                    }
                                    g_readyRxDiagValid = true;
                                    g_readyRxDiagGeneration = brp->generation;
                                    g_readyRxDiagFlags = brp->flags;
                                    g_readyRxDiagSeed = brp->round_seed;
                                    g_readyRxDiagOpeningMember = brp->opening_member;
                                    ScopedCS lock(g_battleReadyCS);
                                    g_inboundBattleReady = *brp;
                                    g_inboundBattleReadyNew = true;
                                }
                                break;

                            case PACKET_DESYNC:
                                if (event.packet->dataLength >= sizeof(DesyncPacket))
                                {
                                    const DesyncPacket* dp = (const DesyncPacket*)event.packet->data;
                                    if (dp->action == DESYNC_TRIGGER || dp->action == DESYNC_UNPAUSE)
                                    {
                                        ScopedCS lock(g_desyncCS);
                                        g_inboundDesync = *dp;
                                        g_inboundDesyncNew = true;
                                    }
                                }
                                break;

                            case PACKET_RESTART_MATCH:
                                if (event.packet->dataLength >= sizeof(RestartMatchPacket))
                                {
                                    const RestartMatchPacket* rp =
                                        (const RestartMatchPacket*)event.packet->data;
                                    ScopedCS lock(g_restartCS);
                                    g_inboundRestart = *rp;
                                    g_inboundRestartNew = true;
                                }
                                break;

                            case PACKET_INPUT_SUGGESTION:
                                if (event.packet->dataLength >= sizeof(InputSuggestionPacket))
                                {
                                    const InputSuggestionPacket* suggestion =
                                        (const InputSuggestionPacket*)event.packet->data;
                                    ScopedCS lock(g_outboundCS);
                                    // Unsequenced packets can overtake one another.
                                    if (!g_inboundSuggestionSeen ||
                                        (int32_t)(suggestion->sequence -
                                                  g_inboundSuggestion.sequence) > 0) {
                                        g_inboundSuggestion = *suggestion;
                                        g_inboundSuggestionNew = true;
                                        g_inboundSuggestionSeen = true;
                                    }
                                }
                                break;

                            case PACKET_INPUT_REQUEST:
                                if (event.packet->dataLength >= sizeof(InputRequestPacket))
                                {
                                    ScopedCS lock(g_outboundCS);
                                    g_inboundInputRequest =
                                        *(const InputRequestPacket*)event.packet->data;
                                    g_inboundInputRequestNew = true;
                                }
                                break;

                            case PACKET_SNAPDUMP:
                                if (DualTrainingControlPacketsAllowed() &&
                                    event.packet->dataLength >= sizeof(SnapDumpPacket))
                                {
                                    const SnapDumpPacket* packet =
                                        (const SnapDumpPacket*)event.packet->data;
                                    ScopedCS lock(g_snapDumpCS);
                                    g_inboundSnapDump = *packet;
                                    g_inboundSnapDump.timestamp[
                                        sizeof(g_inboundSnapDump.timestamp) - 1] = '\0';
                                    g_inboundSnapDumpNew = true;
                                }
                                break;

                            case PACKET_AUTOTEST_START:
                                if (DualTrainingControlPacketsAllowed() &&
                                    event.packet->dataLength >= sizeof(AutoTestStartPacket))
                                {
                                    const AutoTestStartPacket* asp =
                                        (const AutoTestStartPacket*)event.packet->data;
                                    ScopedCS lock(g_autoTestStartCS);
                                    g_inboundAutoTestStart = *asp;
                                    g_inboundAutoTestStart.move_name[
                                        sizeof(g_inboundAutoTestStart.move_name) - 1] = '\0';
                                    g_inboundAutoTestStartNew = true;
                                }
                                break;

                            case PACKET_AUTOTEST_FRAME:
                                if (DualTrainingControlPacketsAllowed() &&
                                    event.packet->dataLength >= sizeof(AutoTestFramePacket))
                                {
                                    const AutoTestFramePacket* afp =
                                        (const AutoTestFramePacket*)event.packet->data;
                                    ScopedCS lock(g_autoTestFrameCS);
                                    if (g_inboundAutoTestFrameCount == MAX_AUTOTEST_FRAME_PACKETS)
                                    {
                                        g_inboundAutoTestFrameHead =
                                            (g_inboundAutoTestFrameHead + 1) % MAX_AUTOTEST_FRAME_PACKETS;
                                        --g_inboundAutoTestFrameCount;
                                    }
                                    size_t tail = (g_inboundAutoTestFrameHead +
                                                   g_inboundAutoTestFrameCount) %
                                                  MAX_AUTOTEST_FRAME_PACKETS;
                                    g_inboundAutoTestFrames[tail] = *afp;
                                    ++g_inboundAutoTestFrameCount;
                                }
                                break;

                            case PACKET_AUTOTEST_COMPLETE:
                                if (DualTrainingControlPacketsAllowed() &&
                                    event.packet->dataLength >= sizeof(AutoTestCompletePacket))
                                {
                                    ScopedCS lock(g_autoTestCompleteCS);
                                    g_inboundAutoTestComplete = true;
                                }
                                break;
                            case PACKET_PLAYER_DISCONNECT:
                                if (event.packet->dataLength >= sizeof(PlayerDisconnectPacket))
                                {
                                    HookLog("Netplay: Remote player sent disconnect notice\n");
                                    g_peerLeftByChoice = true;
                                    MarkPeerDisconnected(event.peer, true);
                                }
                                break;
                            case PACKET_EXTENSION:
                            case PACKET_BENCHMARK:
                                if (event.packet->dataLength <= MAX_EXTENSION_PACKET_SIZE)
                                {
                                    ScopedCS lock(g_extensionCS);
                                    if (g_inboundExtensionCount == MAX_EXTENSION_PACKETS)
                                    {
                                        g_inboundExtensionHead =
                                            (g_inboundExtensionHead + 1) % MAX_EXTENSION_PACKETS;
                                        --g_inboundExtensionCount;
                                    }
                                    size_t tail = (g_inboundExtensionHead +
                                                   g_inboundExtensionCount) %
                                                  MAX_EXTENSION_PACKETS;
                                    g_inboundExtension[tail].size = event.packet->dataLength;
                                    std::memcpy(g_inboundExtension[tail].data,
                                                event.packet->data,
                                                event.packet->dataLength);
                                    ++g_inboundExtensionCount;
                                    g_inboundExtensionPending.store(true, std::memory_order_relaxed);
                                }
                                break;
                        }
                    }
                    enet_packet_destroy(event.packet);
                }
                else if (event.type == ENET_EVENT_TYPE_DISCONNECT)
                {
                    HookLog("Netplay: Remote peer disconnected\n");
                    MarkPeerDisconnected(event.peer, false);
                }
                else if (event.type == ENET_EVENT_TYPE_CONNECT)
                {
                    HookLog("Netplay: Late CONNECT event\n");
                    event.peer->data = (void*)"connected";
                }
            }
        }
        if (g_running && g_eventDrivenService) {
            HANDLE events[] = {g_outboundWake, g_socketWake};
            // Wake on fresh local input OR incoming traffic; timeout retains
            // ENet maintenance and the existing independent history retransmit.
            WaitForMultipleObjects(2, events, FALSE, 1);
        }
    }

    HookLog("Netplay: Service thread exiting\n");
    return 0;
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
void Netplay_DisablePacketThrottle(ENetPeer* peer)
{
    if (!peer)
        return;
    // With no deceleration the throttle stays at its limit, so nothing is
    // dropped before the socket. ENet forwards the setting to the remote peer.
    enet_peer_throttle_configure(peer, ENET_PEER_PACKET_THROTTLE_INTERVAL,
                                 ENET_PEER_PACKET_THROTTLE_ACCELERATION, 0);
    peer->packetThrottle = peer->packetThrottleLimit;
}

void Netplay_ConfigureHostLimits(ENetHost* host)
{
    if (!host)
        return;
    host->maximumPacketSize = NET_MAX_PACKET_SIZE;
    host->maximumWaitingData = NET_MAX_WAITING_DATA;
}

// The packet exchange queues: created with a session, destroyed with it.
static void InitializeQueues()
{
    // Initialize critical sections (once)
    if (!g_csInitialized)
    {
        InitializeCriticalSection(&g_outboundCS);
        InitializeCriticalSection(&g_inboundCS);
        InitializeCriticalSection(&g_delayCS);
        InitializeCriticalSection(&g_battleReadyCS);
        InitializeCriticalSection(&g_launchTrainingCS);
        InitializeCriticalSection(&g_desyncCS);
        InitializeCriticalSection(&g_restartCS);
        InitializeCriticalSection(&g_snapDumpCS);
        InitializeCriticalSection(&g_autoTestStartCS);
        InitializeCriticalSection(&g_autoTestFrameCS);
        InitializeCriticalSection(&g_autoTestCompleteCS);
        InitializeCriticalSection(&g_extensionCS);

        g_outboundDelayNew = false;
        g_inboundDelayNew = false;
        g_outboundBattleReadyNew = false;
        g_inboundBattleReadyNew = false;
        g_outboundLaunchTrainingNew = false;
        g_inboundLaunchTrainingNew = false;
        g_outboundDesyncNew = false;
        g_inboundDesyncNew = false;
        g_outboundRestartNew = false;
        g_inboundRestartNew = false;
        g_outboundSnapDumpNew = false;
        g_inboundSnapDumpNew = false;
        g_outboundAutoTestStartNew = false;
        g_inboundAutoTestStartNew = false;
        g_outboundAutoTestFrameHead = 0;
        g_outboundAutoTestFrameCount = 0;
        g_inboundAutoTestFrameHead = 0;
        g_inboundAutoTestFrameCount = 0;
        g_outboundAutoTestComplete = false;
        g_inboundAutoTestComplete = false;
        g_outboundExtensionHead = 0;
        g_outboundExtensionCount = 0;
        g_inboundExtensionHead = 0;
        g_inboundExtensionCount = 0;
        g_inboundExtensionPending.store(false, std::memory_order_relaxed);
        std::memset(&g_outboundPacket, 0, sizeof(InputPacket));
        g_csInitialized = true;
    }
}

static bool g_spectatorSession = false;

void Netplay_Init(ENetHost* host, ENetPeer* peer)
{
    if (g_running || g_serviceThread)
    {
        HookLog("Netplay: Init ignored because service thread is already running\n");
        return;
    }

    g_host   = host;
    g_peer   = peer;
    g_active = (host != nullptr && peer != nullptr);

    if (!g_active)
    {
        HookLog("Netplay: Init called but host/peer not ready — disabled\n");
        return;
    }

    InitializeQueues();

    {
        ScopedCS lock(g_inboundCS);
        g_inboundHead = 0;
        g_inboundCount = 0;
    }

    {
        ScopedCS lock(g_outboundCS);
        g_outboundPacket = {};
        g_outboundNew = false;
        g_outboundValid = false;
        g_outboundLastSendMs = 0;
        g_frameClockFrame = -1;
        g_repairNew = false;
        g_outboundInputRequestNew = false;
        g_inboundInputRequestNew = false;
        g_outboundSuggestionNew = false;
        g_inboundSuggestionNew = false;
        g_inboundSuggestionSeen = false;
    }

    g_recvCount = 0;
    g_lastRecv = 0;
    g_readyTxDiagValid = false;
    g_readyRxDiagValid = false;
    g_peerDisconnected = false;
    g_requestedTimeoutMs = 0;
    g_playerDisconnectRequested = false;
    g_playerDisconnectSent = false;
    g_playerDisconnectSendSucceeded = false;
    g_playerDisconnectNotice = false;
    g_peerLeftByChoice = false;

    std::memset(g_rttHistory, 0, sizeof(g_rttHistory));
    g_avgRttHistoryIndex = 0;
    g_rttHistoryCount = 0;
    g_rttHistorySum = 0;
    g_lastRttSampleTick = 0;
    g_rtt = 0;
    g_averageRtt = 0;
    g_packetLoss = -1.0f;

    // The service thread has not started yet, so this thread still owns the peer.
    Netplay_DisablePacketThrottle(g_peer);

    // Reset internal player pad ring buffers
    Controller_ResetBuffers();

    if (!g_outboundWake)
        g_outboundWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (g_socketWake == WSA_INVALID_EVENT)
        g_socketWake = WSACreateEvent();
    if (g_outboundWake)
        ResetEvent(g_outboundWake);
    g_eventDrivenService = g_outboundWake && g_socketWake != WSA_INVALID_EVENT &&
        WSAEventSelect(g_host->socket, g_socketWake, FD_READ) == 0;
    HookLog("Netplay: input/socket wakeups %s\n", g_eventDrivenService ? "enabled" : "unavailable; using service polling");

    g_matchIdLocal = g_matchIdPeer = 0;
    g_matchIdSent = g_matchIdLogged = false;

    g_running = true;
    g_serviceThread = CreateThread(nullptr, 0, Netplay_ServiceThread, nullptr, 0, nullptr);
    if (g_serviceThread)
    {
        HookLog("Netplay: Initialized, service thread running\n");

        // Controller sends its forced-zero startup history from normal frame
        // boundaries. This primes delay-mode confirmation without a synthetic
        // packet from the pre-battle frame epoch.
    }
    else
    {
        HookLog("Netplay: Failed to create service thread\n");
        g_running = false;
        g_active  = false;
    }
}

// A spectator's session has no peer and no service thread: everything the
// game asks of netplay is answered from the spectate log (spectate.cpp), and
// whatever it "sends" simply stays in the queues.
void Netplay_InitSpectator()
{
    if (g_running || g_serviceThread)
    {
        HookLog("Netplay: spectator session ignored; a session is already running\n");
        return;
    }
    g_host = nullptr;
    g_peer = nullptr;
    InitializeQueues();
    {
        ScopedCS lock(g_inboundCS);
        g_inboundHead = 0;
        g_inboundCount = 0;
    }
    {
        ScopedCS lock(g_outboundCS);
        g_outboundPacket = {};
        g_outboundNew = false;
        g_outboundValid = false;
        g_outboundLastSendMs = 0;
        g_frameClockFrame = -1;
        g_repairNew = false;
        g_outboundInputRequestNew = false;
        g_inboundInputRequestNew = false;
        g_outboundSuggestionNew = false;
        g_inboundSuggestionNew = false;
        g_inboundSuggestionSeen = false;
    }
    g_peerDisconnected = false;
    g_playerDisconnectRequested = false;
    g_playerDisconnectNotice = false;
    g_peerLeftByChoice = false;
    g_rtt = 0;
    g_averageRtt = 0;
    g_packetLoss = -1.0f;
    Controller_ResetBuffers();
    g_spectatorSession = true;
    g_active = true;
    g_running = true;
    HookLog("Netplay: spectator session started\n");
}

bool Netplay_IsSpectator()
{
    return g_spectatorSession && g_running.load();
}

void Netplay_SetTimeout(uint32_t timeoutMs)
{
    if (g_active && timeoutMs != 0)
        g_requestedTimeoutMs = timeoutMs;
}

void Netplay_SendPacket(const InputPacket& pkt)
{
    {
        ScopedCS lock(g_outboundCS);
        InputPacket next = pkt;
        // An early history publication must not discard a pending frame-end checksum.
        if (g_outboundNew && g_outboundValid && next.checksum_frame == 0xFFFFFFFFu &&
            next.battle_generation == g_outboundPacket.battle_generation) {
            next.checksum_frame = g_outboundPacket.checksum_frame;
            next.checksum = g_outboundPacket.checksum;
        }
        g_outboundPacket = next;
        g_outboundNew = true;
        g_outboundValid = true;
    }
    if (g_outboundWake)
        SetEvent(g_outboundWake);
}

void Netplay_SendInputRequest(uint32_t generation, int32_t firstFrame)
{
    {
        ScopedCS lock(g_outboundCS);
        g_outboundInputRequest.type = PACKET_INPUT_REQUEST;
        g_outboundInputRequest.battle_generation = generation;
        g_outboundInputRequest.first_frame = firstFrame;
        g_outboundInputRequestNew = true;
    }
    if (g_outboundWake) SetEvent(g_outboundWake);
}

bool Netplay_TakeInputRequest(uint32_t* generation, int32_t* firstFrame)
{
    ScopedCS lock(g_outboundCS);
    if (!g_inboundInputRequestNew) return false;
    g_inboundInputRequestNew = false;
    *generation = g_inboundInputRequest.battle_generation;
    *firstFrame = g_inboundInputRequest.first_frame;
    return true;
}

void Netplay_SendInputSuggestion(uint32_t generation, int32_t targetFrame, uint32_t input)
{
    // Called from the controller poller, which runs whether or not a session does.
    if (!g_csInitialized || !g_running.load(std::memory_order_relaxed) || g_spectatorSession)
        return;
    {
        ScopedCS lock(g_outboundCS);
        g_outboundSuggestion.type = PACKET_INPUT_SUGGESTION;
        g_outboundSuggestion.battle_generation = generation;
        g_outboundSuggestion.target_frame = targetFrame;
        g_outboundSuggestion.input = input;
        g_outboundSuggestion.sequence = ++g_suggestionSequence;
        g_outboundSuggestionNew = true;
    }
    if (g_outboundWake) SetEvent(g_outboundWake);
}

bool Netplay_TakeInputSuggestion(InputSuggestionPacket* packet)
{
    ScopedCS lock(g_outboundCS);
    if (!g_inboundSuggestionNew) return false;
    g_inboundSuggestionNew = false;
    *packet = g_inboundSuggestion;
    return true;
}

void Netplay_SendRepairPacket(const InputPacket& pkt)
{
    {
        ScopedCS lock(g_outboundCS);
        g_repairPacket = pkt;
        g_repairNew = true;
    }
    if (g_outboundWake) SetEvent(g_outboundWake);
}

void Netplay_SetFrameClock(int32_t frame, int64_t startQpc)
{
    ScopedCS lock(g_outboundCS);
    g_frameClockFrame = frame;
    g_frameClockStart = startQpc;
}

bool Netplay_GetInboundPacket(InputPacket& outPkt, int64_t* arrivalQpc)
{
    ScopedCS lock(g_inboundCS);
    if (g_inboundCount != 0)
    {
        outPkt = g_inboundQueue[g_inboundHead];
        if (arrivalQpc) *arrivalQpc = g_inboundArrival[g_inboundHead];
        g_inboundHead = (g_inboundHead + 1) % MAX_INBOUND_PACKETS;
        --g_inboundCount;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Delay + rollback control — sent together to keep both peers in sync.
// ---------------------------------------------------------------------------
void Netplay_SendDelay(int32_t delay, int32_t effectiveFrame)
{
    ScopedCS lock(g_delayCS);
    g_outboundDelay = delay;
    g_outboundDelayFrame = effectiveFrame;
    g_outboundDelayNew = true;
}

void Netplay_SendRollback(int32_t rollbackFrames, int32_t effectiveFrame)
{
    ScopedCS lock(g_delayCS);
    g_outboundRollback = rollbackFrames;
    g_outboundRollbackFrame = effectiveFrame;
    g_outboundRollbackNew = true;
}

bool Netplay_GetInboundDelay(int32_t& outDelay, int32_t& outEffectiveFrame)
{
    ScopedCS lock(g_delayCS);
    if (g_inboundDelayNew)
    {
        outDelay = g_inboundDelay;
        outEffectiveFrame = g_inboundDelayFrame;
        g_inboundDelayNew = false;
        return true;
    }
    return false;
}

bool Netplay_GetInboundRollback(int32_t& outRollback, int32_t& outEffectiveFrame)
{
    ScopedCS lock(g_delayCS);
    if (g_inboundRollbackNew)
    {
        outRollback = g_inboundRollback;
        outEffectiveFrame = g_inboundRollbackFrame;
        g_inboundRollbackNew = false;
        return true;
    }
    return false;
}

void Netplay_SendLaunchTrainingSettings(const LaunchTrainingPacket& packet)
{
    if (!g_active || !g_csInitialized)
        return;
    ScopedCS lock(g_launchTrainingCS);
    g_outboundLaunchTraining = packet;
    g_outboundLaunchTraining.type = PACKET_LAUNCH_TRAINING;
    g_outboundLaunchTrainingNew = true;
}

bool Netplay_GetInboundLaunchTrainingSettings(LaunchTrainingPacket& outPacket)
{
    if (!g_active || !g_csInitialized)
        return false;
    ScopedCS lock(g_launchTrainingCS);
    if (!g_inboundLaunchTrainingNew)
        return false;
    outPacket = g_inboundLaunchTraining;
    g_inboundLaunchTrainingNew = false;
    return true;
}

void Netplay_SendSnapDump(int32_t frame, const char* timestamp)
{
    if (!DualTrainingControlPacketsAllowed())
        return;

    ScopedCS lock(g_snapDumpCS);
    g_outboundSnapDump = {};
    g_outboundSnapDump.type = PACKET_SNAPDUMP;
    g_outboundSnapDump.frame = frame;
    if (timestamp)
        strncpy(g_outboundSnapDump.timestamp, timestamp,
                sizeof(g_outboundSnapDump.timestamp) - 1);
    g_outboundSnapDumpNew = true;
}

bool Netplay_GetInboundSnapDump(int32_t& outFrame, char* timestamp,
                                size_t timestampSize)
{
    if (!g_active || !g_csInitialized || !timestamp || timestampSize == 0)
        return false;

    ScopedCS lock(g_snapDumpCS);
    if (!DualTrainingControlPacketsAllowed())
    {
        g_inboundSnapDumpNew = false;
        return false;
    }
    if (!g_inboundSnapDumpNew)
        return false;
    outFrame = g_inboundSnapDump.frame;
    strncpy(timestamp, g_inboundSnapDump.timestamp, timestampSize - 1);
    timestamp[timestampSize - 1] = '\0';
    g_inboundSnapDumpNew = false;
    return true;
}

void Netplay_SendAutoTestStart(const AutoTestStartPacket& packet)
{
    if (!DualTrainingControlPacketsAllowed())
        return;
    ScopedCS lock(g_autoTestStartCS);
    g_outboundAutoTestStart = packet;
    g_outboundAutoTestStart.type = PACKET_AUTOTEST_START;
    g_outboundAutoTestStartNew = true;
}

bool Netplay_GetInboundAutoTestStart(AutoTestStartPacket& outPacket)
{
    if (!DualTrainingControlPacketsAllowed() || !g_active || !g_csInitialized)
        return false;
    ScopedCS lock(g_autoTestStartCS);
    if (!g_inboundAutoTestStartNew)
        return false;
    outPacket = g_inboundAutoTestStart;
    g_inboundAutoTestStartNew = false;
    return true;
}

void Netplay_SendAutoTestComplete()
{
    if (!DualTrainingControlPacketsAllowed() || !g_active || !g_csInitialized)
        return;
    ScopedCS lock(g_autoTestCompleteCS);
    g_outboundAutoTestComplete = true;
}

bool Netplay_GetInboundAutoTestComplete()
{
    if (!DualTrainingControlPacketsAllowed() || !g_active || !g_csInitialized)
        return false;
    ScopedCS lock(g_autoTestCompleteCS);
    bool complete = g_inboundAutoTestComplete;
    g_inboundAutoTestComplete = false;
    return complete;
}

void Netplay_SendAutoTestFrame(const AutoTestFramePacket& packet)
{
    if (!DualTrainingControlPacketsAllowed())
        return;
    ScopedCS lock(g_autoTestFrameCS);
    if (g_outboundAutoTestFrameCount == MAX_AUTOTEST_FRAME_PACKETS)
    {
        g_outboundAutoTestFrameHead =
            (g_outboundAutoTestFrameHead + 1) % MAX_AUTOTEST_FRAME_PACKETS;
        --g_outboundAutoTestFrameCount;
    }
    size_t tail = (g_outboundAutoTestFrameHead + g_outboundAutoTestFrameCount) %
                  MAX_AUTOTEST_FRAME_PACKETS;
    g_outboundAutoTestFrames[tail] = packet;
    g_outboundAutoTestFrames[tail].type = PACKET_AUTOTEST_FRAME;
    ++g_outboundAutoTestFrameCount;
}

bool Netplay_GetInboundAutoTestFrame(AutoTestFramePacket& outPacket)
{
    if (!DualTrainingControlPacketsAllowed() || !g_active || !g_csInitialized)
        return false;
    ScopedCS lock(g_autoTestFrameCS);
    if (g_inboundAutoTestFrameCount == 0)
        return false;
    outPacket = g_inboundAutoTestFrames[g_inboundAutoTestFrameHead];
    g_inboundAutoTestFrameHead =
        (g_inboundAutoTestFrameHead + 1) % MAX_AUTOTEST_FRAME_PACKETS;
    --g_inboundAutoTestFrameCount;
    return true;
}

void Netplay_SendBattleReady(uint32_t generation, uint32_t flags, uint32_t roundSeed,
                             uint32_t openingMember)
{
    ScopedCS lock(g_battleReadyCS);
    g_outboundBattleReady.type = PACKET_BATTLE_READY;
    g_outboundBattleReady.generation = generation;
    g_outboundBattleReady.flags = flags;
    g_outboundBattleReady.round_seed = roundSeed;
    g_outboundBattleReady.opening_member = openingMember;
    g_outboundBattleReadyNew = true;
}

bool Netplay_GetInboundBattleReady(uint32_t& outGeneration, uint32_t& outFlags,
                                   uint32_t& outRoundSeed, uint32_t& outOpeningMember)
{
    ScopedCS lock(g_battleReadyCS);
    if (!g_inboundBattleReadyNew)
        return false;
    outGeneration = g_inboundBattleReady.generation;
    outFlags = g_inboundBattleReady.flags;
    outRoundSeed = g_inboundBattleReady.round_seed;
    outOpeningMember = g_inboundBattleReady.opening_member;
    g_inboundBattleReadyNew = false;
    return true;
}

void Netplay_SendDesyncTrigger(int32_t frame, uint32_t localChecksum,
                               uint32_t remoteChecksum)
{
    ScopedCS lock(g_desyncCS);
    g_outboundDesync = {};
    g_outboundDesync.type = PACKET_DESYNC;
    g_outboundDesync.battle_generation = FrameStepper_GetBattleGeneration();
    g_outboundDesync.action = DESYNC_TRIGGER;
    g_outboundDesync.frame = frame;
    g_outboundDesync.localChecksum = localChecksum;
    g_outboundDesync.remoteChecksum = remoteChecksum;
    g_outboundDesyncNew = true;
}

void Netplay_SendDesyncUnpause()
{
    ScopedCS lock(g_desyncCS);
    g_outboundDesync = {};
    g_outboundDesync.type = PACKET_DESYNC;
    g_outboundDesync.battle_generation = FrameStepper_GetBattleGeneration();
    g_outboundDesync.action = DESYNC_UNPAUSE;
    g_outboundDesyncNew = true;
}

bool Netplay_GetInboundDesync(DesyncPacket& outPacket)
{
    if (!g_active || !g_csInitialized)
        return false;

    ScopedCS lock(g_desyncCS);
    if (!g_inboundDesyncNew)
        return false;
    outPacket = g_inboundDesync;
    g_inboundDesyncNew = false;
    return true;
}

void Netplay_SendRestartMatch(int32_t targetFrame, uint32_t roundSeed)
{
    ScopedCS lock(g_restartCS);
    g_outboundRestart.type = PACKET_RESTART_MATCH;
    g_outboundRestart.battle_generation = FrameStepper_GetBattleGeneration();
    g_outboundRestart.target_frame = targetFrame;
    g_outboundRestart.round_seed = roundSeed;
    g_outboundRestart.kind = RESTART_FULL_MATCH;
    g_outboundRestart.button_restart = 0;
    g_outboundRestartNew = true;
}

void Netplay_SendSelectRestart(int32_t targetFrame, uint32_t roundSeed)
{
    ScopedCS lock(g_restartCS);
    g_outboundRestart.type = PACKET_RESTART_MATCH;
    g_outboundRestart.battle_generation = FrameStepper_GetBattleGeneration();
    g_outboundRestart.target_frame = targetFrame;
    g_outboundRestart.round_seed = roundSeed;
    g_outboundRestart.kind = RESTART_CHARSEL;
    g_outboundRestart.button_restart = 0;
    g_outboundRestartNew = true;
}

void Netplay_SendTrainingRestart(int32_t targetFrame, uint32_t roundSeed,
                                 int32_t buttonRestart)
{
    ScopedCS lock(g_restartCS);
    g_outboundRestart.type = PACKET_RESTART_MATCH;
    g_outboundRestart.battle_generation = FrameStepper_GetBattleGeneration();
    g_outboundRestart.target_frame = targetFrame;
    g_outboundRestart.round_seed = roundSeed;
    g_outboundRestart.kind = RESTART_TRAINING;
    g_outboundRestart.button_restart = buttonRestart;
    g_outboundRestartNew = true;
}

bool Netplay_GetInboundRestartMatch(int32_t& outTargetFrame, uint32_t& outRoundSeed,
                                    uint32_t& outKind, int32_t& outButtonRestart)
{
    if (!g_active || !g_csInitialized)
        return false;

    ScopedCS lock(g_restartCS);
    if (!g_inboundRestartNew)
        return false;
    if (g_inboundRestart.battle_generation != FrameStepper_GetBattleGeneration()) {
        HookLog("Netplay: discarded stale restart generation=%u current=%u target=%d\n",
                g_inboundRestart.battle_generation,
                FrameStepper_GetBattleGeneration(),
                g_inboundRestart.target_frame);
        g_inboundRestartNew = false;
        return false;
    }
    outTargetFrame = g_inboundRestart.target_frame;
    outRoundSeed = g_inboundRestart.round_seed;
    outKind = g_inboundRestart.kind;
    outButtonRestart = g_inboundRestart.button_restart;
    g_inboundRestartNew = false;
    return true;
}

bool Netplay_HasInboundRestartMatch()
{
    if (!g_active || !g_csInitialized)
        return false;

    ScopedCS lock(g_restartCS);
    return g_inboundRestartNew &&
           g_inboundRestart.battle_generation == FrameStepper_GetBattleGeneration();
}

bool Netplay_SendExtensionPacket(const void* data, size_t size, bool reliable)
{
    if (!g_active || !g_csInitialized || !data || size < sizeof(uint32_t) ||
        size > MAX_EXTENSION_PACKET_SIZE ||
        (*(const uint32_t*)data != PACKET_EXTENSION &&
         *(const uint32_t*)data != PACKET_BENCHMARK))
        return false;

    ScopedCS lock(g_extensionCS);
    if (g_outboundExtensionCount == MAX_EXTENSION_PACKETS)
        return false;
    size_t tail = (g_outboundExtensionHead + g_outboundExtensionCount) %
                  MAX_EXTENSION_PACKETS;
    g_outboundExtension[tail].size = size;
    g_outboundExtension[tail].reliable = reliable;
    std::memcpy(g_outboundExtension[tail].data, data, size);
    ++g_outboundExtensionCount;
    return true;
}

static void LogMatchId()
{
    if (g_matchIdLogged || !g_matchIdLocal || !g_matchIdPeer) return;
    g_matchIdLogged = true;
    HookLog("Netplay: match id %016llx\n",
            static_cast<unsigned long long>(g_matchIdLocal ^ g_matchIdPeer));
}

uint64_t Netplay_MatchId()
{
    return g_matchIdLocal && g_matchIdPeer ? g_matchIdLocal ^ g_matchIdPeer : 0;
}

void Netplay_MatchIdUpdate()
{
    if (g_matchIdSent || !g_active || g_spectatorSession) return;
    if (!g_matchIdLocal) {
        if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&g_matchIdLocal), sizeof(g_matchIdLocal),
                            BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0 || !g_matchIdLocal) {
            LARGE_INTEGER counter = {};
            QueryPerformanceCounter(&counter);
            g_matchIdLocal = (uint64_t(counter.QuadPart) * 0x9E3779B97F4A7C15ull) ^ GetCurrentProcessId() | 1;
        }
    }
    MatchIdPacket packet = {PACKET_EXTENSION, kMatchIdMagic, g_matchIdLocal};
    g_matchIdSent = Netplay_SendExtensionPacket(&packet, sizeof(packet), true);
    LogMatchId();
}

bool Netplay_MatchIdHandle(const void* data, size_t size)
{
    MatchIdPacket packet;
    if (!data || size != sizeof(packet)) return false;
    std::memcpy(&packet, data, sizeof(packet));
    if (packet.magic != kMatchIdMagic) return false;
    if (!g_matchIdPeer && packet.half) g_matchIdPeer = packet.half;
    LogMatchId();
    return true;
}

bool Netplay_GetExtensionPacket(void* data, size_t capacity, size_t& outSize)
{
    outSize = 0;
    if (!g_active || !g_csInitialized || !data)
        return false;

    // Only an empty-queue hint. The lock still protects every payload/count access.
    if (!g_inboundExtensionPending.load(std::memory_order_relaxed))
        return false;
    ScopedCS lock(g_extensionCS);
    if (g_inboundExtensionCount == 0)
        return false;
    const ExtensionPacket& packet = g_inboundExtension[g_inboundExtensionHead];
    if (capacity < packet.size)
        return false;
    outSize = packet.size;
    std::memcpy(data, packet.data, packet.size);
    g_inboundExtensionHead = (g_inboundExtensionHead + 1) % MAX_EXTENSION_PACKETS;
    --g_inboundExtensionCount;
    g_inboundExtensionPending.store(g_inboundExtensionCount != 0, std::memory_order_relaxed);
    return true;
}

void Netplay_ClearInputQueues()
{
    {
        ScopedCS lock(g_inboundCS);
        g_inboundHead = 0;
        g_inboundCount = 0;
    }
    {
        ScopedCS lock(g_outboundCS);
        g_outboundNew = false;
        g_outboundValid = false;
        g_outboundLastSendMs = 0;
        g_frameClockFrame = -1;
        g_repairNew = false;
        g_outboundInputRequestNew = false;
        g_inboundInputRequestNew = false;
        g_outboundSuggestionNew = false;
        g_inboundSuggestionNew = false;
        g_inboundSuggestionSeen = false;
        std::memset(&g_outboundPacket, 0, sizeof(g_outboundPacket));
    }
    {
        ScopedCS lock(g_desyncCS);
        g_inboundDesync = {};
        g_outboundDesync = {};
        g_inboundDesyncNew = false;
        g_outboundDesyncNew = false;
    }
}

// ---------------------------------------------------------------------------
// Netplay_SendInput  — convenience wrapper that sends a single uint32 value
//                      in the first history slot (inputs[0]).
// ---------------------------------------------------------------------------
void Netplay_SendInput(uint32_t rawInput)
{
    InputPacket pkt = {};
    pkt.type        = PACKET_INPUT;
    pkt.battle_generation = FrameStepper_GetBattleGeneration();
    pkt.start_frame = 0;
    pkt.inputs[0] = rawInput;
    // inputs[1..15] remain zero — unused for simple delay-based netplay.

    Netplay_SendPacket(pkt);
}

bool Netplay_HasRemoteInput()
{
    ScopedCS lock(g_inboundCS);
    return g_inboundCount != 0;
}

uint32_t Netplay_GetRemoteInput()
{
    ScopedCS lock(g_inboundCS);
    if (g_inboundCount != 0)
        return g_inboundQueue[g_inboundHead].inputs[0];
    return 0;
}

bool Netplay_IsActive()
{
    return g_running.load();
}

bool Netplay_TakePeerDisconnected()
{
    return g_peerDisconnected.exchange(false);
}

bool Netplay_SendPlayerDisconnect(uint32_t timeoutMs)
{
    if (!Netplay_IsActive() || g_spectatorSession)
        return false;

    g_playerDisconnectSent = false;
    g_playerDisconnectSendSucceeded = false;
    g_playerDisconnectRequested = true;

    const DWORD start = GetTickCount();
    while (!g_playerDisconnectSent && GetTickCount() - start < timeoutMs)
        Sleep(1);
    return g_playerDisconnectSent && g_playerDisconnectSendSucceeded;
}

bool Netplay_PeerLeftByChoice()
{
    return g_peerLeftByChoice.load();
}

bool Netplay_TakePlayerDisconnectNotice()
{
    return g_playerDisconnectNotice.exchange(false);
}

bool Netplay_IsHost()
{
    return g_host && g_host->address.port != 0;
}

uint32_t Netplay_GetRTT()
{
    return g_running ? g_rtt.load() : 0;
}

static void Netplay_UpdateRTTHistory(uint32_t now)
{
    const bool steamActive = SteamTransport_IsActive();
    g_packetLoss = steamActive ? SteamTransport_GetPacketLoss()
        : (g_peer ? 100.0f * g_peer->packetLoss / ENET_PEER_PACKET_LOSS_SCALE : -1.0f);
    const uint32_t realTimeRtt = steamActive
        ? SteamTransport_GetRTT() : (g_peer ? g_peer->roundTripTime : 0);
    g_rtt = realTimeRtt;
    if (realTimeRtt == 0 || (g_rttHistoryCount != 0 &&
        now - g_lastRttSampleTick < RTT_SAMPLE_INTERVAL_MS))
        return;

    // Time-sample the transport's already-smoothed RTT, not service-loop speed.
    g_lastRttSampleTick = now;
    g_rttHistorySum -= g_rttHistory[g_avgRttHistoryIndex];
    g_rttHistory[g_avgRttHistoryIndex] = realTimeRtt;
    g_rttHistorySum += realTimeRtt;
    g_avgRttHistoryIndex = (g_avgRttHistoryIndex + 1) % AVG_RTT_WINDOW_SIZE;
    if (g_rttHistoryCount < AVG_RTT_WINDOW_SIZE)
        ++g_rttHistoryCount;
    g_averageRtt = static_cast<uint32_t>(g_rttHistorySum / g_rttHistoryCount);
}

uint32_t Netplay_GetAverageRTT()
{
    return g_running ? g_averageRtt.load() : 0;
}

float Netplay_GetPacketLoss()
{
    return g_running ? g_packetLoss.load() : -1.0f;
}

float Netplay_GetRemotePacketLoss()
{
    return g_running && SteamTransport_IsActive()
        ? SteamTransport_GetRemotePacketLoss() : -1.0f;
}

int32_t Netplay_GetJitter()
{
    if (g_running && SteamTransport_IsActive())
    {
        return SteamTransport_GetJitter();
    }
    return -1;
}

void Netplay_FormatLinkLog(char* out, size_t size)
{
    if (!size) return;
    out[0] = '\0';
    if (!g_running) return;
    const float loss = g_packetLoss.load();
    if (!SteamTransport_IsActive()) {
        if (loss >= 0.0f) snprintf(out, size, "route=ENet loss=%.1f%%", loss);
        else snprintf(out, size, "route=ENet");
        return;
    }

    // Unknown figures are left out rather than printed as placeholders.
    int length = snprintf(out, size, "route=%s", SteamTransport_GetRouteName());
    auto append = [&](const char* fmt, double value) {
        if (length < 0 || static_cast<size_t>(length) >= size) return;
        const int written = snprintf(out + length, size - length, fmt, value);
        if (written > 0) length += written;
    };
    const int32_t jitterUsec = SteamTransport_TakeLogJitterPeakUsec();
    if (jitterUsec >= 0) append(" jitter-peak=%.1f ms", jitterUsec / 1000.0);
    if (loss >= 0.0f) append(" loss=%.1f%%", loss);
    const float remoteLoss = SteamTransport_GetRemotePacketLoss();
    if (remoteLoss >= 0.0f) append(" remote-loss=%.1f%%", remoteLoss);
    const int32_t relayEstimate = SteamTransport_GetRelayPingEstimate();
    if (relayEstimate >= 0) append(" relay-est=%.0f ms", relayEstimate);
}

bool Netplay_HoldsHost()
{
    return g_host != nullptr || g_serviceThread != nullptr;
}

void Netplay_Shutdown()
{
    // The window thread (closing the game) and the game thread (leaving the
    // match) can both get here; the second finds nothing left to close.
    static SRWLOCK shutdownLock = SRWLOCK_INIT;
    struct Hold {
        Hold() { AcquireSRWLockExclusive(&shutdownLock); }
        ~Hold() { ReleaseSRWLockExclusive(&shutdownLock); }
    } hold;
    HookLog("Netplay: Shutting down...\n");
    if (Netplay_IsActive())
        Netplay_SendPlayerDisconnect(250);
    g_running = false;

    if (g_serviceThread)
    {
        if (g_outboundWake)
            SetEvent(g_outboundWake);
        WaitForSingleObject(g_serviceThread, 3000);
        CloseHandle(g_serviceThread);
        g_serviceThread = nullptr;
    }

    // In a room this only closes the match connection; the room is kept.
    // A spectator never had one.
    if (!g_spectatorSession)
        SteamLobby_EndSession();
    g_spectatorSession = false;

    if (g_peer)
    {
        enet_peer_disconnect(g_peer, 0);
        g_peer = nullptr;
    }

    if (g_host)
    {
        if (g_host->connectedPeers > 0)
        {
            ENetEvent ev;
            enet_host_service(g_host, &ev, 1000);
        }
        enet_host_destroy(g_host);
        g_host = nullptr;
    }

    g_active = false;

    if (g_csInitialized)
    {
        DeleteCriticalSection(&g_outboundCS);

        DeleteCriticalSection(&g_inboundCS);

        DeleteCriticalSection(&g_delayCS);
        DeleteCriticalSection(&g_battleReadyCS);
        DeleteCriticalSection(&g_launchTrainingCS);
        DeleteCriticalSection(&g_desyncCS);
        DeleteCriticalSection(&g_restartCS);
        DeleteCriticalSection(&g_snapDumpCS);
        DeleteCriticalSection(&g_autoTestStartCS);
        DeleteCriticalSection(&g_autoTestFrameCS);
        DeleteCriticalSection(&g_autoTestCompleteCS);
        DeleteCriticalSection(&g_extensionCS);
        g_csInitialized = false;
    }

    HookLog("Netplay: Shutdown complete\n");
}
