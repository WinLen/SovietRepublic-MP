// SPDX-License-Identifier: GPL-3.0-only
// Multiplayer session: joining a player into the host's running game and
// keeping track of whether that player is still there.
//
// Host: Host starts hosting and returns - the game keeps running while
// nobody is connected. When a player connects, both games are paused and
// locked behind the sync screen (ui/sync_block) while the host saves, packs
// and sends the world and the player unpacks and loads it. Then the live sync
// channels (build_sync, road_sync, terrain_sync) connect, the screens lift
// and both games resume together. The host keeps hosting: if the player
// leaves or the connection drops, it goes back to waiting for a player, until
// Stop hosting.
//
// Client: Connect pauses and locks the game at once and walks the same
// steps from the other side; the host's steps (saving, packing) are relayed
// so the sync screen always says what is happening. The session ends when
// the connection drops or on Disconnect.
//
// Before anything else both sides exchange version, protocol number and a
// CRC32 of their RepublicMP.dll (version.h); any difference refuses the join.
//
// One session runs at a time: Host/Connect are refused while one is active.
//
// Re-sync: both games simulate on their own, so vehicles, citizens,
// production and storage drift apart. The host can replace the player's world
// with its own again, by hand or every few minutes: it announces the re-sync
// on the build_sync channel, closes the live channels and listens again; the
// player, seeing the announcement instead of a drop, connects straight back
// and the normal join runs (both games pause, save, send, load).
#pragma once

#include "tesmio_plugin.h"
#include "../core/host_config.h"
#include "../core/version.h"
#include <cstdint>
#include <vector>
#include <string>

#define SAVE_SYNC_PORT 5556
#define SAVE_SYNC_TEST_HOST_IP REPUBLICMP_HOST_IP
#define SAVE_SYNC_RECEIVED_SUFFIX "_received"

enum SessionState {
    SESSION_IDLE = 0,
    SESSION_HOST_LISTENING,  // hosting in waiting lobby (0..N ready peers waiting for Start)
    SESSION_HOST_JOINING,    // launching lobby batch or executing fast T_join hot-join barrier
    SESSION_HOST_IN_GAME,    // live lockstep simulation running (accepts Mode=0 hot-join preflights)
    SESSION_CLIENT_JOINING,  // connecting / prechecking / receiving / loading (locked)
    SESSION_CLIENT_IN_GAME,  // in the host's game, live sync running
};

enum SessionJoinPhase : uint8_t {
    SESSION_JOIN_LOBBY           = 0,
    SESSION_JOIN_HOTJOIN         = 1,
    SESSION_JOIN_HOTJOIN_BARRIER = 2,
};

enum SessionHelloFlags : uint8_t {
    SESSION_HELLO_FLAG_NONE            = 0,
    SESSION_HELLO_FLAG_HOTJOIN_BARRIER = (1u << 0),
    SESSION_HELLO_FLAG_RECONNECT       = (1u << 1),
};

enum PeerJoinPhase : int {
    PEER_JOIN_EMPTY       = 0,
    PEER_JOIN_PRECHECKING = 1,
    PEER_JOIN_LOBBY_READY = 2,
    PEER_JOIN_PACKING     = 3,
    PEER_JOIN_STREAMING   = 4,
    PEER_JOIN_LOADING     = 5,
    PEER_JOIN_UPGRADED    = 6,
    PEER_JOIN_DROPPED     = 7,
};

void SaveSync_Bind(const TsmHost* host);

// Writes to tesmioloader.log and the in-game UI log.
void SaveStatus(const char* fmt, ...);

#pragma pack(push, 1)
struct SessionHelloV74 {
    char     magic[8];          // "RPMPSES" (0..7)
    int32_t  protocol;          // REPUBLICMP_PROTOCOL = 74 (8..11)
    char     version[16];       // REPUBLICMP_VERSION (12..27)
    uint32_t dllCrc;            // local RepublicMP.dll CRC32 (28..31)
    uint64_t steamId;           // 64-bit SteamID or 0 (32..39)
    uint64_t reconnectToken;    // per-instance 64-bit reconnect token (40..47)
    char     playerName[48];    // UTF-8 player name (48..95)
    uint8_t  preferredColorIdx; // 0..9 (96)
    uint8_t  requestedSlot;     // 0 = auto, or 2..10 (97)
    uint8_t  flags;             // SessionHelloFlags (98)
    uint8_t  reserved[29];      // zero padding (99..127)
};

