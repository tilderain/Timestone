#pragma once
#include <cstddef>
#include <cstdint>
#include <enet/enet.h>

// Netplay packet formats and the game-thread/service-thread interface.
// Input history carries button-remapped masks on a shared absolute-frame timeline.
// controller.cpp schedules delayed input, predicts missing input, and requests rollback.
// Confirmed state checksums ride on input packets; control packets synchronize alerts.
// The service thread handles ENet I/O through lock-protected packet exchange.

// First uint32_t of each protocol packet.
enum PacketType : uint32_t {
    PACKET_INPUT = 0,  // InputPacket
    PACKET_DELAY = 1,  // DelayPacket
    PACKET_BATTLE_READY = 5,  // BattleReadyPacket
    PACKET_LAUNCH_TRAINING = 6, // LaunchTrainingPacket
    PACKET_DESYNC = 7,  // DesyncPacket
    PACKET_RESTART_MATCH = 8, // RestartMatchPacket
    // 9 was PACKET_MULTI_RESIM: frames are always played again as corrections come.
    PACKET_SNAPDUMP = 10, // SnapDumpPacket
    PACKET_AUTOTEST_START = 11, // AutoTestStartPacket
    PACKET_AUTOTEST_FRAME = 12, // AutoTestFramePacket
    PACKET_AUTOTEST_COMPLETE = 13, // AutoTestCompletePacket
    PACKET_LAUNCH_P2_SELECTION = 14, // LaunchP2SelectionPacket
    PACKET_LAUNCH_P1_SELECTION = 15, // LaunchP1SelectionPacket
    PACKET_EXTENSION = 16, // Generic plugin feature payload
    PACKET_PLAYER_DISCONNECT = 17, // PlayerDisconnectPacket
    PACKET_LAUNCH_CHAT = 18, // LaunchChatPacket
    PACKET_BENCHMARK = 19, // Benchmark payload on the extension channel
    PACKET_INPUT_REQUEST = 20, // InputRequestPacket
    PACKET_SET_FORMAT = 21, // SetFormatPacket
    PACKET_CHARSEL = 22, // CharSelPacket
    PACKET_INPUT_SUGGESTION = 23, // InputSuggestionPacket
};

#pragma pack(push, 1)
constexpr size_t NET_HISTORY_SIZE = 16;
constexpr size_t NET_MAX_PACKET_SIZE = 2 * 1024;
constexpr size_t NET_MAX_WAITING_DATA = 256 * 1024;

struct InputPacket {
    uint32_t type;               // PACKET_INPUT
    uint32_t battle_generation;  // match epoch; reject stale packets
    uint32_t start_frame;        // inputs[i] executes at start_frame + i
    uint32_t checksum_frame;     // confirmed frame, UINT32_MAX if absent
    uint32_t checksum;           // character checksum for checksum_frame
    uint32_t inputs[NET_HISTORY_SIZE];
    int32_t  frame_advantage;    // sender's frame-clock lead, 1/256 frames (see controller.cpp, time sync)
    uint32_t flags;              // 0 = seed packet; INPUT_FLAG_* otherwise
    int32_t  sender_delay;       // the sender's input delay in frames (read with INPUT_FLAG_CLOCK)
};

// InputPacket::flags. With INPUT_FLAG_CLOCK the packet carries the sender's
// frame clock as it was when the packet left: the frame being played and how
// far into it the sender was. Stamped at every send, resends included.
constexpr uint32_t INPUT_FLAG_REAL        = 1u << 0;
constexpr uint32_t INPUT_FLAG_CLOCK       = 1u << 1;
constexpr uint32_t INPUT_CLOCK_PHASE_SHIFT = 2;   // 7 bits: 0..64, in 1/64 frame
constexpr uint32_t INPUT_CLOCK_PHASE_ONE   = 64;
constexpr uint32_t INPUT_CLOCK_FRAME_SHIFT = 9;   // 23 bits: frame number, low bits
constexpr uint32_t INPUT_CLOCK_FRAME_BITS  = 23;

