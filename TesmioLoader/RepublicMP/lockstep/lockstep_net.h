// SPDX-License-Identifier: GPL-3.0-only
// Lockstep channel: star-topology ordered transport that carries the shared
// simulation between the Host (playerSlot 1) and up to 9 Clients (playerSlot 2..10)
// in Single-State mode (Mode=0), or 1 Client (playerSlot 2) in Two-States mode (Mode=1).
//
//  - the host admits the ticks: when it runs tick T it broadcasts GRANT(T, speed)
//    to all active peers, and each client runs tick T only once that grant has arrived.
//    The host stays at most EffectiveWindow ticks ahead of min_i(completedTick_i),
//    with per-peer SendThread/RecvThread isolation so a slow or disconnecting peer
//    never head-of-line blocks healthy peers;
//  - each client's actions (lockstep/commands) go to the host (LS_CMD); the host
//    orders them with its own after its current tick, tags stateOwner + senderPlayerId,
//    and broadcasts them to all active peers (LS_CMDS) before GRANT(N + 1);
//  - every LOCKSTEP_HASH_TICKS ticks each client sends its state summary (LS_HASH)
//    and the host compares per-peer; in Mode=0 a single diverging client is isolated
//    and evicted without disrupting the remaining players.
#pragma once

#include "tesmio_plugin.h"
#include "../determinism/state_hash.h"
#include <stdint.h>

#define LOCKSTEP_PORT 5560
#define LOCKSTEP_WINDOW 24      // max nominal window (~800 ms buffer)
#define LOCKSTEP_HASH_TICKS 60  // ticks between state comparisons
#define LS_MAX_PAYLOAD (16u << 20)
#define LOCKSTEP_MAX_PLAYERS 10
#define LOCKSTEP_MAX_PEERS 9

static constexpr int kHardDesyncConfirmChecks = 3;
static constexpr int kSoftOnlyDesyncConfirmChecks = 15; // 15 * 60 = 900 ticks (30 s)

// Per-attempt connect slice (20 s cold-SDR GNS cap + 4 s legacy reserve) so channel 5560
// receives the full 14 s (warm SDR) / 20 s (cold SDR) Steam GNS budget instead of 3 s.
static constexpr DWORD LOCKSTEP_JOIN_ATTEMPT_TIMEOUT_MS = 24000u;

enum LockstepMsgType : unsigned {
    LS_GRANT = 1,            // host -> player: LsGrant
    LS_CMD = 2,              // player -> host: LsCommandHead + payload
    LS_CMDS = 3,             // host -> player: LsCommandHead + payload
    LS_ACK = 4,              // player -> host: unsigned long long completed
    LS_HASH = 5,             // player -> host: LsHash
    LS_RESYNC = 6,           // host -> player: the world is sent again (no payload)
    LS_PAUSE = 7,            // player -> host: 0B legacy toggle or 1B uint8_t wantPaused
    LS_SPEED = 8,            // player -> host: int speed (1..2, or 10 + boost)
    LS_STATE = 9,            // host -> player: LsState
    LS_BYE = 10,             // either way: leaving
    LS_PING = 11,            // either way: LsPing
    LS_DESYNC = 12,          // host -> player: NUL text + optional PLG1 tail
    LS_CURSOR = 13,          // either way: LsCursorLegacy (21B), LsCursor (45B), or LsCursorV2 (46B)
    LS_CLIENT_LOGS = 14,     // player -> host: compressed client diagnostic log bundle
    LS_ROSTER = 15,          // host -> all players: LockstepRosterEntry[]
    LS_HOTJOIN_BARRIER = 16, // host -> all active players: uint64_t targetTick (8B)
};

void LockstepNet_Bind(const TsmHost* host);
void LockstepNet_SetPortForTest(uint16_t port);

// Pure helper computing the bounded per-attempt NetworkConnect timeout for LockstepNet_Join.
DWORD LockstepNet_ComputeJoinAttemptTimeoutMs(DWORD totalTimeoutMs, unsigned long long elapsedMs);