struct SessionWelcomeV74 {
    char     magic[8];               // "RPMPSES" (0..7)
    int32_t  protocol;               // REPUBLICMP_PROTOCOL = 74 (8..11)
    char     version[16];            // REPUBLICMP_VERSION (12..27)
    uint32_t dllCrc;                 // Host RepublicMP.dll CRC32 (28..31)
    uint8_t  accepted;               // 1 = accepted, 0 = rejected (32)
    uint8_t  assignedPlayerSlot;     // 1..10 (33)
    uint8_t  assignedStateOwner;     // 1..2 (34)
    uint8_t  assignedColorIdx;       // 0..9 (35)
    uint8_t  curPlayers;             // 1..10 (36)
    uint8_t  maxPlayers;             // 2..10 (37)
    uint8_t  joinPhase;              // 0=Lobby, 1=HotJoin, 2=HotJoinBarrier (38)
    uint8_t  dlcMaskLocked;          // 1 when common DLC mask is locked post-load (39)
    uint32_t effectiveCommonDlcMask; // active/locked common DLC bitmask (40..43)
    int32_t  lockstep;               // 1 (44..47)
    int32_t  twoStatesMode;          // 0=OneState, 1=TwoStates (48..51)
    int32_t  expandBorders;          // 0/1 (52..55)
    float    borderHalfWidth;        // meters (56..59)
    int32_t  borderOrientation;      // 0=Vertical, 1=Diagonal (60..63)
    double   stateRub[2];            // 16B (64..79)
    double   stateUsd[2];            // 16B (80..95)
    uint64_t hostSteamId;            // 8B (96..103)
    char     hostPlayerName[48];     // 48B (104..151)
    char     rejectReason[95];       // 95B (152..246)
    uint8_t  speedControlMode;       // CoopSpeedControlMode 0..3 (247)
    uint64_t hotJoinTick;            // 8B (248..255) - T_join when hot-joining, else 0
};
#pragma pack(pop)

static_assert(sizeof(SessionHelloV74) == 128, "SessionHelloV74 wire size must be 128 bytes");
static_assert(sizeof(SessionWelcomeV74) == 256, "SessionWelcomeV74 wire size must be 256 bytes");

struct SaveSyncLobbyPeerRow {
    int      playerSlot;      // 1 = Host, 2..10 = Client
    uint8_t  colorIdx;        // 0..9
    int      phase;           // PeerJoinPhase
    bool     ready;           // true for Host, LOBBY_READY, or UPGRADED
    bool     isHost;          // true for slot 1
    bool     isReconnect;     // true if matched a DisconnectedSlotInfo
    int      transferPercent; // 0..100 during PACKING/STREAMING/LOADING, else -1
    float    speedMbSec;      // per-peer transfer speed in MB/s
    uint32_t dlcMask;         // peer's installed DLC bitmask
    uint64_t steamId;         // 64-bit SteamID or 0
    char     playerName[48];
    char     peerAddr[64];
    char     statusText[96];
};

struct SaveSyncHotJoinStatus {
    bool     active;
    bool     inBarrier;
    int      joiningCount;
    uint64_t barrierTick;
    char     latestPeerName[48];
    char     bannerText[128];
};

int      SaveSync_GetLobbyRoster(SaveSyncLobbyPeerRow* outRows, int maxRows);
bool     SaveSync_CanHostStartLobbyGame();
bool     SaveSync_RequestStartLobbyGame();
bool     SaveSync_HostKickPeer(int playerSlot);
bool     SaveSync_GetHotJoinStatus(SaveSyncHotJoinStatus* outStatus);
void     SaveSync_GetPlayerCounts(int* outCur, int* outMax);
int      SaveSync_GetLocalPlayerSlot();
void     SaveSync_SetExpectedAutoClientsForTest(int count);
int      SaveSync_GetExpectedAutoClients();
uint64_t SaveSync_GetLocalReconnectToken();
void     SaveSync_SetLocalReconnectTokenForTest(uint64_t token);
void     SaveSync_SetLocalPreferredColorIdx(uint8_t colorIdx);
uint8_t  SaveSync_GetLocalPreferredColorIdx();
bool     SaveSync_IsHostJoinSaveNameForTest(const char* name);

// True while a world is loaded (not the main menu, not mid-load).
bool SaveSync_IsWorldLoaded();

// True while the engine is loading a world save (load trigger pending, HookedLoadWorld executing, or save transfer unpacking).
bool SaveSync_IsWorldLoadInProgress();
void SaveSync_SetTestWorldLoadInProgress(bool inProgress);
// Sliding-window transfer speed calculator (monotonic byte clamp + 3s window + EMA).
struct SaveTransferSpeedSample {
    ULONGLONG tickMs;
    uint64_t bytesDone;
};