// "Send me your input again from this frame on." An input packet holds the
// newest NET_HISTORY_SIZE frames only; a peer that was held up for longer than
// that span covers has no other way to get the frames it missed.
struct InputRequestPacket {
    uint32_t type;               // PACKET_INPUT_REQUEST
    uint32_t battle_generation;
    int32_t  first_frame;
};

// "My input for target_frame will probably be this" (input_suggest.h): sent
// when the controller changes, ahead of the input packet that settles it. A
// prediction for the receiver, never an input.
struct InputSuggestionPacket {
    uint32_t type;               // PACKET_INPUT_SUGGESTION
    uint32_t battle_generation;
    int32_t  target_frame;
    uint32_t input;              // the whole logical input, as in InputPacket::inputs
    uint32_t sequence;           // rises with every suggestion sent
};

struct DelayPacket {
    uint32_t type;               // PACKET_DELAY
    int32_t  delay;              // input delay in frames, -1 if unchanged
    int32_t  rollbackFrames;     // prediction window in frames, -1 if unchanged
    int32_t  effective_frame;    // absolute change frame, -1 if unspecified
};

struct BattleReadyPacket {
    uint32_t type;               // PACKET_BATTLE_READY
    uint32_t generation;         // battle synchronization epoch
    uint32_t flags;              // BattleSyncFlags
    uint32_t round_seed;         // host-authoritative gameplay RNG seed
    uint32_t opening_member;     // sender's starting team member (0..2)
};

// Lobby matches: player 1's view of the room's set rules, sent ahead of the
// launch so both play the same set even if the host is changing them.
struct SetFormatPacket {
    uint32_t type;               // PACKET_SET_FORMAT
    int32_t  firstTo;            // games to win the set, 0 = endless
    int32_t  rotation;           // lobby::Rotation
    // Team members drawn again for every game of the set (lobby::kCharRandomAll):
    // bits 0..2 player 1's members, bits 3..5 player 2's. Each draw is worked
    // out from rerollSeed on both sides, so none of them is sent.
    uint32_t rerollMask;
    uint32_t rerollSeed;
};

// Lobby matches: one player's side of the shared character select screen, as
// it is right now. Sent whenever it changes and a few times a second besides;
// the receiver draws the sender's team from it (native_charsel.h). The first
// one a player receives also brings them to the screen.
struct CharSelPacket {
    uint32_t type;               // PACKET_CHARSEL
    uint32_t sequence;
    uint8_t  slotState;          // the select screen's state for this team: 0..8 or 0x0B
    uint8_t  cursorCell;         // roster grid cell under the cursor, 0..55
    uint8_t  flags;              // CharSelFlags
    uint8_t  assistHover;        // assist highlighted while one is being chosen
    int32_t  chars[3];           // 0 for a member not picked yet
    int32_t  colors[3];          // zero-based archive variant IDs
    int32_t  assists[3];         // 0=Alpha, 1=Beta, 2=Gamma
    // One of the two picks the stage once both teams are final (see `coin`);
    // the other leaves these at 0.
    uint8_t  stageCursor;        // stage select position, 0..18 (0 = random)
    // Who picks the stage is a coin toss: each player sends one bit, chosen
    // when they open the screen, and the two are XORed (0 = player 1).
    uint8_t  coin;
    // With CHARSEL_LOCKED_IN: the team members (bits 0..2) that were left to
    // RANDOM ALL. They are drawn again for every game of the set.
    uint8_t  randomMask;
    uint8_t  reserved;
    int32_t  stageId;            // the stage, once CHARSEL_STAGE_DECIDED
};

// On the extension channel of a running netplay session (the first field is
// PACKET_EXTENSION, the second one of these).
constexpr uint32_t kResultMenuMagic = 0x314D5352; // "RSM1"
constexpr uint32_t kCharSelExtMagic = 0x31534843; // "CHS1"