// Legacy 2-player session helpers (transparently use slot 2 / peer index 0).
bool LockstepNet_Host(DWORD timeoutMs, volatile bool* cancel);
bool LockstepNet_Join(const char* hostIp, DWORD timeoutMs, volatile bool* cancel);
bool LockstepNet_AdoptSocket(uintptr_t sockHandle, bool host, volatile bool* cancel = nullptr);

// 10-player star-topology session & dynamic peer management APIs.
void LockstepNet_HostInitSession();
bool LockstepNet_HostAddPeer(int playerSlot, uintptr_t sockHandle, uint64_t joinTick,
                             const char* peerName, uint8_t colorIdx, volatile bool* cancel = nullptr);
// Immediately transitions peer out of admission and hands socket close / thread join to background reaper.
void LockstepNet_HostRemovePeer(int playerSlot, const char* reason, bool sendBye = false);
bool LockstepNet_ClientAdoptHost(int assignedPlayerSlot, uintptr_t sockHandle,
                                 uint64_t joinTick, volatile bool* cancel = nullptr);

void LockstepNet_Close();
// Resets session-scoped telemetry (matched tick, stalls, RTT, desync, cursor) when disconnected.
void LockstepNet_ResetTelemetry();
bool LockstepNet_IsConnected();
bool LockstepNet_IsHost();
bool LockstepNet_IsSteamP2P();
bool LockstepNet_FormatTransportDiag(char* out, size_t outCap);

// 1 on Host, 2..10 on Client, 0 when offline.
int LockstepNet_LocalPlayerId();
int LockstepNet_ActivePeerCount();
// True on Host when any peer slot is PEER_ACTIVE (including peer.desynced == true awaiting delayed reap).
bool LockstepNet_HasAnyConnectedOrReapingHostPeer();
void LockstepNet_SetPeerDesyncedForTest(int playerSlot, bool desynced);
uint32_t LockstepNet_GetPeerAdmissionGen();
int LockstepNet_SlowestPeerSlot(char* outName = nullptr, size_t cap = 0);

struct LockstepPeerHealthEvent {
    int playerSlot;
    uint64_t steamIdHint;
    char reason[32];
    char peerName[48];
};
int LockstepNet_CheckPeerHealthAndDrainEvents(ULONGLONG tcpSilenceMs, ULONGLONG steamSilenceMs,
                                              LockstepPeerHealthEvent* outEvents, int maxEvents);

#pragma pack(push, 1)
struct LockstepRosterEntry {
    uint8_t playerSlot;
    uint8_t colorIdx;
    uint8_t active;
    uint16_t rttMs;
    char playerName[48];
};
#pragma pack(pop)
static_assert(sizeof(LockstepRosterEntry) == 53u, "LockstepRosterEntry wire size must be 53 bytes");

void LockstepNet_BroadcastRoster(const LockstepRosterEntry* entries, int count);
int  LockstepNet_GetRoster(LockstepRosterEntry* outEntries, int maxEntries);
void LockstepNet_SendHotJoinBarrier(uint64_t targetTick);
bool LockstepNet_TakeHotJoinBarrier(uint64_t* outTargetTick);

// Configurable Client Pause/Speed control mode (CoopSpeedControlMode 0..3; default 0 = Host Only).
void LockstepNet_SetSpeedControlMode(int mode);
int  LockstepNet_GetSpeedControlMode();
bool LockstepNet_TakeClientSpeedPolicyChanged(int* outNewMode);

// Backward-compatible Host-only Pause/Speed wrappers (true -> 0, false -> 3).
void LockstepNet_SetHostOnlySpeedControl(bool hostOnly);
bool LockstepNet_IsHostOnlySpeedControl();

// The first global state difference found (Mode=1 / client / offline test), or "".
const char* LockstepNet_Desync();
// Host: the last tick whose state summaries matched across active peers (0 = none compared yet).
unsigned long long LockstepNet_LastMatchedTick();

// Game thread, start of a frame: handles everything received.
void LockstepNet_Poll();