struct SaveTransferSpeedMeter {
    static constexpr int kCapacity = 16;
    static constexpr ULONGLONG kWindowMs = 3000ULL;
    static constexpr ULONGLONG kMinSampleIntervalMs = 150ULL;
    SaveTransferSpeedSample samples[kCapacity];
    int head;
    int count;
    uint64_t maxBytesSeen;
    ULONGLONG lastUpdateTick;
    float speedEmaMbSec;
};

void SaveSync_SpeedMeterReset(SaveTransferSpeedMeter* meter, ULONGLONG nowMs = 0);
float SaveSync_SpeedMeterUpdate(SaveTransferSpeedMeter* meter, uint64_t doneBytes, ULONGLONG nowMs);

void SaveSync_OnP2PFlushProgress(int queuedBytes, bool finished);

// Refused (no-op) while a session is active. Hosting needs a loaded world;
// leaving the world ends the session (SaveSync_Tick).
void SaveSync_StartHost();
void SaveSync_StartClient(const char* hostIp = nullptr); // nullptr = keep last IP

// Ends the session: stops hosting / leaves the host, closes the live sync
// channels. Waits (accept, connect, save, load) react within ~200ms.
void SaveSync_RequestDisconnect();

// Process-exit teardown: sets shutdown gate, requests disconnect, and waits for
// any active Host/Client session thread to exit cleanly before Winsock teardown.
void SaveSync_Shutdown(DWORD waitMs = 2000);
bool SaveSync_IsShuttingDown();

// Formats a normalized display target string ("host:effectivePort" or "steam:<id>")
// and indicates whether the target is a SteamID.
void SaveSync_FormatDisplayTarget(const char* rawTarget, unsigned short defaultPort,
                                  char* outDisplay, size_t outCap, bool* outIsSteam);

// Host, player in the game: re-sync now (no-op otherwise).
void SaveSync_RequestResync();

// Host: re-sync automatically every `minutes` minutes of live play (0 = off).
// Lockstep: re-sync this many seconds after the games differ (-1: never by itself).
void SaveSync_SetDesyncResyncSeconds(int seconds);
int SaveSync_GetDesyncResyncSeconds();
// Host: ms until that re-sync (0: none pending).
ULONGLONG SaveSync_GetMsUntilDesyncResync();
void SaveSync_SetAutoResyncMinutes(int minutes);
int SaveSync_GetAutoResyncMinutes();

// Host, player in the game: ms until the next automatic re-sync (0 = off).
ULONGLONG SaveSync_GetMsUntilAutoResync();

// Host, player in the game: ms since the player last received the world (join
// or re-sync); 0 = no player in the game.
ULONGLONG SaveSync_GetMsSinceWorldSent();

// True while a re-sync is under way (from the announcement to the player
// being back in the game).
bool SaveSync_IsResyncing();

// Client: the host announced a re-sync (build_sync receive thread).
void SaveSync_OnResyncAnnounced();

// Per-frame (game thread, Present hook): sends a requested announcement -
// build_sync only sends from the game thread.
void SaveSync_Tick();

// Host: run the next session in lockstep (both PCs simulate the same ticks;
// lockstep/lockstep_net). The player follows the host's choice.
void SaveSync_SetLockstep(bool on);
bool SaveSync_GetLockstep();
// Refuse a join when the two games' DLCs differ (on by default; a join goes ahead when either player turns it off).
void SaveSync_SetDlcCheck(bool on);
bool SaveSync_GetDlcCheck();
// Extracts a lowercase DLC token (e.g. "dlc3") from building or vehicle type name (e.g. "dlc3_school", "media_soviet/dlc3/vehicles/bus", "dlc1\\vehicles\\car"); returns false if not a DLC token.
bool SaveSync_ExtractDlcToken(const char* typeName, char* outToken, size_t outSize);
inline bool SaveSync_ExtractBuildingDlcToken(const char* typeName, char* outToken, size_t outSize) {
    return SaveSync_ExtractDlcToken(typeName, outToken, outSize);
}

// Strips optional engine prefixes ("media_soviet/", "MIRRORZ_", "shadow_g_", "shadow_") from a vehicle path/script string.
const char* SaveSync_StripVehicleNamePrefixes(const char* raw);