// A player's side of the result screen's menu (native_result.h), sent to the
// other player whenever it changes and a few times a second besides.
struct ResultMenuPacket {
    uint32_t type;               // PACKET_EXTENSION
    uint32_t magic;              // kResultMenuMagic
    uint32_t generation;         // the game it belongs to
    uint8_t  cursor;             // 0 rematch, 1 character select, 2 main menu
    uint8_t  choice;             // 0 none yet, else ResultChoice
    uint8_t  presses;            // confirm presses on REMATCH after choosing it, counted (wraps)
    uint8_t  reserved;
};

// The select screen's packet while it is reached from a match: the session's
// own connection carries it.
struct CharSelExtPacket {
    uint32_t type;               // PACKET_EXTENSION
    uint32_t magic;              // kCharSelExtMagic
    uint32_t generation;
    uint8_t  inner[56];          // CharSelPacket
};

static_assert(sizeof(CharSelPacket) == sizeof(CharSelExtPacket::inner));

enum CharSelFlags : uint8_t {
    CHARSEL_LOCKED_IN = 1 << 0,   // the team is final
    CHARSEL_PRESET_LIST = 1 << 1, // the sender has their preset list open
    CHARSEL_LEFT = 1 << 2,        // the sender backed out of the screen
    CHARSEL_STAGE_DECIDED = 1 << 3, // stageId is final
};

struct LaunchTrainingPacket {
    uint32_t type;               // PACKET_LAUNCH_TRAINING
    int32_t  p1Chars[3];
    int32_t  p2Chars[3];
    int32_t  p1Colors[3];        // zero-based archive variant IDs
    int32_t  p2Colors[3];
    int32_t  p1Assists[3];       // 0=Alpha, 1=Beta, 2=Gamma
    int32_t  p2Assists[3];
    uint32_t simpleMode[2];
    uint32_t autoJump[2];
    uint32_t autoJumpValidMask;   // valid teams: bit 0=P1, bit 1=P2
    uint8_t  voiceLanguage[2][3]; // 0=Japanese, 1=English
    uint8_t  voiceValidMask;      // valid teams: bit 0=P1, bit 1=P2
    int32_t  stageId;
    uint32_t flags;              // LaunchTrainingFlags
    // Initial player settings exchange: the sender's voice choice for every
    // character, bit N for character id N (set = English).
    uint32_t voiceMask;
};

struct LaunchP2SelectionPacket {
    uint32_t type;               // PACKET_LAUNCH_P2_SELECTION
    char protocol[32];           // UMVC3HOOK_VERSION
    int32_t  chars[3];
    int32_t  colors[3];          // zero-based archive variant IDs
    int32_t  assists[3];         // 0=Alpha, 1=Beta, 2=Gamma
    uint32_t simpleMode;
    uint32_t ready;
};

struct LaunchP1SelectionPacket {
    uint32_t type;               // PACKET_LAUNCH_P1_SELECTION
    char protocol[32];           // UMVC3HOOK_VERSION
    int32_t  chars[3];
    int32_t  colors[3];          // zero-based archive variant IDs
    int32_t  assists[3];         // 0=Alpha, 1=Beta, 2=Gamma
    uint32_t simpleMode;
    int32_t  stageId;
};

constexpr size_t LAUNCH_CHAT_MAX_MESSAGE = 256;

struct LaunchChatPacket {
    uint32_t type;               // PACKET_LAUNCH_CHAT
    uint16_t length;             // bytes used in message; no terminator required
    uint16_t reserved;           // must be zero
    char message[LAUNCH_CHAT_MAX_MESSAGE];
};
static_assert(sizeof(LaunchChatPacket) == 264);

enum LaunchTrainingFlags : uint32_t {
    LAUNCH_TRAINING_BOTH_CPUS = 1 << 0,
    LAUNCH_TRAINING_P2_CPU = 1 << 1,
    LAUNCH_TRAINING_FIVE_BARS = 1 << 2,
    // Initial player settings exchange: simpleMode[sender's team] is set.
    LAUNCH_TRAINING_SIMPLE_MODE_VALID = 1 << 3,
    // Initial player settings exchange: voiceMask is set.
    LAUNCH_TRAINING_VOICE_MASK_VALID = 1 << 4,
};