// Host (game thread).
int LockstepNet_ComputeEffectiveWindow(bool haveRtt, unsigned long long rttMs);
int LockstepNet_EffectiveWindow();
bool LockstepNet_MayRun(unsigned long long tick);
void LockstepNet_Grant(unsigned long long tick, int speed);
int LockstepNet_TakePauseToggles();
bool LockstepNet_TakePauseRequest(bool* outWantPaused);
int LockstepNet_TakeSpeedRequest(); // 0 = none (discrete speed 1..2)
int LockstepNet_MaxRemoteBoost();   // max active peer boost (0 or 1), 0 when host-only speed control
// Any thread: tells active player(s) the world is sent again (a re-sync).
void LockstepNet_SendResync();
void LockstepNet_SendResyncToPeer(int playerSlot);
// Any thread: a keepalive, and the max time since an active peer sent anything.
void LockstepNet_Ping();
unsigned long long LockstepNet_MsSinceReceived();
// The max round trip across active answered pings (false until at least one came back).
bool LockstepNet_RoundTrip(unsigned long long* ms);

struct LockstepFlow {
    unsigned long long behind;
    int stalls;                      // seconds with a wait since the session started
    unsigned long long msSinceStall; // ~0 when it never waited
};
LockstepFlow LockstepNet_Flow();
void LockstepNet_SendState(bool paused, int speed);

// Player (game thread).
bool LockstepNet_TakeGrant(unsigned long long tick, int* speed);
int LockstepNet_GrantBacklog(unsigned long long nextTick);
void LockstepNet_Ack(unsigned long long completed);
// Any thread: the host announced a re-sync (taken once).
bool LockstepNet_TakeResync();
void LockstepNet_SendPause(bool wantPaused);
void LockstepNet_SendPauseToggle();
void LockstepNet_SendSpeed(int speed);
// The host's pause and speed for the buttons; false until it sent them.
bool LockstepNet_HostState(bool* paused, int* speed);

// Both: commands (host: broadcast after `afterTick`; player: sent to the host).
void LockstepNet_SendCommand(int kind, unsigned long long afterTick, const void* data, size_t size);
// Both, after tick `tick`: the state summary for the comparison.
void LockstepNet_StateAfter(unsigned long long tick, const StateSummary& s);

// Non-simulation UI cursor & map ping sync across up to 10 players.
struct PartnerCursorInfo {
    bool valid = false;
    float x = 0.0f, y = 0.0f, z = 0.0f;
    float camX = 0.0f, camZ = 0.0f;
    float camPos[3] = {};
    float camLookAt[3] = {};
    ULONGLONG lastUpdateMs = 0ULL;
    bool hasPing = false;
    float pingX = 0.0f, pingY = 0.0f, pingZ = 0.0f;
    ULONGLONG pingReceivedMs = 0ULL;
    unsigned pingSeq = 0u;
    uint8_t playerSlot = 0;
    uint8_t colorIdx = 0;
    char playerName[48] = {};
    bool muted = false;
};
void LockstepNet_SendCursor(float x, float y, float z,
                            const float camPos[3], const float camLookAt[3],
                            bool isPing);
void LockstepNet_SendCursor(float x, float y, float z, float camX, float camZ, bool isPing);
PartnerCursorInfo LockstepNet_GetPartnerCursor();
void LockstepNet_GetPeerCursors(PartnerCursorInfo* outCursors, int maxCursors, int* outCount);
void LockstepNet_SetPeerMuted(int playerSlot, bool muted);

// Test helpers: evaluates state summary differences and builds the mismatch descriptor.
bool LockstepNet_CompareSummaryForTest(const StateSummary& a, const StateSummary& b, char* outWhat, size_t whatSize);
void LockstepNet_ResetCompareForTest();
void LockstepNet_CompareSummariesForTest(unsigned long long tick, const StateSummary& hostSum, const StateSummary& playerSum);

// Sends the client's compressed log bundle to the Host (on DESYNC, DISCONNECT, or CRASH).
void LockstepNet_SendClientLogs(const char* reason);

// Test helpers for verifying LsMessage 64 B inline SSO and batch inbox drain.
bool LockstepNet_TestMessageSsoForTest(size_t payloadBytes, bool* outIsInline, uint8_t* outFirstByte, uint8_t* outLastByte);
void LockstepNet_EnqueueInboxForTest(unsigned type, const void* data, size_t size);
void LockstepNet_EnqueueInboxFromPlayerForTest(unsigned type, int fromPlayerId, const void* data, size_t size);