// True if a vehicle path (+0x000) or script name (+0x200) denotes free base-game CWC content or a Steam Workshop / WIP item.
bool SaveSync_IsBaseCwcOrWorkshopVehicleString(const char* raw);

// Safely reads a null-terminated ASCII string under SEH protection without page faults.
bool SaveSync_SafeReadAscii(const char* src, char* outBuf, size_t outBufSize);
inline bool SafeReadAsciiDirect(const char* src, char* outBuf, size_t outBufSize) {
    return SaveSync_SafeReadAscii(src, outBuf, outBufSize);
}

// Parses a comma-separated DLC string (e.g. "dlc2,dlc3") into bitmask (1 << (dlcNum - 1)).
uint32_t SaveSync_GetDlcMask(const char* dlcList);

// Formats human-readable DLC titles from bitmask (e.g. "Biomes (dlc2), Early Start (dlc3)").
void SaveSync_FormatDlcNames(uint32_t mask, char* out, size_t outSize);

// Returns the current session's host, client, and negotiated common DLC bitmasks.
void SaveSync_GetDlcMasks(uint32_t* outHostMask, uint32_t* outClientMask, uint32_t* outCommonMask);

// True if `dlcToken` (e.g. "dlc3") is present in a comma-separated DLC list (e.g. "dlc2,dlc3").
bool SaveSync_IsDlcTokenInList(const char* list, const char* dlcToken);

// True if placing `typeName` is allowed in the current session (blocks DLC buildings when the peer lacks that DLC).
bool SaveSync_CheckBuildingDlcAllowed(const char* typeName);

// True if purchasing/creating `vehicleTypePtr` (and all coupled trailers) is allowed in the current session.
bool SaveSync_CheckVehicleDlcAllowed(const void* vehicleTypePtr);

// The current session runs in lockstep.
bool SaveSync_IsLockstepSession();

SessionState SaveSync_GetState();
bool SaveSync_IsBusy();     // any state but SESSION_IDLE
bool SaveSync_IsHostRole(); // role of the current/last session
// Milliseconds since Host / Connect started the current session (0 when idle).
// The UI keeps its stop buttons disabled for a moment after a start, so a
// double click on Connect does not land on Disconnect.
ULONGLONG SaveSync_GetSessionAgeMs();
#define SAVE_SYNC_STOP_BUTTON_DELAY_MS 2000

static constexpr ULONGLONG LOCKSTEP_SILENCE_TCP_MS = 20000ULL;
static constexpr ULONGLONG LOCKSTEP_SILENCE_STEAM_MS = 20000ULL;
static constexpr ULONGLONG LOCKSTEP_SILENCE_WARN_MS = 4000ULL;
static constexpr DWORD SAVE_SYNC_LOAD_HEARTBEAT_INTERVAL_MS = 2000u;
static constexpr DWORD SAVE_SYNC_STEP7_UPGRADE_ACK_TIMEOUT_MS = 15000u;
static constexpr int SAVE_SYNC_STEP7_UPGRADE_CAPABLE = 77;

// Computes the Lockstep silence timeout budget (Steam P2P allows extra time for GNS route failover).
ULONGLONG SaveSync_ComputeLockstepSilenceTimeoutMs(bool isSteamP2P);

// The other player's IP (host: the connected player, client: the host), or "".
const char* SaveSync_GetPeerIp();

// Why the last session ended or failed ("" if it ended normally).
const char* SaveSync_GetLastError();

// This build's identity, as exchanged in the handshake.
const char* SaveSync_GetLocalVersion();
unsigned int SaveSync_GetLocalDllCrc();

const char* SaveSync_GetTargetIp();

// Kept for the debug UI; true while hosting with nobody connected.
bool SaveSync_IsHostAwaitingClient();

// True when another SOVIET64.exe instance on this same PC is currently hosting
// an open Co-op server in SESSION_HOST_LISTENING on 127.0.0.1:5556.
bool SaveSync_IsLocalPcHostWaiting();

// Pure predicate (used by runtime and unit tests): true when world edits (buildings,
// terrain digging/leveling, roads, demolition) and simulation ticks must be held.
bool SaveSync_ShouldBlockWorldEdits(int sessionState, bool inGameplay, bool syncBlockActive);

// True while the Co-op Waiting Lobby / Synchronization lock is active in gameplay.
bool SaveSync_IsWaitingLobbyActive();
bool SaveSync_HasPendingPreSaveCitizenScrub();
void SaveSync_DrainPreSaveCitizenScrubOnMainThread();