enum DesyncAction : uint32_t {
    DESYNC_TRIGGER = 1,
    DESYNC_UNPAUSE = 2,
};

struct DesyncPacket {
    uint32_t type;               // PACKET_DESYNC
    uint32_t battle_generation;  // match epoch; reject stale alerts
    uint32_t action;             // DesyncAction
    int32_t  frame;
    uint32_t localChecksum;
    uint32_t remoteChecksum;
};

struct RestartMatchPacket {
    uint32_t type;               // PACKET_RESTART_MATCH
    uint32_t battle_generation;  // match epoch; reject stale restart requests
    int32_t  target_frame;       // synchronized net frame to restart on
    uint32_t round_seed;         // deterministic gameplay RNG seed
    uint32_t kind;               // RestartMatchKind
    int32_t  button_restart;     // native sAction button-restart value
};

enum RestartMatchKind : uint32_t {
    RESTART_FULL_MATCH = 0,
    RESTART_TRAINING = 1,
    // The battle ends for the shared character select (native_charsel.h); the
    // next one is booted from there with the teams and the stage picked.
    RESTART_CHARSEL = 2,
};

struct SnapDumpPacket {
    uint32_t type;               // PACKET_SNAPDUMP
    int32_t  frame;              // final frame included in the rolling dump
    char timestamp[16];          // YYYYMMDD_HHMMSS from the requesting peer
};

enum AutoTestCaseType : uint32_t {
    AUTOTEST_CASE_MANUAL = 0,
    AUTOTEST_CASE_RUNTIME = 1,
};

enum AutoTestFrameFlags : uint32_t {
    AUTOTEST_FRAME_CHARACTERS_IDLE = 1u << 0,
};

struct AutoTestStartPacket {
    uint32_t type;               // PACKET_AUTOTEST_START
    uint32_t move_id;            // increasing suite case ID
    uint32_t case_type;          // AutoTestCaseType
    int32_t  player_index;
    int32_t  matcher_index;
    int32_t  line_index;
    int32_t  variant_token;
    int32_t  manual_index;
    int32_t  setup_frame;
    int32_t  start_frame;
    uint32_t attacker_idle_action;
    uint32_t defender_idle_action;
    uint32_t facing_left;
    uint32_t round_seed;
    uint32_t fill_hyper_gauge;
    float    setup_positions[2][4]; // host-authoritative fighter positions
    uint8_t  shot_id_pool[0x404];   // host-authoritative sShot +0x38 state
    char     move_name[96];
};

struct AutoTestFramePacket {
    uint32_t type;               // PACKET_AUTOTEST_FRAME
    uint32_t move_id;
    int32_t  frame;
    uint32_t checksum;           // post-resimulation checksum
    uint32_t flags;              // AutoTestFrameFlags
};

struct AutoTestCompletePacket {
    uint32_t type;               // PACKET_AUTOTEST_COMPLETE
};

struct PlayerDisconnectPacket {
    uint32_t type;               // PACKET_PLAYER_DISCONNECT
};

enum BattleSyncFlags : uint32_t {
    BATTLE_SYNC_READY   = 1u << 0,
    BATTLE_SYNC_RELEASE = 1u << 1,
    BATTLE_SYNC_SEED    = 1u << 2,
    BATTLE_SYNC_FIGHTING = 1u << 3,
    BATTLE_SYNC_OPENING_READY = 1u << 4,
    BATTLE_SYNC_OPENING_RELEASE = 1u << 5,
};

#pragma pack(pop)

static_assert(sizeof(BattleReadyPacket) == 20);
static_assert(sizeof(AutoTestStartPacket) <= NET_MAX_PACKET_SIZE,
              "largest netplay packet exceeds ENet packet limit");

// Cap ENet packet size and queued receive data for this protocol.
void Netplay_ConfigureHostLimits(ENetHost* host);

// Stop ENet from discarding non-reliable packets when it judges the link
// congested. Input packets are unsequenced and must never be dropped locally.
// Call on the thread that owns the peer's host; the setting reaches both ends.
void Netplay_DisablePacketThrottle(ENetPeer* peer);