// Client unexpected Host disconnect state & modal (Pause + Guided Recovery UI).
struct ClientHostLostInfo {
    bool active;
    char hostAddress[64];
    char hostLabel[128];
    char reason[256];
    ULONGLONG lostTick;
};

bool SaveSync_IsClientHostLost();
bool SaveSync_GetClientHostLostInfo(ClientHostLostInfo* out);
void SaveSync_DismissClientHostLost();
bool SaveSync_ReconnectAfterHostLost();
bool SaveSync_ShouldRestoreClientHostLostOnJoinFailure(bool fromHostLost, bool worldLoaded, bool shuttingDown);
bool SaveSync_ShouldShowClientHostLostModal(int sessionState, bool worldLoaded, bool hostLostFlag);
bool SaveSync_ExitToMainMenu(unsigned char* exeBase = nullptr);
void SaveSync_SetClientHostLostForTest(bool active, const char* hostAddr = nullptr,
                                       const char* hostLabel = nullptr, const char* reason = nullptr);

// True when a partner had already joined this Host session earlier, dropped/disconnected,
// and the Host is now paused in SESSION_HOST_LISTENING waiting for them to reconnect.
bool SaveSync_IsWaitingForReconnect();

// True if at least one partner has connected to this Host session since SaveSync_StartHost().
bool SaveSync_HadPartnerInSession();

// Last partner address/name that was in the game before disconnecting (or "").
const char* SaveSync_GetLastPartnerPeer();

// Enforces speed = 0, timer paused byte = 1, and clears any selected build/dig/demolish tool
// and active drag on `exeBase` (or `g_exeBase` when `exeBase == nullptr`).
void SaveSync_EnforceWaitingLobbyHold(unsigned char* exeBase = nullptr);

// Rate-limited toast & log notification when a player attempts to build/dig/demolish while waiting.
void SaveSync_NotifyWaitingLobbyActionBlocked();

// Test-only state injection for unit tests in tests/test_main.cpp.
void SaveSync_SetTcpPortForTest(uint16_t port);
void SaveSync_SetTestSessionState(SessionState state, bool hadPartnerInSession = false,
                                  const char* lastPartnerPeer = nullptr);
void SaveSync_SetHostRoleForTest(bool isHost);
void SaveSync_SetClientLocalDlcMaskForTest(uint32_t mask);
void SaveSync_SetLobbyPeerForTest(int playerSlot, int phase, uint8_t colorIdx,
                                  const char* playerName, int transferPercent = -1,
                                  float speedMbSec = 0.0f);
void SaveSync_ClearLobbyPeersForTest();
void SaveSync_SetHotJoinBarrierForTest(bool inBarrier, uint64_t barrierTick);
void SaveSync_SetTestDlcLists(const char* hostList, const char* clientList);
void SaveSync_IsolateClientSettingsForTest(const char* destDir, bool rejoin);
void SaveSync_IsolateClientSettingsForTestEx(const char* destDir, bool rejoin, bool fromHostLostReconnect,
                                             const BYTE* exeBase = nullptr);
void SaveSync_ApplyPostLoadClientWorldSettingsForTest(unsigned char* exeBase, int twoStatesMode,
                                                      bool preserveClientUi, const int buildModeWords[4],
                                                      unsigned char preResyncAutoPopulate,
                                                      unsigned char preResyncAutoSearchOffices,
                                                      bool rejoin);
bool SaveSync_SerializeLiveToolco(const BYTE* exeBase, std::vector<uint8_t>* outBytes, size_t* outTotalOffices = nullptr);
uint64_t SaveSync_ComputeSaveWorldFingerprint(const char* saveDir);
bool SaveSync_PersistClientToolcoSnapshot(const BYTE* exeBase, const char* worldDirForFingerprint);
void SaveSync_SetActiveClientWorldFingerprintForTest(uint64_t fp);
uint64_t SaveSync_GetActiveClientWorldFingerprintForTest();
bool SaveSync_PreserveClientBackupForTest(const char* destDir, bool moveDir = false);
bool SaveSync_IsModSidecarSaveFile(const char* fileName, uint64_t fileSize);
bool SaveSync_IsDeferredModContextFile(const char* fileName, uint64_t fileSize);
size_t SaveSync_PruneStagingKeepModSidecars(const char* saveDir, bool includeModContextFiles = false);
size_t SaveSync_RestoreModSidecarsFromBackup(const char* backupDir, const char* destDir,
                                             bool includeModContextFiles = false);
bool SaveSync_WaitForDeferredModSidecarForTest(const char* saveDir, const char* fileName,
                                              DWORD maxWaitMs, DWORD pollIntervalMs = 50u,
                                              volatile bool* cancelFlag = nullptr);
bool SaveSync_GetGameSaveDirForTest(char* outPath, size_t outSize, const char* saveName);
bool SaveSync_ResolveGameSaveDir(HMODULE exeMod, const char* fallbackBaseDir,
                                 char* outPath, size_t outSize, const char* saveName);

// Pure helper for dual-window automation detection (testable without mutating process env).
bool SaveSync_DetectDualTestbedInputs(const char* roleEnv, const char* cmdLine, const char* exePath);

// Thin test helpers for wire SessionHello / SessionDlcs / ModSync verification.
bool SaveSync_VerifyPeerHelloForTest(const char* magic, int protocol, const char* version,
                                     unsigned int dllCrc, char* whyOut, size_t whyCap);
bool SaveSync_VerifyDlcListsForTest(const char* mineList, bool mineCheck,
                                    const char* peerList, bool peerCheck,
                                    char* whyOut, size_t whyCap);
bool SaveSync_ExchangeHelloOverSocketForTest(uintptr_t sock, bool isHost, char* whyOut, size_t whyCap);
bool SaveSync_ExchangeCustomHelloOverSocketForTest(uintptr_t sock, bool isHost,
                                                   const char* customMagic, int customProtocol,
                                                   const char* customVersion, unsigned int customDllCrc,
                                                   char* whyOut, size_t whyCap);
bool SaveSync_ExchangeHelloWithBorderOrientForTest(uintptr_t sock, bool isHost,
                                                   int* outPeerBorderOrient, int* outPeerMode,
                                                   float* outPeerBorderHalfWidth,
                                                   char* whyOut, size_t whyCap);
struct SaveDeltaManifest;
struct SaveDeltaStats;

bool SaveSync_ExchangeHandshakeOverSocketForTest(uintptr_t sock, bool isHost,
                                               const char* dlcList, bool dlcCheck,
                                               const char* activeSaveDir,
                                               char* whyOut, size_t whyCap);
bool SaveSync_ExchangeDeltaManifestForTest(uintptr_t sock, bool isHost,
                                           const char* clientBackupDir,
                                           SaveDeltaManifest* outHostManifest);
void SaveSync_ResetDisconnectForTest();
void SaveSync_SetSkipDeltaManifestOnceForTest(bool skip);
bool SaveSync_GetSkipDeltaManifestOnceForTest();
bool SaveSync_ClientApplyZipForTest(const char* zipPath, const char* backupDir,
                                    const char* destDir, SaveDeltaStats* outStats = nullptr);
void SaveSync_LogHostDeltaStatsForTest(const SaveDeltaStats& stats);
bool SaveSync_HostSignalLockstepReadyOnListenForTest(uintptr_t controlSock, unsigned short lockstepPort,
                                                    DWORD timeoutMs, uintptr_t* outAcceptedSock = nullptr);
bool SaveSync_ClientWaitHostLockstepReadyForTest(uintptr_t controlSock, DWORD timeoutMs);
void SaveSync_FormatWorldLoadHeartbeatText(bool isHostLoader, unsigned long long elapsedSec,
                                           bool russian, char* outBuf, size_t outCap);
bool SaveSync_SendWorldLoadHeartbeatForTest(uintptr_t controlSock, bool isHostLoader,
                                            unsigned long long elapsedSec);
bool SaveSync_HostUpgradeControlSocketToLockstepForTest(uintptr_t controlSock, DWORD readyTimeoutMs,
                                                        DWORD ackTimeoutMs = SAVE_SYNC_STEP7_UPGRADE_ACK_TIMEOUT_MS,
                                                        bool* outPeerRequestedFallback = nullptr);
bool SaveSync_ClientUpgradeControlSocketToLockstepForTest(uintptr_t controlSock, DWORD readyTimeoutMs,
                                                          bool* outHostRequestedFallback = nullptr);

// Stage 2 TDD helper verifying multi-peer HostStagingBatch coordinated Step 7 upgrade barrier,
// 2000ms MSG_STEP heartbeats, SyncBlock command guard, and idempotent slow-peer failure handling.
bool SaveSync_TestMultiPeerBatchBarrier();

// True when running in dual-window automation (REPUBLICMP_ROLE, CLI flags, or test-host/test-client).
bool SaveSync_IsDualTestbed();
inline bool IsDualTestbed() { return SaveSync_IsDualTestbed(); }