// Take ownership of the ENet host/peer and start the service thread.
void Netplay_Init(ENetHost* host, ENetPeer* peer);

// Start a session with no peer, for a spectator replaying someone's match
// from the spectate log. Netplay_IsActive is true; nothing is ever sent.
void Netplay_InitSpectator();
bool Netplay_IsSpectator();

// Legacy wrapper: queue a packet with rawInput in inputs[0] at frame 0.
void Netplay_SendInput(uint32_t rawInput);

// Replace the pending outbound history; the service thread sends and resends it.
void Netplay_SendPacket(const InputPacket& pkt);

// Consume the oldest queued input packet; return false if the queue is empty.
// arrivalQpc: QueryPerformanceCounter value when the packet came off the wire.
bool Netplay_GetInboundPacket(InputPacket& outPkt, int64_t* arrivalQpc = nullptr);
// Input repair. SendInputRequest asks the peer for its input from `firstFrame`
// on; TakeInputRequest returns the peer's latest such request, once.
// SendRepairPacket sends one extra input packet (the answer) without
// replacing the newest one, which keeps being resent.
void Netplay_SendInputRequest(uint32_t generation, int32_t firstFrame);
bool Netplay_TakeInputRequest(uint32_t* generation, int32_t* firstFrame);
void Netplay_SendRepairPacket(const InputPacket& pkt);
// Input suggestions. Send replaces the one waiting to leave, if any, and may
// be called from any thread. Take returns the newest one received, once.
void Netplay_SendInputSuggestion(uint32_t generation, int32_t targetFrame, uint32_t input);
bool Netplay_TakeInputSuggestion(InputSuggestionPacket* packet);
// The game thread's frame clock: `frame` began at `startQpc`. Outgoing input
// packets are stamped from it. A negative frame stops the stamping.
void Netplay_SetFrameClock(int32_t frame, int64_t startQpc);

// Whether the netplay service loop is running.
bool Netplay_IsActive();
// Consume a transport-disconnect notification.
bool Netplay_TakePeerDisconnected();

// Queue a reliable disconnect notice; wait for the send attempt, not a peer ACK.
bool Netplay_SendPlayerDisconnect(uint32_t timeoutMs = 100);
// True once the peer has announced it is leaving (it closed the match itself:
// returned to the lobby, quit), until the next session starts. A link that
// just died never sets it.
bool Netplay_PeerLeftByChoice();
// Consume a user-requested disconnect notice from the peer.
bool Netplay_TakePlayerDisconnectNotice();

// Whether this instance is the host rather than the client.
bool Netplay_IsHost();

// Transport RTT estimate in milliseconds, or 0 if inactive.
uint32_t Netplay_GetRTT();

// Mean of up to 40 RTT samples taken at least 16 ms apart, or 0 if inactive.
uint32_t Netplay_GetAverageRTT();

// Transport loss estimate in percent, or -1 if unavailable. Steam includes reordering.
float Netplay_GetPacketLoss();

// Steam peer-reported loss/reordering in percent, or -1 if unavailable.
float Netplay_GetRemotePacketLoss();

// Peak packet jitter over a 500 ms window, in milliseconds, or -1 if unavailable.
int32_t Netplay_GetJitter();

// Route, jitter, loss and relay estimate for the periodic netplay log line.
// Reads cached values only; the jitter figure is the peak since the last call.
void Netplay_FormatLinkLog(char* out, size_t size);

// Request a peer timeout change on the ENet service thread.
void Netplay_SetTimeout(uint32_t timeoutMs);

// Legacy accessors: test for queued input and peek at its oldest packet's inputs[0].
bool     Netplay_HasRemoteInput();
uint32_t Netplay_GetRemoteInput();

// Stop the service thread, disconnect the peer, and destroy the host.
void Netplay_Shutdown();
// Whether netplay still owns the ENet host handed to Netplay_Init. Stays true
// after the opponent disconnects (when Netplay_IsActive turns false) until
// Netplay_Shutdown has destroyed it.
bool Netplay_HoldsHost();

// Queue an input-delay change for the peer, optionally at a shared frame.
void Netplay_SendDelay(int32_t delay, int32_t effectiveFrame = -1);

// Queue a prediction-window change for the peer, optionally at a shared frame.
void Netplay_SendRollback(int32_t rollbackFrames, int32_t effectiveFrame = -1);

// Consume the latest received delay change; return false if none is pending.
bool Netplay_GetInboundDelay(int32_t& outDelay, int32_t& outEffectiveFrame);

// Consume the latest received rollback change; return false if none is pending.
bool Netplay_GetInboundRollback(int32_t& outRollback, int32_t& outEffectiveFrame);

// Exchange battle readiness, RNG seed, and opening-member selection.
void Netplay_SendBattleReady(uint32_t generation, uint32_t flags, uint32_t roundSeed,
                             uint32_t openingMember);
bool Netplay_GetInboundBattleReady(uint32_t& outGeneration, uint32_t& outFlags,
                                   uint32_t& outRoundSeed, uint32_t& outOpeningMember);

// Exchange launch settings and saved team preferences.
void Netplay_SendLaunchTrainingSettings(const LaunchTrainingPacket& packet);
bool Netplay_GetInboundLaunchTrainingSettings(LaunchTrainingPacket& outPacket);

// Synchronize desync alerts and their dismissal.
void Netplay_SendDesyncTrigger(int32_t frame, uint32_t localChecksum,
                               uint32_t remoteChecksum);
void Netplay_SendDesyncUnpause();
bool Netplay_GetInboundDesync(DesyncPacket& outPacket);

void Netplay_SendRestartMatch(int32_t targetFrame, uint32_t roundSeed);
// The same, with the battle giving way to the character select (RESTART_CHARSEL).
void Netplay_SendSelectRestart(int32_t targetFrame, uint32_t roundSeed);
void Netplay_SendTrainingRestart(int32_t targetFrame, uint32_t roundSeed,
                                 int32_t buttonRestart);
bool Netplay_GetInboundRestartMatch(int32_t& outTargetFrame, uint32_t& outRoundSeed,
                                    uint32_t& outKind, int32_t& outButtonRestart);
bool Netplay_HasInboundRestartMatch();

// Queue feature payloads up to 256 bytes, reliable by default.
// The first uint32_t must be PACKET_EXTENSION or PACKET_BENCHMARK.
bool Netplay_SendExtensionPacket(const void* data, size_t size, bool reliable = true);
bool Netplay_GetExtensionPacket(void* data, size_t capacity, size_t& outSize);

// Match id: a random number per connection that both players' logs carry
// ("Netplay: match id ..."), so the two logs of one match can be paired. Each
// side sends a random half and the id is the two combined; it says nothing
// about either player. Update sends this side's half (game thread, every
// frame); Handle takes the peer's from the extension channel (true if the
// packet was a match id packet). A build without this ignores the packet.
void Netplay_MatchIdUpdate();
bool Netplay_MatchIdHandle(const void* data, size_t size);
// The id, or 0 while the peer's half has not come (or there is no connection).
uint64_t Netplay_MatchId();

// Request a dual-training history dump using the requester's timestamp.
void Netplay_SendSnapDump(int32_t frame, const char* timestamp);
bool Netplay_GetInboundSnapDump(int32_t& outFrame, char* timestamp,
                                size_t timestampSize);

// Host starts each suite case; the client reports every post-resim frame.
void Netplay_SendAutoTestStart(const AutoTestStartPacket& packet);
bool Netplay_GetInboundAutoTestStart(AutoTestStartPacket& outPacket);
void Netplay_SendAutoTestFrame(const AutoTestFramePacket& packet);
bool Netplay_GetInboundAutoTestFrame(AutoTestFramePacket& outPacket);
void Netplay_SendAutoTestComplete();
bool Netplay_GetInboundAutoTestComplete();

// Clear inbound/outbound input and desync messages at a battle boundary.
void Netplay_ClearInputQueues();
