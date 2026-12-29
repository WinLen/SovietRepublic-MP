// SPDX-License-Identifier: GPL-3.0-only
// See save_sync.h.
#include "save_sync.h"
#include "../core/version.h"
#include "../core/diag_log.h"
#include "../core/engine_rva.h"
#include "../core/safe_mem.h"
#include "game_speed.h"
#include "sync_check.h"
#include "two_states.h"
#include "mod_sync.h"
#include "coop_plugin_sync.h"
#include "../game/save_load.h"
#include "../save/save_zip.h"
#include "../save/save_delta.h"
#include "../ui/ui_log.h"
#include "../ui/sync_block.h"
#include "../ui/native_menu.h"
#include "../ui/lang.h"
#include "../third_party/miniz/miniz.h"
#include "../transport/network.h"
#include "../transport/lan_discovery.h"
#include "../transport/steam_p2p.h"
#include "../world_sync/buildings/build_sync.h"
#include "../world_sync/buildings/build_mode.h"
#include "../world_sync/networks/road_sync.h"
#include "../world_sync/terrain/terrain_sync.h"
#include "../determinism/determinism.h"
#include "../lockstep/commands.h"
#include "../lockstep/lockstep_net.h"
#include "../lockstep/purchase.h"
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <ctype.h>
#include <time.h>
#include <vector>
#include <string>
#include <algorithm>
#include <filesystem>
#include <system_error>
#include <atomic>

#pragma comment(lib, "User32.lib")

static std::atomic<bool> g_inSaveTransfer{false};
static std::atomic<bool> g_testWorldLoadInProgress{false};
static std::atomic<bool> g_skipDeltaManifestOnce{false};
static std::atomic<uint64_t> g_activeClientWorldFingerprint{0};

struct SaveTransferGuard {
    SaveTransferGuard() { g_inSaveTransfer.store(true, std::memory_order_relaxed); }
    ~SaveTransferGuard() { g_inSaveTransfer.store(false, std::memory_order_relaxed); }
};

#define SAVE_SYNC_CLIENT_STAGING_NAME "mp_syncsave_incoming"
#define JOIN_STEPS 7

#define RESYNC_ANNOUNCE_FLUSH_MS 500
#define RESYNC_REJOIN_TIMEOUT_MS 30000
#define RESYNC_RETRY_MS 500
#define LOCKSTEP_CONNECT_TIMEOUT_MS 180000

static constexpr DWORD HOTJOIN_BATCH_WINDOW_MS = 500u;
static constexpr DWORD HOTJOIN_VETERAN_BARRIER_TIMEOUT_MS = 15000u;
static constexpr DWORD LOBBY_HEARTBEAT_INTERVAL_MS = 2000u;
static constexpr int HOST_SEND_SEMAPHORE_PERMITS = 3;

static const char* const kResyncReason = "re-sync";
static const char* const kHotJoinBarrierReason = "hotjoin-barrier";

static std::atomic<DWORD> g_mainSimThreadId{0};
static std::atomic<DWORD> g_renderPresentThreadId{0};
static std::atomic<bool>  g_preSaveCitizenScrubPending{false};
static std::atomic<bool>  g_preSaveCitizenScrubDone{false};

static void OnSaveSyncSimStep()
{
    g_mainSimThreadId.store(GetCurrentThreadId(), std::memory_order_release);
}

bool SaveSync_InstallHooks();

void SaveSync_Bind(const TsmHost* host)
{
    TsmBind(host);
    static bool s_stepObserverRegistered = false;
    if (!s_stepObserverRegistered) {
        Determinism_AddStepObserver(&OnSaveSyncSimStep);
        s_stepObserverRegistered = true;
    }
    SaveSync_InstallHooks();
}

// ---------------------------------------------------------------------------
// Core Session State, Multi-Peer Slots & Local Identity
// ---------------------------------------------------------------------------

struct HostPeerSlot {
    int playerSlot = 0; // 2..10
    SOCKET controlSock = INVALID_SOCKET;
    HANDLE workerThread = nullptr;
    volatile bool cancelPeer = false;
    std::atomic<int> phase{PEER_JOIN_EMPTY};
    std::atomic<int> transferPercent{-1};
    uint64_t steamId = 0;
    uint64_t reconnectToken = 0;
    char playerName[48] = "";
    char peerAddr[64] = "";
    char statusText[96] = "";
    uint8_t colorIdx = 1;
    uint32_t dlcMask = 0;
    uint32_t handshakeCommonDlcMask = 0xFFFFFFFFu;
    bool isReconnect = false;
    bool expectingBarrierReconnect = false;
    bool isBarrierVeteran = false;
    ULONGLONG lastHeartbeatMs = 0;
    SaveDeltaManifest deltaManifest;
    SaveTransferSpeedMeter transferMeter = {};
};

struct DisconnectedSlotInfo {
    bool occupied = false;
    int playerSlot = 0; // 2..10
    uint64_t steamId = 0;
    uint64_t reconnectToken = 0;
    uint8_t colorIdx = 1;
    char playerName[48] = "";
    char peerAddr[64] = "";
    char dropReason[64] = "";
    ULONGLONG droppedTickMs = 0;
    bool hasSavedCam = false;
    float camPos[3] = {};
    float camLook[3] = {};
};

struct ClientSessionCtx {
    SOCKET controlSock = INVALID_SOCKET;
    std::atomic<int> assignedSlot{0};
    std::atomic<uint8_t> welcomeCurPlayers{2};
    std::atomic<uint8_t> welcomeMaxPlayers{2};
    std::atomic<uint32_t> localDlcMask{0};
    std::atomic<bool> inHotJoinBarrier{false};
    std::atomic<uint64_t> pendingBarrierTick{0};
    char hostPeerAddr[64] = "";
    char hostPlayerName[48] = "";
    uint64_t hostSteamId = 0;
    uint64_t transferTotalBytes = 0;
    SaveTransferSpeedMeter transferMeter = {};
};

static volatile SessionState g_state = SESSION_IDLE;
static volatile bool g_isHost = false;
static volatile bool g_hadPartnerInSession = false;

static INIT_ONCE g_saveSyncStrLockOnce = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_saveSyncStrLock;
static char g_targetIp[64] = SAVE_SYNC_TEST_HOST_IP;
static char g_cachedPeerIpDisplay[64] = "";
static char g_lastPartnerPeer[64] = "";
static char g_lastError[256] = "";
static ClientHostLostInfo g_clientHostLost = {};
static bool g_hostLostReconnectPending = false;
static ClientHostLostInfo g_hostLostReconnectSnapshot = {};

static volatile bool g_disconnectRequested = false;
static std::atomic<bool> g_processShuttingDown{false};

static INIT_ONCE g_peersLockOnce = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_peersLock;
static HostPeerSlot g_peers[LOCKSTEP_MAX_PEERS];
static DisconnectedSlotInfo g_disconnectedSlots[LOCKSTEP_MAX_PEERS];
static ClientSessionCtx g_clientCtx;

static std::atomic<bool> g_lobbyStartRequested{false};
static std::atomic<bool> g_inHotJoinBarrier{false};
static std::atomic<uint64_t> g_activeBarrierTick{0};
static std::atomic<ULONGLONG> g_firstHotJoinReadyMs{0};
static std::atomic<int> g_pendingAcceptWorkers{0};
static std::atomic<bool> g_hostManifestRefreshPending{false};

static std::atomic<uint64_t> g_localReconnectToken{0};
static std::atomic<uint8_t> g_localPreferredColorIdx{1};
static std::atomic<bool> g_hasCustomPreferredColor{false};
static std::atomic<int> g_expectedAutoClientsOverride{-1};

static INIT_ONCE g_sessionThreadLockOnce = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_sessionThreadLock;
static HANDLE g_sessionThread = nullptr;

static volatile ULONGLONG g_sessionStartTick = 0;

static volatile bool g_resyncRequested = false;
static volatile bool g_resyncSendNow = false;
static volatile bool g_resyncSent = false;
static volatile bool g_resyncAnnounced = false;
static volatile bool g_resyncing = false;
static volatile int g_autoResyncMinutes = 0;
static volatile int g_desyncResyncSeconds = 60;
static volatile ULONGLONG g_desyncSince = 0;
static volatile ULONGLONG g_lastWorldSentTick = 0;
static volatile bool g_lockstepChosen = true;
static volatile bool g_dlcCheck = true;
static volatile bool g_lockstep = true;

static std::atomic<uint16_t> g_testTcpPortOverride{0};
static HANDLE g_localHostOpenEvent = nullptr;

static void EnsurePeersLock()
{
    TsmEnsureCriticalSection(&g_peersLockOnce, &g_peersLock);
}

static uint16_t EffectiveSaveSyncPort()
{
    const uint16_t p = g_testTcpPortOverride.load(std::memory_order_acquire);
    return (p != 0) ? p : static_cast<uint16_t>(SAVE_SYNC_PORT);
}

static void FormatLocalHostOpenEventName(uint16_t port, char* outBuf, size_t outCap)
{
    _snprintf_s(outBuf, outCap, _TRUNCATE, "Local\\RepublicMP_LocalHostOpen_%u", static_cast<unsigned>(port));
}

void SaveSync_SetTcpPortForTest(uint16_t port)
{
    g_testTcpPortOverride.store(port, std::memory_order_release);
}

static void SetState(SessionState s)
{
    if (s == SESSION_HOST_LISTENING) {
        g_state = s;
        if (!g_localHostOpenEvent) {
            char evName[64] = {};
            FormatLocalHostOpenEventName(EffectiveSaveSyncPort(), evName, sizeof(evName));
            g_localHostOpenEvent = CreateEventA(nullptr, TRUE, TRUE, evName);
        } else {
            SetEvent(g_localHostOpenEvent);
        }
    } else {
        if (g_localHostOpenEvent) {
            ResetEvent(g_localHostOpenEvent);
            CloseHandle(g_localHostOpenEvent);
            g_localHostOpenEvent = nullptr;
        }
        g_state = s;
    }
}

bool SaveSync_IsLocalPcHostWaiting()
{
    if (g_state != SESSION_IDLE) return false;
    char evName[64] = {};
    FormatLocalHostOpenEventName(EffectiveSaveSyncPort(), evName, sizeof(evName));
    HANDLE h = OpenEventA(SYNCHRONIZE, FALSE, evName);
    if (!h) return false;
    const bool open = (WaitForSingleObject(h, 0) == WAIT_OBJECT_0);
    CloseHandle(h);
    return open;
}

static void WriteProtectedString(char* dst, size_t dstCap, const char* src)
{
    TsmEnsureCriticalSection(&g_saveSyncStrLockOnce, &g_saveSyncStrLock);
    EnterCriticalSection(&g_saveSyncStrLock);
    strncpy_s(dst, dstCap, src ? src : "", _TRUNCATE);
    LeaveCriticalSection(&g_saveSyncStrLock);
}

static void ReadProtectedString(const char* src, char* outBuf, size_t outCap)
{
    if (!outBuf || outCap == 0) return;
    TsmEnsureCriticalSection(&g_saveSyncStrLockOnce, &g_saveSyncStrLock);
    EnterCriticalSection(&g_saveSyncStrLock);
    strncpy_s(outBuf, outCap, src ? src : "", _TRUNCATE);
    LeaveCriticalSection(&g_saveSyncStrLock);
}

static void SetClientActiveSock(SOCKET s)
{
    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    g_clientCtx.controlSock = s;
    if (g_disconnectRequested && s != INVALID_SOCKET) {
        NetworkShutdownSocket(s);
    }
    LeaveCriticalSection(&g_peersLock);
}

static void ClearAndCloseClientActiveSock(SOCKET s)
{
    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    if (g_clientCtx.controlSock == s) {
        g_clientCtx.controlSock = INVALID_SOCKET;
    }
    LeaveCriticalSection(&g_peersLock);
    if (s != INVALID_SOCKET) {
        NetworkCloseSocket(s);
    }
}

static void SetClientHostPeerAddr(const char* ip)
{
    WriteProtectedString(g_cachedPeerIpDisplay, sizeof(g_cachedPeerIpDisplay), ip);
    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    strncpy_s(g_clientCtx.hostPeerAddr, sizeof(g_clientCtx.hostPeerAddr), ip ? ip : "", _TRUNCATE);
    LeaveCriticalSection(&g_peersLock);
}

static void SelfCloseCompletedSessionThreadIfCurrent()
{
    TsmEnsureCriticalSection(&g_sessionThreadLockOnce, &g_sessionThreadLock);
    EnterCriticalSection(&g_sessionThreadLock);
    if (g_sessionThread && GetThreadId(g_sessionThread) == GetCurrentThreadId()) {
        CloseHandle(g_sessionThread);
        g_sessionThread = nullptr;
    }
    LeaveCriticalSection(&g_sessionThreadLock);
}

static void JoinAndCloseSessionThread(DWORD waitMs)
{
    TsmEnsureCriticalSection(&g_sessionThreadLockOnce, &g_sessionThreadLock);
    EnterCriticalSection(&g_sessionThreadLock);
    HANDLE h = g_sessionThread;
    g_sessionThread = nullptr;
    LeaveCriticalSection(&g_sessionThreadLock);
    if (h) {
        if (GetThreadId(h) != GetCurrentThreadId()) {
            WaitForSingleObject(h, waitMs);
        }
        CloseHandle(h);
    }
}

static void SetLastPartnerPeer(const char* peer)
{
    WriteProtectedString(g_lastPartnerPeer, sizeof(g_lastPartnerPeer), peer);
}

static uint64_t GenerateReconnectToken64()
{
    LARGE_INTEGER qpc = {};
    QueryPerformanceCounter(&qpc);
    uint64_t x = static_cast<uint64_t>(qpc.QuadPart) ^
                 (static_cast<uint64_t>(GetCurrentProcessId()) << 32) ^
                 static_cast<uint64_t>(GetTickCount64());
    x ^= (x >> 30);
    x *= 0xBF58476D1CE4E5B9ULL;
    x ^= (x >> 27);
    x *= 0x94D049BB133111EBULL;
    x ^= (x >> 31);
    return (x != 0ULL) ? x : 0x52504D50544F4B31ULL;
}

uint64_t SaveSync_GetLocalReconnectToken()
{
    uint64_t cur = g_localReconnectToken.load(std::memory_order_acquire);
    if (cur != 0ULL) return cur;
    const uint64_t gen = GenerateReconnectToken64();
    if (g_localReconnectToken.compare_exchange_strong(cur, gen, std::memory_order_acq_rel)) {
        return gen;
    }
    return cur;
}

void SaveSync_SetLocalReconnectTokenForTest(uint64_t token)
{
    g_localReconnectToken.store(token, std::memory_order_release);
}

void SaveSync_SetLocalPreferredColorIdx(uint8_t colorIdx)
{
    g_localPreferredColorIdx.store(static_cast<uint8_t>(colorIdx % 10u), std::memory_order_release);
    g_hasCustomPreferredColor.store(true, std::memory_order_release);
}

uint8_t SaveSync_GetLocalPreferredColorIdx()
{
    return static_cast<uint8_t>(g_localPreferredColorIdx.load(std::memory_order_acquire) % 10u);
}

void SaveSync_SetExpectedAutoClientsForTest(int count)
{
    g_expectedAutoClientsOverride.store(count, std::memory_order_release);
}

int SaveSync_GetExpectedAutoClients()
{
    const int ov = g_expectedAutoClientsOverride.load(std::memory_order_acquire);
    if (ov >= 0) {
        return std::min(ov, LOCKSTEP_MAX_PEERS);
    }
    char envBuf[32] = {};
    if (GetEnvironmentVariableA("REPUBLICMP_AUTO_EXPECTED_CLIENTS", envBuf, sizeof(envBuf)) > 0 && envBuf[0]) {
        const int parsed = atoi(envBuf);
        if (parsed > 0) {
            return std::min(parsed, LOCKSTEP_MAX_PEERS);
        }
        return 0;
    }
    return SaveSync_IsDualTestbed() ? 1 : 0;
}

int SaveSync_GetLocalPlayerSlot()
{
    const SessionState st = g_state;
    if (st == SESSION_HOST_LISTENING || st == SESSION_HOST_JOINING || st == SESSION_HOST_IN_GAME) {
        return 1;
    }
    if (st == SESSION_CLIENT_JOINING || st == SESSION_CLIENT_IN_GAME) {
        const int lsSlot = LockstepNet_LocalPlayerId();
        if (lsSlot >= 1 && lsSlot <= LOCKSTEP_MAX_PLAYERS) return lsSlot;
        const int assigned = g_clientCtx.assignedSlot.load(std::memory_order_acquire);
        return (assigned >= 2 && assigned <= LOCKSTEP_MAX_PLAYERS) ? assigned : 0;
    }
    return LockstepNet_LocalPlayerId();
}

static void GetLocalPlayerDisplayName(char* outName, size_t outCap)
{
    if (!outName || outCap == 0) return;
    outName[0] = '\0';
    if (SteamP2P_IsAvailable()) {
        std::string persona = SteamP2P_GetLocalPersonaNameCopy();
        if (!persona.empty()) {
            strncpy_s(outName, outCap, persona.c_str(), _TRUNCATE);
            return;
        }
    }
    std::string lanName = LanDiscovery_GetLocalDisplayName();
    if (!lanName.empty()) {
        strncpy_s(outName, outCap, lanName.c_str(), _TRUNCATE);
        return;
    }
    strncpy_s(outName, outCap, g_isHost ? "Host" : "Player", _TRUNCATE);
}

static void ClearClientHostLost()
{
    TsmEnsureCriticalSection(&g_saveSyncStrLockOnce, &g_saveSyncStrLock);
    EnterCriticalSection(&g_saveSyncStrLock);
    memset(&g_clientHostLost, 0, sizeof(g_clientHostLost));
    LeaveCriticalSection(&g_saveSyncStrLock);
}

static void ClearHostLostReconnectState()
{
    TsmEnsureCriticalSection(&g_saveSyncStrLockOnce, &g_saveSyncStrLock);
    EnterCriticalSection(&g_saveSyncStrLock);
    g_hostLostReconnectPending = false;
    memset(&g_hostLostReconnectSnapshot, 0, sizeof(g_hostLostReconnectSnapshot));
    LeaveCriticalSection(&g_saveSyncStrLock);
}

static void SetHostLostReconnectPending(const ClientHostLostInfo& snap)
{
    TsmEnsureCriticalSection(&g_saveSyncStrLockOnce, &g_saveSyncStrLock);
    EnterCriticalSection(&g_saveSyncStrLock);
    g_clientHostLost.active = false;
    g_hostLostReconnectPending = true;
    g_hostLostReconnectSnapshot = snap;
    g_hostLostReconnectSnapshot.active = true;
    LeaveCriticalSection(&g_saveSyncStrLock);
}

static bool ConsumeHostLostReconnectSnapshot(ClientHostLostInfo* out)
{
    if (!out) return false;
    TsmEnsureCriticalSection(&g_saveSyncStrLockOnce, &g_saveSyncStrLock);
    EnterCriticalSection(&g_saveSyncStrLock);
    const bool pending = g_hostLostReconnectPending;
    if (pending) {
        *out = g_hostLostReconnectSnapshot;
    } else {
        memset(out, 0, sizeof(*out));
    }
    g_hostLostReconnectPending = false;
    memset(&g_hostLostReconnectSnapshot, 0, sizeof(g_hostLostReconnectSnapshot));
    LeaveCriticalSection(&g_saveSyncStrLock);
    return pending;
}

static void RecordClientHostLost(const char* addr, const char* label, const char* reason)
{
    TsmEnsureCriticalSection(&g_saveSyncStrLockOnce, &g_saveSyncStrLock);
    EnterCriticalSection(&g_saveSyncStrLock);
    g_clientHostLost.active = true;
    strncpy_s(g_clientHostLost.hostAddress, sizeof(g_clientHostLost.hostAddress), addr ? addr : "", _TRUNCATE);
    strncpy_s(g_clientHostLost.hostLabel, sizeof(g_clientHostLost.hostLabel),
              (label && label[0]) ? label : (addr ? addr : ""), _TRUNCATE);
    strncpy_s(g_clientHostLost.reason, sizeof(g_clientHostLost.reason), reason ? reason : "", _TRUNCATE);
    g_clientHostLost.lostTick = GetTickCount64();
    LeaveCriticalSection(&g_saveSyncStrLock);
}

static void RestoreHostLostAfterFailedReconnect(const ClientHostLostInfo& prior, const char* fallbackTarget,
                                                const char* reasonOverride)
{
    const char* addr = prior.hostAddress[0] ? prior.hostAddress : (fallbackTarget ? fallbackTarget : "");
    const char* label = prior.hostLabel[0] ? prior.hostLabel : addr;
    const char* lastErr = SaveSync_GetLastError();
    const char* reason = (reasonOverride && reasonOverride[0]) ? reasonOverride
                         : (lastErr && lastErr[0]) ? lastErr
                         : (prior.reason[0] ? prior.reason
                                            : Tr("Хост ещё не готов к подключению", "Host server is not ready yet"));
    RecordClientHostLost(addr, label, reason);
    SaveSync_EnforceWaitingLobbyHold();
}

static void SetSessionError(const char* fmt, ...)
{
    char body[256];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(body, sizeof(body), _TRUNCATE, fmt, ap);
    va_end(ap);
    WriteProtectedString(g_lastError, sizeof(g_lastError), body);
    if (body[0]) {
        TwoStates_AddToast(body, 3);
    }
}

void SaveStatus(const char* fmt, ...)
{
    char body[512];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(body, sizeof(body), _TRUNCATE, fmt, ap);
    va_end(ap);

    Logf("republicmp  STATUS: %s", body);
    UiLog_Add(body);
}

// ---------------------------------------------------------------------------
// Build Identity & Wire Handshake (SessionHelloV74 / SessionWelcomeV74)
// ---------------------------------------------------------------------------

static INIT_ONCE g_dllCrcOnce = INIT_ONCE_STATIC_INIT;
static unsigned int g_dllCrc = 0;

static BOOL CALLBACK ComputeLocalDllCrcOnce(PINIT_ONCE, PVOID, PVOID*)
{
    HMODULE self = nullptr;
    char path[MAX_PATH] = {};
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)&SaveSync_GetLocalDllCrc, &self) ||
        !GetModuleFileNameA(self, path, MAX_PATH)) {
        Logf("republicmp  SESSION: couldn't locate RepublicMP.dll for the build check");
        g_dllCrc = 0;
        return TRUE;
    }
    FILE* f = nullptr;
    if (fopen_s(&f, path, "rb") != 0 || !f) {
        Logf("republicmp  SESSION: couldn't read [%s] for the build check", path);
        g_dllCrc = 0;
        return TRUE;
    }
    std::vector<unsigned char> buf(64 * 1024);
    mz_ulong crc = MZ_CRC32_INIT;
    size_t n = 0;
    while ((n = fread(buf.data(), 1, buf.size(), f)) > 0) {
        crc = mz_crc32(crc, buf.data(), n);
    }
    fclose(f);
    g_dllCrc = static_cast<unsigned int>(crc);
    Logf("republicmp  SESSION: this build: version %s, protocol %d, dll crc %08X",
         REPUBLICMP_VERSION, REPUBLICMP_PROTOCOL, g_dllCrc);
    return TRUE;
}

unsigned int SaveSync_GetLocalDllCrc()
{
    InitOnceExecuteOnce(&g_dllCrcOnce, &ComputeLocalDllCrcOnce, nullptr, nullptr);
    return g_dllCrc;
}

const char* SaveSync_GetLocalVersion() { return REPUBLICMP_VERSION; }

enum SessionMsgCode {
    MSG_STEP = 0,
    MSG_FILE_FOLLOWS = 1,
    MSG_READY = 2,
    MSG_ABORT = 3,
    MSG_MOD_SYNC = 4,
    MSG_CLIENT_LOGS = 5,
    MSG_LOCKSTEP_UPGRADE = 6,
    MSG_LOCKSTEP_ACK = 7,
};

struct SessionMsg {
    int code;
    int step;
    int percent;
    char text[64];
};

static bool SendMsg(SOCKET sock, int code, int step, int percent, const char* text)
{
    SessionMsg m = {};
    m.code = code;
    m.step = step;
    m.percent = percent;
    strncpy_s(m.text, text ? text : "", _TRUNCATE);
    return NetworkSendExact(sock, &m, sizeof(m));
}

static bool RecvMsgEx(SOCKET sock, SessionMsg* m, volatile bool* cancelFlag)
{
    if (!NetworkRecvExact(sock, m, sizeof(*m), (cancelFlag != nullptr) ? cancelFlag : &g_disconnectRequested)) return false;
    m->text[sizeof(m->text) - 1] = 0;
    return true;
}

static bool RecvMsg(SOCKET sock, SessionMsg* m)
{
    return RecvMsgEx(sock, m, &g_disconnectRequested);
}

static void MakeHelloV74(SessionHelloV74* h, uint8_t requestedSlot = 0, uint8_t flags = SESSION_HELLO_FLAG_NONE)
{
    memset(h, 0, sizeof(*h));
    memcpy(h->magic, "RPMPSES", 8);
    h->protocol = REPUBLICMP_PROTOCOL;
    strncpy_s(h->version, sizeof(h->version), REPUBLICMP_VERSION, _TRUNCATE);
    h->dllCrc = SaveSync_GetLocalDllCrc();
    h->steamId = SteamP2P_IsAvailable() ? SteamP2P_GetLocalSteamId() : 0ULL;
    h->reconnectToken = SaveSync_GetLocalReconnectToken();
    GetLocalPlayerDisplayName(h->playerName, sizeof(h->playerName));
    h->preferredColorIdx = g_hasCustomPreferredColor.load(std::memory_order_acquire)
        ? SaveSync_GetLocalPreferredColorIdx()
        : 0xFFu;
    h->requestedSlot = requestedSlot;
    h->flags = flags;
}

static void MakeWelcomeV74(SessionWelcomeV74* w, bool isResync)
{
    memset(w, 0, sizeof(*w));
    memcpy(w->magic, "RPMPSES", 8);
    w->protocol = REPUBLICMP_PROTOCOL;
    strncpy_s(w->version, sizeof(w->version), REPUBLICMP_VERSION, _TRUNCATE);
    w->dllCrc = SaveSync_GetLocalDllCrc();
    w->accepted = 1u;
    w->assignedPlayerSlot = 2u;
    w->assignedStateOwner = (TwoStates_GetMode() == COOP_MODE_TWO_STATES) ? 2u : 1u;
    w->assignedColorIdx = 1u;
    w->curPlayers = 1u;
    w->maxPlayers = static_cast<uint8_t>(TwoStates_GetEffectiveMaxPlayers());
    w->joinPhase = SESSION_JOIN_LOBBY;
    w->dlcMaskLocked = ModSync_IsSessionDlcMaskLocked() ? 1u : 0u;
    w->effectiveCommonDlcMask = ModSync_GetActiveCommonDlcMask();
    w->lockstep = 1;
    w->twoStatesMode = TwoStates_GetMode();
    w->expandBorders = TwoStates_GetExpandBorders() ? 1 : 0;
    w->borderHalfWidth = TwoStates_GetBorderHalfWidth();
    w->borderOrientation = TwoStates_GetBorderOrientation();
    TwoStates_PrepareHostSave(isResync, w->stateRub, w->stateUsd);
    w->hostSteamId = SteamP2P_IsAvailable() ? SteamP2P_GetLocalSteamId() : 0ULL;
    GetLocalPlayerDisplayName(w->hostPlayerName, sizeof(w->hostPlayerName));
    w->speedControlMode = static_cast<uint8_t>(TwoStates_GetSpeedControlMode());
    w->hotJoinTick = 0ULL;
}

static bool HelloHeaderMatches(const char magic[8], int32_t protocol,
                               const char version[16], uint32_t dllCrc,
                               char* why, size_t whySize)
{
    if (why && whySize > 0) why[0] = '\0';
    if (memcmp(magic, "RPMPSES", 8) != 0) {
        _snprintf_s(why, whySize, _TRUNCATE, "%s",
                    Tr("несовместимая версия RepublicMP у второго игрока",
                       "the other side is not a compatible RepublicMP (old build?)"));
        return false;
    }
    char peerVersion[17] = {};
    memcpy(peerVersion, version, 16);
    if (protocol != REPUBLICMP_PROTOCOL || strcmp(peerVersion, REPUBLICMP_VERSION) != 0 ||
        dllCrc != SaveSync_GetLocalDllCrc()) {
        _snprintf_s(why, whySize, _TRUNCATE,
                    Tr("разные сборки RepublicMP: у вас %s (протокол %d, crc %08X), у партнёра %s (протокол %d, crc %08X). "
                       "Обновите RepublicMP.dll до одной версии",
                       "different RepublicMP builds - yours %s (protocol %d, crc %08X), theirs %s (protocol %d, crc %08X). "
                       "Both players need the same RepublicMP.dll"),
                    REPUBLICMP_VERSION, REPUBLICMP_PROTOCOL, SaveSync_GetLocalDllCrc(),
                    peerVersion, protocol, dllCrc);
        return false;
    }
    return true;
}

static void FormatFileFollowsMeta(uint32_t lockedDlcMask, uint64_t joinTick, int slot,
                                  int speedControlMode, char* outBuf, size_t outCap)
{
    _snprintf_s(outBuf, outCap, _TRUNCATE, "DLC=%08X;TICK=%llu;SLOT=%d;speed_mode=%d",
                static_cast<unsigned>(lockedDlcMask),
                static_cast<unsigned long long>(joinTick),
                slot,
                ClampCoopSpeedControlMode(speedControlMode));
}

static bool TryParseBoundedMetaTagInt(const char* text, const char* tag,
                                      int minVal, int maxVal, int* outVal)
{
    const char* found = strstr(text, tag);
    if (!found) return false;
    int parsed = 0;
    if (sscanf_s(found + strlen(tag), "%d", &parsed) != 1) return false;
    if (parsed < minVal || parsed > maxVal) return false;
    if (outVal) *outVal = parsed;
    return true;
}

static void ParseFileFollowsMeta(const char* text,
                                 bool* outHasDlc, uint32_t* outDlcMask,
                                 bool* outHasTick, uint64_t* outJoinTick,
                                 int* outSlot,
                                 bool* outHasSpeedMode = nullptr, int* outSpeedMode = nullptr)
{
    if (outHasDlc) *outHasDlc = false;
    if (outHasTick) *outHasTick = false;
    if (outHasSpeedMode) *outHasSpeedMode = false;
    if (!text || !text[0]) return;

    const char* dlcTag = strstr(text, "DLC=");
    unsigned parsedDlc = 0u;
    if (dlcTag && sscanf_s(dlcTag + 4, "%x", &parsedDlc) == 1) {
        if (outHasDlc) *outHasDlc = true;
        if (outDlcMask) *outDlcMask = static_cast<uint32_t>(parsedDlc);
    }
    const char* tickTag = strstr(text, "TICK=");
    unsigned long long parsedTick = 0ULL;
    if (tickTag && sscanf_s(tickTag + 5, "%llu", &parsedTick) == 1) {
        if (outHasTick) *outHasTick = true;
        if (outJoinTick) *outJoinTick = static_cast<uint64_t>(parsedTick);
    }
    (void)TryParseBoundedMetaTagInt(text, "SLOT=", 2, LOCKSTEP_MAX_PLAYERS, outSlot);
    int parsedSpeed = 0;
    if (TryParseBoundedMetaTagInt(text, "speed_mode=", COOP_SPEED_HOST_ONLY, COOP_SPEED_FULL_EQUAL, &parsedSpeed)) {
        if (outHasSpeedMode) *outHasSpeedMode = true;
        if (outSpeedMode) *outSpeedMode = parsedSpeed;
    }
}

// ---------------------------------------------------------------------------
// Live Sync Channel Reset & Telemetry
// ---------------------------------------------------------------------------

static void ClearSessionDlcState();

static void ResetChannels()
{
    BuildSync_Reset();
    RoadSync_Reset();
    TerrainSync_Reset();
    LockstepNet_Close();
    Determinism_EndSession();
    ClearSessionDlcState();
}

ULONGLONG SaveSync_ComputeLockstepSilenceTimeoutMs(bool isSteamP2P)
{
    return isSteamP2P ? LOCKSTEP_SILENCE_STEAM_MS : LOCKSTEP_SILENCE_TCP_MS;
}

static void LogLockstepTransportDiag(const char* eventTag, const char* role,
                                     const char* reason, ULONGLONG silenceMs, ULONGLONG limitMs)
{
    char diag[384] = {};
    LockstepNet_FormatTransportDiag(diag, sizeof(diag));
    if (reason != nullptr && reason[0] != '\0') {
        Logf("republicmp  [LOCKSTEP_NET] %s role=%s reason=%s silenceMs=%llu limitMs=%llu %s",
             eventTag, role, reason,
             static_cast<unsigned long long>(silenceMs),
             static_cast<unsigned long long>(limitMs),
             diag);
    } else {
        Logf("republicmp  [LOCKSTEP_NET] %s role=%s silenceMs=%llu limitMs=%llu %s",
             eventTag, role,
             static_cast<unsigned long long>(silenceMs),
             static_cast<unsigned long long>(limitMs),
             diag);
    }
}

// ---------------------------------------------------------------------------
// Transfer Speed Meter & Progress Callbacks
// ---------------------------------------------------------------------------

static std::atomic<bool> g_ackPacedSaveTransfer{false};

struct AckPacedTransferGuard {
    AckPacedTransferGuard() { g_ackPacedSaveTransfer.store(true, std::memory_order_release); }
    ~AckPacedTransferGuard() { g_ackPacedSaveTransfer.store(false, std::memory_order_release); }
};

void SaveSync_SpeedMeterReset(SaveTransferSpeedMeter* meter, ULONGLONG nowMs)
{
    if (!meter) return;
    memset(meter, 0, sizeof(*meter));
    if (nowMs > 0) {
        meter->samples[0].tickMs = nowMs;
        meter->samples[0].bytesDone = 0;
        meter->count = 1;
        meter->lastUpdateTick = nowMs;
    }
}

float SaveSync_SpeedMeterUpdate(SaveTransferSpeedMeter* meter, uint64_t doneBytes, ULONGLONG nowMs)
{
    if (!meter) return 0.0f;
    if (doneBytes > meter->maxBytesSeen) {
        meter->maxBytesSeen = doneBytes;
    }
    const uint64_t monotonicDone = meter->maxBytesSeen;
    if (meter->count == 0) {
        meter->head = 0;
        meter->count = 1;
        meter->samples[0] = { nowMs, monotonicDone };
        meter->lastUpdateTick = nowMs;
        return 0.0f;
    }
    const ULONGLONG dtLast = (nowMs >= meter->lastUpdateTick) ? (nowMs - meter->lastUpdateTick) : 0ULL;
    if (dtLast < SaveTransferSpeedMeter::kMinSampleIntervalMs) {
        return meter->speedEmaMbSec;
    }

    int insertPos = (meter->head + meter->count) % SaveTransferSpeedMeter::kCapacity;
    if (meter->count == SaveTransferSpeedMeter::kCapacity) {
        insertPos = meter->head;
        meter->head = (meter->head + 1) % SaveTransferSpeedMeter::kCapacity;
    } else {
        ++meter->count;
    }
    meter->samples[insertPos] = { nowMs, monotonicDone };

    int baselinePos = (meter->head + meter->count - 2) % SaveTransferSpeedMeter::kCapacity;
    for (int i = 0; i < meter->count - 1; ++i) {
        const int pos = (meter->head + i) % SaveTransferSpeedMeter::kCapacity;
        const ULONGLONG age = (nowMs >= meter->samples[pos].tickMs) ? (nowMs - meter->samples[pos].tickMs) : 0ULL;
        if (age <= SaveTransferSpeedMeter::kWindowMs && age >= SaveTransferSpeedMeter::kMinSampleIntervalMs) {
            baselinePos = pos;
            break;
        }
    }

    const SaveTransferSpeedSample& base = meter->samples[baselinePos];
    const ULONGLONG winDt = (nowMs > base.tickMs) ? (nowMs - base.tickMs) : 0ULL;
    if (winDt >= SaveTransferSpeedMeter::kMinSampleIntervalMs) {
        const uint64_t dBytes = (monotonicDone > base.bytesDone) ? (monotonicDone - base.bytesDone) : 0ULL;
        const double instMbSec = (static_cast<double>(dBytes) / (1024.0 * 1024.0)) /
                                 (static_cast<double>(winDt) / 1000.0);
        if (meter->speedEmaMbSec <= 0.001f) {
            meter->speedEmaMbSec = static_cast<float>(instMbSec);
        } else {
            meter->speedEmaMbSec = 0.7f * meter->speedEmaMbSec + 0.3f * static_cast<float>(instMbSec);
        }
    }
    meter->lastUpdateTick = nowMs;
    return meter->speedEmaMbSec;
}

static uint64_t GetFileSize64(const char* path)
{
    if (!path || !path[0]) return 0;
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (GetFileAttributesExA(path, GetFileExInfoStandard, &fad)) {
        LARGE_INTEGER size;
        size.LowPart = fad.nFileSizeLow;
        size.HighPart = static_cast<LONG>(fad.nFileSizeHigh);
        return static_cast<uint64_t>(size.QuadPart);
    }
    return 0;
}

void SaveSync_OnP2PFlushProgress(int queuedBytes, bool finished)
{
    if (g_ackPacedSaveTransfer.load(std::memory_order_acquire)) return;
    if (!g_inSaveTransfer.load(std::memory_order_relaxed)) return;
    const uint64_t totalBytes = g_clientCtx.transferTotalBytes;
    if (totalBytes == 0) return;

    if (finished || queuedBytes <= 0) {
        const float spd = SaveSync_SpeedMeterUpdate(&g_clientCtx.transferMeter, totalBytes, GetTickCount64());
        SyncBlock_SetPercentEx(100, 0LL, static_cast<int64_t>(totalBytes), spd);
        return;
    }
    const uint64_t done = (totalBytes > static_cast<uint64_t>(queuedBytes))
        ? (totalBytes - static_cast<uint64_t>(queuedBytes))
        : 0ULL;
    int percent = static_cast<int>((done * 100ULL) / totalBytes);
    if (percent > 99) percent = 99;
    const float spd = SaveSync_SpeedMeterUpdate(&g_clientCtx.transferMeter, done, GetTickCount64());
    SyncBlock_SetPercentEx(percent, static_cast<int64_t>(queuedBytes), static_cast<int64_t>(totalBytes), spd);
}

bool SaveSync_InstallHooks()
{
    return true;
}

struct ProgressCtx {
    SOCKET relaySock = INVALID_SOCKET;
    int step = 0;
    const char* text = nullptr;
    int lastRelayed = -100;
    SaveTransferSpeedMeter* meter = nullptr;
    std::atomic<int>* peerPercentOut = nullptr;
    bool updateSyncBlock = true;
    bool lockPeersForMeter = false;
};

static void OnProgress(ProgressCtx* ctx, unsigned long long done, unsigned long long total)
{
    if (total == 0) return;
    int percent = static_cast<int>((done * 100ULL) / total);
    if (percent > 100) percent = 100;

    float spd = 0.0f;
    if (ctx && ctx->meter) {
        if (ctx->lockPeersForMeter) {
            EnsurePeersLock();
            EnterCriticalSection(&g_peersLock);
            spd = SaveSync_SpeedMeterUpdate(ctx->meter, done, GetTickCount64());
            LeaveCriticalSection(&g_peersLock);
        } else {
            spd = SaveSync_SpeedMeterUpdate(ctx->meter, done, GetTickCount64());
        }
    }
    if (ctx && ctx->peerPercentOut) {
        ctx->peerPercentOut->store(percent, std::memory_order_release);
    }
    if (!ctx || ctx->updateSyncBlock) {
        const int64_t queued = static_cast<int64_t>(total > done ? total - done : 0ULL);
        SyncBlock_SetPercentEx(percent, queued, static_cast<int64_t>(total), spd);
    }
    if (ctx && ctx->relaySock != INVALID_SOCKET && (percent / 10) != (ctx->lastRelayed / 10)) {
        ctx->lastRelayed = percent;
        SendMsg(ctx->relaySock, MSG_STEP, ctx->step, percent, ctx->text);
    }
}

static void NetworkProgressCb(unsigned long long done, unsigned long long total, void* userData)
{
    OnProgress(static_cast<ProgressCtx*>(userData), done, total);
}

static void ZipProgressCb(size_t done, size_t total, void* userData)
{
    OnProgress(static_cast<ProgressCtx*>(userData),
               static_cast<unsigned long long>(done),
               static_cast<unsigned long long>(total));
}

// ---------------------------------------------------------------------------
// Paths, Staging Naming & Mod Sidecars
// ---------------------------------------------------------------------------

bool SaveSync_ResolveGameSaveDir(HMODULE exeMod, const char* fallbackBaseDir,
                                 char* outPath, size_t outSize, const char* saveName)
{
    if (!outPath || outSize == 0 || !saveName) return false;
    outPath[0] = '\0';
    if (_strnicmp(saveName, "save\\", 5) == 0 || _strnicmp(saveName, "save/", 5) == 0) {
        saveName += 5;
    }

    char rootDir[MAX_PATH] = {};
    auto tryModuleDir = [&](HMODULE mod) -> bool {
        char exePath[MAX_PATH] = {};
        const DWORD len = GetModuleFileNameA(mod, exePath, MAX_PATH);
        if (len == 0 || len >= MAX_PATH) return false;
        char* lastSlash = strrchr(exePath, '\\');
        if (!lastSlash) return false;
        *lastSlash = '\0';
        strncpy_s(rootDir, sizeof(rootDir), exePath, _TRUNCATE);
        return rootDir[0] != '\0';
    };

    bool hasRoot = (exeMod != nullptr && tryModuleDir(exeMod));
    if (!hasRoot && fallbackBaseDir && fallbackBaseDir[0] != '\0') {
        strncpy_s(rootDir, sizeof(rootDir), fallbackBaseDir, _TRUNCATE);
        hasRoot = (rootDir[0] != '\0');
    }
    if (!hasRoot) {
        hasRoot = tryModuleDir(nullptr);
    }
    if (!hasRoot) return false;

    return _snprintf_s(outPath, outSize, _TRUNCATE, "%s\\media_soviet\\save\\%s", rootDir, saveName) >= 0;
}

static bool GetGameSaveDir(char* outPath, size_t outSize, const char* saveName)
{
    return SaveSync_ResolveGameSaveDir(g_exe, g_baseDir, outPath, outSize, saveName);
}

bool SaveSync_GetGameSaveDirForTest(char* outPath, size_t outSize, const char* saveName)
{
    return GetGameSaveDir(outPath, outSize, saveName);
}

static void GenerateRandomSaveTag(char* outTag, size_t outCap)
{
    static std::atomic<uint32_t> s_seq{1};
    const uint32_t seq = s_seq.fetch_add(1u, std::memory_order_relaxed);
    const unsigned tag = static_cast<unsigned>(GetTickCount()) ^
                         (seq * 2654435761u) ^
                         static_cast<unsigned>(GetCurrentThreadId() << 8);
    _snprintf_s(outTag, outCap, _TRUNCATE, "%08x", tag);
}

static bool Is8HexDigits(const char* s, size_t len)
{
    if (!s || len != 8u) return false;
    for (size_t i = 0; i < 8u; ++i) {
        if (!isxdigit(static_cast<unsigned char>(s[i]))) return false;
    }
    return true;
}

static bool IsHostJoinSaveName(const std::string& name)
{
    static constexpr const char* kBasePrefix = "mp_syncsave_";
    static constexpr const char* kHostPrefix = "mp_syncsave_host_";
    static constexpr const char* kColdPrefix = "mp_syncsave_cold_";
    static constexpr const char* kPeerPrefix = "mp_syncsave_peer_";

    const char* s = name.c_str();
    const size_t n = name.size();
    if (_strnicmp(s, kHostPrefix, 17) == 0) {
        return Is8HexDigits(s + 17, n - 17);
    }
    if (_strnicmp(s, kColdPrefix, 17) == 0) {
        return Is8HexDigits(s + 17, n - 17);
    }
    if (_strnicmp(s, kPeerPrefix, 17) == 0) {
        const char* p = s + 17;
        int slotVal = 0;
        int digits = 0;
        while (*p >= '0' && *p <= '9' && digits < 3) {
            slotVal = slotVal * 10 + (*p - '0');
            ++p;
            ++digits;
        }
        if (digits == 0 || slotVal < 1 || slotVal > LOCKSTEP_MAX_PLAYERS || *p != '_') {
            return false;
        }
        ++p;
        return Is8HexDigits(p, static_cast<size_t>((s + n) - p));
    }
    if (_strnicmp(s, kBasePrefix, 12) == 0) {
        return Is8HexDigits(s + 12, n - 12);
    }
    return false;
}

bool SaveSync_IsHostJoinSaveNameForTest(const char* name)
{
    return name ? IsHostJoinSaveName(std::string(name)) : false;
}

static void KeepOnlyNewestHostSave(const char* newSaveDir)
{
    std::error_code ec;
    const std::filesystem::path keep(newSaveDir);
    std::filesystem::directory_iterator it(keep.parent_path(), ec), end;
    int deleted = 0;
    for (; !ec && it != end; it.increment(ec)) {
        if (!it->is_directory(ec)) continue;
        const std::string name = it->path().filename().string();
        if (!IsHostJoinSaveName(name) || _stricmp(name.c_str(), keep.filename().string().c_str()) == 0) continue;
        std::error_code rm;
        std::filesystem::remove_all(it->path(), rm);
        if (rm) {
            Logf("republicmp  SESSION: couldn't delete the old join save [%s]: %s", name.c_str(), rm.message().c_str());
        } else {
            ++deleted;
        }
    }
    if (deleted) {
        Logf("republicmp  SESSION: deleted %d old join save(s)", deleted);
    }
}

static bool IsSyncSaveStagingEntryName(const std::string& name)
{
    if (IsHostJoinSaveName(name)) return true;
    if (_stricmp(name.c_str(), SAVE_SYNC_CLIENT_STAGING_NAME SAVE_SYNC_RECEIVED_SUFFIX) == 0) return true;
    static constexpr size_t kZipSuffixLen = 15u; // ".republicmp.zip"
    if (name.size() > kZipSuffixLen &&
        _stricmp(name.c_str() + name.size() - kZipSuffixLen, ".republicmp.zip") == 0) {
        const std::string stem = name.substr(0, name.size() - kZipSuffixLen);
        if (_stricmp(stem.c_str(), SAVE_SYNC_CLIENT_STAGING_NAME) == 0 ||
            IsHostJoinSaveName(stem) ||
            _strnicmp(stem.c_str(), "mp_syncsave_", 12) == 0) {
            return true;
        }
    }
    return false;
}

static void CleanupSyncSaveStagingDirsOnShutdown()
{
    char stagingPath[MAX_PATH] = {};
    if (!GetGameSaveDir(stagingPath, sizeof(stagingPath), SAVE_SYNC_CLIENT_STAGING_NAME)) return;
    std::error_code ec;
    const std::filesystem::path saveBankDir = std::filesystem::path(stagingPath).parent_path();
    if (!std::filesystem::exists(saveBankDir, ec) || !std::filesystem::is_directory(saveBankDir, ec)) return;

    std::vector<std::filesystem::path> staleEntries;
    std::filesystem::directory_iterator it(saveBankDir, ec), end;
    for (; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (IsSyncSaveStagingEntryName(name)) {
            staleEntries.push_back(it->path());
        }
    }
    for (const std::filesystem::path& p : staleEntries) {
        std::error_code rmEc;
        std::filesystem::remove_all(p, rmEc);
    }
}

static constexpr uint64_t kMaxModSidecarSaveBytes = 4ULL * 1024ULL * 1024ULL;
static constexpr uint64_t kMaxModContextSaveBytes = 512ULL * 1024ULL;

static const char* ExtractSafeSidecarLeafName(const char* fileName)
{
    if (!fileName || fileName[0] == '\0') return nullptr;
    if (fileName[0] == '/' || fileName[0] == '\\') return nullptr;

    const char* segStart = fileName;
    for (const char* p = fileName;; ++p) {
        const unsigned char ch = static_cast<unsigned char>(*p);
        if (ch == ':') return nullptr;
        if (ch != '\0' && ch < 0x20u) return nullptr;
        if (ch == '/' || ch == '\\' || ch == '\0') {
            const size_t segLen = static_cast<size_t>(p - segStart);
            if (segLen == 0u || segStart[0] == '.') return nullptr;
            if (ch == '\0') return segStart;
            segStart = p + 1;
        }
    }
}

static bool IsEngineOrRepublicMpSaveTextFile(const char* leaf)
{
    if (_strnicmp(leaf, "republicmp_", 11) == 0) return true;
    static const char* const kEngineTextFiles[] = {
        "script.ini",
        "stats.ini",
        "settinglock.ini",
        "city_names.txt",
    };
    for (const char* name : kEngineTextFiles) {
        if (_stricmp(leaf, name) == 0) return true;
    }
    return false;
}

static bool HasModSidecarExtension(const char* leaf)
{
    const char* dot = strrchr(leaf, '.');
    if (!dot || dot == leaf) return false;
    static const char* const kSidecarExts[] = {
        ".ini",
        ".cfg",
        ".json",
        ".txt",
        ".xml",
        ".toml",
    };
    for (const char* ext : kSidecarExts) {
        if (_stricmp(dot, ext) == 0) return true;
    }
    return false;
}

bool SaveSync_IsModSidecarSaveFile(const char* fileName, uint64_t fileSize)
{
    if (fileSize > kMaxModSidecarSaveBytes) return false;
    const char* leaf = ExtractSafeSidecarLeafName(fileName);
    if (!leaf || IsEngineOrRepublicMpSaveTextFile(leaf)) return false;
    return HasModSidecarExtension(leaf);
}

bool SaveSync_IsDeferredModContextFile(const char* fileName, uint64_t fileSize)
{
    if (fileSize > kMaxModContextSaveBytes) return false;
    const char* leaf = ExtractSafeSidecarLeafName(fileName);
    if (!leaf || leaf != fileName) return false;
    return (_stricmp(leaf, "script.ini") == 0 || _stricmp(leaf, "namepoints.bin") == 0);
}

static bool ShouldPreserveStagingFile(const char* relStr, uint64_t fileSize, bool includeModContextFiles)
{
    if (SaveSync_IsModSidecarSaveFile(relStr, fileSize)) return true;
    return includeModContextFiles && SaveSync_IsDeferredModContextFile(relStr, fileSize);
}

static bool ProbeNonEmptyRegularFile(const std::filesystem::path& filePath,
                                     uint64_t* outSize,
                                     std::filesystem::file_time_type* outMtime)
{
    std::error_code ec;
    if (!std::filesystem::is_regular_file(filePath, ec) || ec) return false;
    const uintmax_t sz = std::filesystem::file_size(filePath, ec);
    if (ec || sz == 0u) return false;
    const auto mtime = std::filesystem::last_write_time(filePath, ec);
    if (ec) return false;
    if (outSize) *outSize = static_cast<uint64_t>(sz);
    if (outMtime) *outMtime = mtime;
    return true;
}

bool SaveSync_WaitForDeferredModSidecarForTest(const char* saveDir, const char* fileName,
                                              DWORD maxWaitMs, DWORD pollIntervalMs,
                                              volatile bool* cancelFlag)
{
    if (!saveDir || !saveDir[0] || !SaveSync_IsModSidecarSaveFile(fileName, 1ULL)) return false;
    const std::filesystem::path targetPath = std::filesystem::path(saveDir) / fileName;
    const DWORD step = (pollIntervalMs > 0u) ? pollIntervalMs : 50u;
    const ULONGLONG startTick = GetTickCount64();

    bool havePrev = false;
    uint64_t prevSize = 0ULL;
    std::filesystem::file_time_type prevMtime{};

    for (;;) {
        if (cancelFlag && *cancelFlag) return false;
        uint64_t curSize = 0ULL;
        std::filesystem::file_time_type curMtime{};
        if (ProbeNonEmptyRegularFile(targetPath, &curSize, &curMtime)) {
            if (havePrev && curSize == prevSize && curMtime == prevMtime) {
                return true;
            }
            havePrev = true;
            prevSize = curSize;
            prevMtime = curMtime;
        } else {
            havePrev = false;
        }

        const ULONGLONG elapsed = GetTickCount64() - startTick;
        if (elapsed >= static_cast<ULONGLONG>(maxWaitMs)) {
            return havePrev;
        }
        const ULONGLONG rem = static_cast<ULONGLONG>(maxWaitMs) - elapsed;
        const DWORD sleepMs = (rem > static_cast<ULONGLONG>(step)) ? step : static_cast<DWORD>(rem);
        Sleep(sleepMs > 0u ? sleepMs : 1u);
    }
}

size_t SaveSync_PruneStagingKeepModSidecars(const char* saveDir, bool includeModContextFiles)
{
    if (!saveDir || !saveDir[0]) return 0u;
    std::error_code ec;
    const std::filesystem::path root(saveDir);
    if (!std::filesystem::exists(root, ec) || !std::filesystem::is_directory(root, ec)) return 0u;

    std::vector<std::filesystem::path> filesToDelete;
    std::vector<std::filesystem::path> subDirs;
    size_t keptCount = 0u;

    std::filesystem::recursive_directory_iterator it(root, ec), end;
    for (; !ec && it != end; it.increment(ec)) {
        const std::filesystem::path entryPath = it->path();
        if (it->is_directory(ec)) {
            ec.clear();
            subDirs.push_back(entryPath);
            continue;
        }
        bool keepFile = false;
        if (!ec && it->is_regular_file(ec)) {
            const uint64_t sz = static_cast<uint64_t>(it->file_size(ec));
            if (!ec) {
                const std::string rel = entryPath.lexically_relative(root).generic_string();
                keepFile = ShouldPreserveStagingFile(rel.c_str(), sz, includeModContextFiles);
            }
        }
        ec.clear();
        if (keepFile) {
            ++keptCount;
        } else {
            filesToDelete.push_back(entryPath);
        }
    }
    ec.clear();

    if (keptCount == 0u) {
        std::filesystem::remove_all(root, ec);
        return 0u;
    }

    for (const std::filesystem::path& filePath : filesToDelete) {
        std::filesystem::remove(filePath, ec);
        ec.clear();
    }
    std::sort(subDirs.begin(), subDirs.end(),
              [](const std::filesystem::path& a, const std::filesystem::path& b) {
                  return a.native().size() > b.native().size();
              });
    for (const std::filesystem::path& dirPath : subDirs) {
        if (std::filesystem::is_empty(dirPath, ec) && !ec) {
            std::filesystem::remove(dirPath, ec);
        }
        ec.clear();
    }
    return keptCount;
}

size_t SaveSync_RestoreModSidecarsFromBackup(const char* backupDir, const char* destDir, bool includeModContextFiles)
{
    if (!backupDir || !backupDir[0] || !destDir || !destDir[0]) return 0u;
    std::error_code ec;
    const std::filesystem::path srcRoot(backupDir);
    const std::filesystem::path dstRoot(destDir);
    if (!std::filesystem::exists(srcRoot, ec) || !std::filesystem::is_directory(srcRoot, ec)) return 0u;
    if (std::filesystem::exists(dstRoot, ec) && !ec && std::filesystem::equivalent(srcRoot, dstRoot, ec)) {
        return 0u;
    }
    ec.clear();

    std::vector<std::filesystem::path> relSidecars;
    std::filesystem::recursive_directory_iterator it(srcRoot, ec), end;
    for (; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec) || ec) {
            ec.clear();
            continue;
        }
        const uint64_t sz = static_cast<uint64_t>(it->file_size(ec));
        if (ec) {
            ec.clear();
            continue;
        }
        const std::filesystem::path relPath = it->path().lexically_relative(srcRoot);
        const std::string relStr = relPath.generic_string();
        if (ShouldPreserveStagingFile(relStr.c_str(), sz, includeModContextFiles)) {
            relSidecars.push_back(relPath);
        }
    }
    ec.clear();
    if (relSidecars.empty()) return 0u;

    size_t restoredCount = 0u;
    for (const std::filesystem::path& relPath : relSidecars) {
        const std::filesystem::path srcFile = srcRoot / relPath;
        const std::filesystem::path dstFile = dstRoot / relPath;
        std::filesystem::create_directories(dstFile.parent_path(), ec);
        ec.clear();
        std::filesystem::copy_file(srcFile, dstFile, std::filesystem::copy_options::overwrite_existing, ec);
        if (!ec) {
            ++restoredCount;
        } else {
            ec.clear();
        }
    }
    return restoredCount;
}

bool SaveSync_SafeReadAscii(const char* src, char* outBuf, size_t outBufSize)
{
    if (!src || !outBuf || outBufSize == 0) return false;
    outBuf[0] = '\0';
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        size_t i = 0;
        for (; i < outBufSize - 1; ++i) {
            const char c = src[i];
            outBuf[i] = c;
            if (c == '\0') break;
        }
        outBuf[i] = '\0';
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outBuf[0] = '\0';
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static bool IsUsableHostSaveName(const char* name)
{
    return name && name[0] && strstr(name, "mp_syncsave_") == nullptr;
}

static bool IsExplicitSavePath(const char* name)
{
    return IsUsableHostSaveName(name) &&
           (_strnicmp(name, "save/", 5) == 0 || _strnicmp(name, "save\\", 5) == 0) &&
           name[5] != '\0';
}

static void SafeSaveHostWorldSaveNames(char* outField, size_t fieldSize, char* outDat, size_t datSize,
                                       char* outActiveName, size_t activeSize)
{
    outField[0] = '\0';
    outDat[0] = '\0';
    if (outActiveName && activeSize > 0) outActiveName[0] = '\0';
    if (!g_exe) return;
    DiagLog_BeginSafeSeh();
    __try {
        const char* curField = reinterpret_cast<const char*>(reinterpret_cast<uintptr_t>(g_exe) + WORLD_THIS_RVA + SAVE_NAME_FIELD_OFFSET);
        const char* curDat = reinterpret_cast<const char*>(reinterpret_cast<uintptr_t>(g_exe) + SAVE_NAME_DAT_RVA);
        if (IsUsableHostSaveName(curField)) {
            strncpy_s(outField, fieldSize, curField, _TRUNCATE);
            if (outActiveName && activeSize > 0) {
                strncpy_s(outActiveName, activeSize, curField, _TRUNCATE);
            }
        } else if (IsExplicitSavePath(curDat)) {
            strncpy_s(outField, fieldSize, curDat, _TRUNCATE);
            if (outActiveName && activeSize > 0) {
                strncpy_s(outActiveName, activeSize, curDat, _TRUNCATE);
            }
        } else {
            strncpy_s(outField, fieldSize, "save/coop_last_session", _TRUNCATE);
        }
        if (IsUsableHostSaveName(curDat)) {
            strncpy_s(outDat, datSize, curDat, _TRUNCATE);
        } else {
            strncpy_s(outDat, datSize, "save\\coop_last_session", _TRUNCATE);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

void SaveSync_GetHostActiveAndRestoreNamesForTest(char* outActive, size_t activeCap,
                                                 char* outRestoreField, size_t fieldCap,
                                                 char* outRestoreDat, size_t datCap)
{
    char dummyField[128] = {};
    char dummyDat[128] = {};
    SafeSaveHostWorldSaveNames(outRestoreField ? outRestoreField : dummyField,
                               outRestoreField ? fieldCap : sizeof(dummyField),
                               outRestoreDat ? outRestoreDat : dummyDat,
                               outRestoreDat ? datCap : sizeof(dummyDat),
                               outActive, activeCap);
}

static void SafeRestoreHostWorldSaveNames(const char* origField, const char* origDat)
{
    if (!g_exe) return;
    DiagLog_BeginSafeSeh();
    __try {
        if (origField && origField[0]) {
            char* dstField = reinterpret_cast<char*>(reinterpret_cast<uintptr_t>(g_exe) + WORLD_THIS_RVA + SAVE_NAME_FIELD_OFFSET);
            strncpy_s(dstField, SAVE_NAME_FIELD_MAX_LEN, origField, _TRUNCATE);
        }
        if (origDat && origDat[0]) {
            char* dstDat = reinterpret_cast<char*>(reinterpret_cast<uintptr_t>(g_exe) + SAVE_NAME_DAT_RVA);
            strncpy_s(dstDat, SAVE_NAME_MAX_LEN, origDat, _TRUNCATE);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

static void ExtractMapBasename(const char* raw, char* outMap, size_t outSize)
{
    if (!raw || !raw[0] || strstr(raw, "mp_syncsave_") != nullptr) return;
    const char* p = raw;
    if (_strnicmp(p, "save_coop/", 10) == 0 || _strnicmp(p, "save_coop\\", 10) == 0) {
        p += 10;
    } else if (_strnicmp(p, "save/", 5) == 0 || _strnicmp(p, "save\\", 5) == 0) {
        p += 5;
    }
    const char* s1 = strrchr(p, '/');
    const char* s2 = strrchr(p, '\\');
    const char* sep = (!s1) ? s2 : (!s2 ? s1 : (s1 > s2 ? s1 : s2));
    const char* base = sep ? (sep + 1) : p;
    if (base[0] && strstr(base, "mp_syncsave_") == nullptr) {
        strncpy_s(outMap, outSize, base, _TRUNCATE);
    }
}

static void GetHostDisplayMapName(char* outMap, size_t outSize)
{
    if (!outMap || outSize == 0) return;
    outMap[0] = '\0';
    char raw[128] = {};
    if (g_exe) {
        if (SaveSync_SafeReadAscii(reinterpret_cast<const char*>(reinterpret_cast<uintptr_t>(g_exe) + WORLD_THIS_RVA + SAVE_NAME_FIELD_OFFSET),
                                   raw, sizeof(raw))) {
            ExtractMapBasename(raw, outMap, outSize);
        }
        if (!outMap[0] &&
            SaveSync_SafeReadAscii(reinterpret_cast<const char*>(reinterpret_cast<uintptr_t>(g_exe) + SAVE_NAME_DAT_RVA),
                                   raw, sizeof(raw))) {
            ExtractMapBasename(raw, outMap, outSize);
        }
    }
    if (!outMap[0]) {
        strncpy_s(outMap, outSize, "Co-op World", _TRUNCATE);
    }
}

static void ResolveCurrentActiveSaveDir(char* outSaveDir, size_t outCap)
{
    if (!outSaveDir || outCap == 0) return;
    outSaveDir[0] = '\0';
    char origField[128] = {};
    char origDat[128] = {};
    char activeSaveName[128] = {};
    SafeSaveHostWorldSaveNames(origField, sizeof(origField), origDat, sizeof(origDat),
                               activeSaveName, sizeof(activeSaveName));
    if (activeSaveName[0]) {
        (void)GetGameSaveDir(outSaveDir, outCap, activeSaveName);
    }
}

// ---------------------------------------------------------------------------
// Multi-Peer DLC Tracking & Runtime Guards
// ---------------------------------------------------------------------------

struct SessionDlcs {
    char magic[8];  // "RPMPDLC"
    int check;
    char list[248];
};

static void ListDlcs(char* out, size_t outSize)
{
    out[0] = 0;
    char exePath[MAX_PATH] = {};
    const DWORD len = GetModuleFileNameA(g_exe, exePath, MAX_PATH);
    if (len == 0 || len == MAX_PATH) return;
    char* lastSlash = strrchr(exePath, '\\');
    if (!lastSlash) return;
    *lastSlash = '\0';
    std::vector<std::string> names;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(std::string(exePath) + "\\media_soviet", ec)) {
        std::string name = e.path().filename().string();
        if (_strnicmp(name.c_str(), "dlc", 3) != 0 || !e.is_directory(ec)) continue;
        if (std::filesystem::directory_iterator(e.path(), ec) == std::filesystem::directory_iterator()) continue;
        for (char& c : name) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        names.push_back(name);
    }
    std::sort(names.begin(), names.end());
    for (const std::string& n : names) {
        if (out[0]) strncat_s(out, outSize, ",", _TRUNCATE);
        strncat_s(out, outSize, n.c_str(), _TRUNCATE);
    }
}

static void MakeDlcs(SessionDlcs* d)
{
    memset(d, 0, sizeof(*d));
    memcpy(d->magic, "RPMPDLC", 8);
    d->check = g_dlcCheck ? 1 : 0;
    ListDlcs(d->list, sizeof(d->list));
}

static char g_sessionHostDlcs[64] = {};
static char g_testClientDlcs[64] = {};
static std::atomic<bool> g_testDlcOverrideValid{false};
static volatile LONG g_sessionDlcsValid = 0;

static void ClearSessionDlcState()
{
    EnterCriticalSection(&g_lock);
    g_sessionHostDlcs[0] = '\0';
    g_testClientDlcs[0] = '\0';
    g_testDlcOverrideValid.store(false, std::memory_order_release);
    InterlockedExchange(&g_sessionDlcsValid, 0);
    LeaveCriticalSection(&g_lock);
    if (g_state == SESSION_IDLE) {
        ModSync_SetHostDlcMask(0u);
        ModSync_SetRequiredSaveDlcMask(0u);
        for (int s = 2; s <= LOCKSTEP_MAX_PLAYERS; ++s) {
            ModSync_SetPeerDlcMask(s, 0u, false);
        }
    }
}

static inline bool IsDlcPathSlash(char c)
{
    return c == '/' || c == '\\';
}

const char* SaveSync_StripVehicleNamePrefixes(const char* raw)
{
    if (!raw) return "";
    const char* p = raw;
    for (int pass = 0; pass < 4; ++pass) {
        if (_strnicmp(p, "media_soviet", 12) == 0 && IsDlcPathSlash(p[12])) {
            p += 13;
            while (IsDlcPathSlash(*p)) ++p;
        } else if (_strnicmp(p, "MIRRORZ_", 8) == 0) {
            p += 8;
        } else if (_strnicmp(p, "shadow_g_", 9) == 0) {
            p += 9;
        } else if (_strnicmp(p, "shadow_", 7) == 0) {
            p += 7;
        } else {
            break;
        }
    }
    return p;
}

static bool HasVehicleFolderPrefixCI(const char* p, const char* prefix, size_t len)
{
    return _strnicmp(p, prefix, len) == 0 && (IsDlcPathSlash(p[len]) || p[len] == '\0');
}

static bool ContainsSteamWorkshopAppPath(const char* raw)
{
    if (!raw) return false;
    static constexpr char kNeedle[] = "workshop/content/784150";
    static constexpr size_t kNeedleLen = sizeof(kNeedle) - 1u;
    for (const char* s = raw; *s; ++s) {
        size_t k = 0;
        for (; k < kNeedleLen && s[k]; ++k) {
            if (kNeedle[k] == '/') {
                if (!IsDlcPathSlash(s[k])) break;
            } else if (tolower(static_cast<unsigned char>(s[k])) != kNeedle[k]) {
                break;
            }
        }
        if (k == kNeedleLen && (s[k] == '\0' || IsDlcPathSlash(s[k]))) {
            return true;
        }
    }
    return false;
}

bool SaveSync_IsBaseCwcOrWorkshopVehicleString(const char* raw)
{
    if (!raw || !raw[0]) return false;
    if (ModSync_ParseWorkshopIdFromTypeName(raw) != 0) return true;
    if (ContainsSteamWorkshopAppPath(raw)) return true;
    const char* p = SaveSync_StripVehicleNamePrefixes(raw);
    if (_strnicmp(p, "cwc_", 4) == 0 || HasVehicleFolderPrefixCI(p, "cwc", 3)) return true;
    if (HasVehicleFolderPrefixCI(p, "workshop_wip", 12)) return true;
    if (HasVehicleFolderPrefixCI(p, "workshop_subscribed", 19)) return true;
    if (HasVehicleFolderPrefixCI(p, "workshop", 8)) return true;
    return false;
}

bool SaveSync_ExtractDlcToken(const char* typeName, char* outToken, size_t outSize)
{
    if (outToken && outSize > 0) outToken[0] = '\0';
    if (!typeName || !outToken || outSize < 6) return false;

    const char* p = typeName;
    if (_strnicmp(p, "media_soviet", 12) == 0 && IsDlcPathSlash(p[12])) {
        p += 13;
        while (IsDlcPathSlash(*p)) ++p;
    }

    if (_strnicmp(p, "dlc", 3) != 0) return false;
    size_t i = 3;
    while (p[i] >= '0' && p[i] <= '9') ++i;
    if (i == 3 || i >= outSize) return false;

    const char sep = p[i];
    if (sep != '_' && !IsDlcPathSlash(sep)) return false;

    for (size_t k = 0; k < i; ++k) {
        outToken[k] = static_cast<char>(tolower(static_cast<unsigned char>(p[k])));
    }
    outToken[i] = '\0';
    return true;
}

uint32_t SaveSync_GetDlcMask(const char* dlcList)
{
    if (!dlcList || !dlcList[0]) return 0;
    uint32_t mask = 0;
    const char* p = dlcList;
    while (*p) {
        while (*p == ',' || *p == ' ' || *p == '\t') ++p;
        if (!*p) break;
        if (_strnicmp(p, "dlc", 3) == 0) {
            const char* num = p + 3;
            int dlcNum = 0;
            while (*num >= '0' && *num <= '9') {
                dlcNum = dlcNum * 10 + (*num - '0');
                ++num;
            }
            if (dlcNum >= 1 && dlcNum <= 31) {
                mask |= (1u << (dlcNum - 1));
            }
            p = num;
        }
        while (*p && *p != ',' && *p != ' ' && *p != '\t') ++p;
    }
    return mask;
}

void SaveSync_FormatDlcNames(uint32_t mask, char* out, size_t outSize)
{
    if (!out || outSize == 0) return;
    out[0] = '\0';
    if (mask == 0) {
        strncpy_s(out, outSize, "none", _TRUNCATE);
        return;
    }
    struct DlcInfo {
        uint32_t bit;
        const char* name;
        const char* tag;
    };
    static const DlcInfo kDlcs[] = {
        { 1u << 0, "Help for Ukraine", "dlc1" },
        { 1u << 1, "Biomes", "dlc2" },
        { 1u << 2, "Early Start", "dlc3" },
        { 1u << 3, "World Maps", "dlc4" },
        { 1u << 4, "Space Program", "dlc5" }
    };
    bool first = true;
    for (size_t i = 0; i < sizeof(kDlcs) / sizeof(kDlcs[0]); ++i) {
        if (mask & kDlcs[i].bit) {
            char item[64];
            _snprintf_s(item, sizeof(item), _TRUNCATE, "%s%s (%s)", first ? "" : ", ", kDlcs[i].name, kDlcs[i].tag);
            strncat_s(out, outSize, item, _TRUNCATE);
            first = false;
        }
    }
    for (int d = 6; d <= 16; ++d) {
        const uint32_t b = (1u << (d - 1));
        if (mask & b) {
            char item[32];
            _snprintf_s(item, sizeof(item), _TRUNCATE, "%sDLC %d (dlc%d)", first ? "" : ", ", d, d);
            strncat_s(out, outSize, item, _TRUNCATE);
            first = false;
        }
    }
}

void SaveSync_GetDlcMasks(uint32_t* outHostMask, uint32_t* outClientMask, uint32_t* outCommonMask)
{
    if (g_testDlcOverrideValid.load(std::memory_order_acquire)) {
        char host[sizeof(g_sessionHostDlcs)] = {};
        char client[sizeof(g_testClientDlcs)] = {};
        EnterCriticalSection(&g_lock);
        strncpy_s(host, g_sessionHostDlcs, _TRUNCATE);
        strncpy_s(client, g_testClientDlcs, _TRUNCATE);
        LeaveCriticalSection(&g_lock);

        const uint32_t hMask = SaveSync_GetDlcMask(host);
        const uint32_t cMask = SaveSync_GetDlcMask(client);
        if (outHostMask) *outHostMask = hMask;
        if (outClientMask) *outClientMask = cMask;
        if (outCommonMask) *outCommonMask = hMask & cMask;
        return;
    }

    if (ModSync_IsSessionDlcMaskLocked()) {
        const uint32_t locked = ModSync_GetLockedCommonDlcMask();
        const uint32_t hostOwned = ModSync_GetLockedHostDlcMask() | ModSync_GetHostDlcMask() | locked;
        if (g_isHost) {
            if (outHostMask) *outHostMask = hostOwned;
            if (outClientMask) *outClientMask = locked;
        } else {
            const uint32_t cliOwned = g_clientCtx.localDlcMask.load(std::memory_order_acquire) | locked;
            if (outHostMask) *outHostMask = hostOwned;
            if (outClientMask) *outClientMask = cliOwned;
        }
        if (outCommonMask) *outCommonMask = locked;
        return;
    }

    if (InterlockedCompareExchange(&g_sessionDlcsValid, 0, 0) == 0) {
        if (outHostMask) *outHostMask = 0u;
        if (outClientMask) *outClientMask = 0u;
        if (outCommonMask) *outCommonMask = 0u;
        return;
    }

    char host[sizeof(g_sessionHostDlcs)] = {};
    char client[sizeof(g_testClientDlcs)] = {};
    EnterCriticalSection(&g_lock);
    strncpy_s(host, g_sessionHostDlcs, _TRUNCATE);
    strncpy_s(client, g_testClientDlcs, _TRUNCATE);
    LeaveCriticalSection(&g_lock);

    const uint32_t hMask = host[0] ? SaveSync_GetDlcMask(host) : ModSync_GetHostDlcMask();
    const uint32_t cMask = client[0] ? SaveSync_GetDlcMask(client) : ModSync_GetActiveCommonDlcMask();
    if (outHostMask) *outHostMask = hMask;
    if (outClientMask) *outClientMask = cMask;
    if (outCommonMask) *outCommonMask = hMask & cMask;
}

bool SaveSync_IsDlcTokenInList(const char* list, const char* dlcToken)
{
    if (!list || !list[0] || !dlcToken || !dlcToken[0]) return false;
    const size_t tokLen = strlen(dlcToken);
    const char* p = list;
    while (*p) {
        while (*p == ',' || *p == ' ') ++p;
        if (!*p) break;
        const char* start = p;
        while (*p && *p != ',' && *p != ' ') ++p;
        const size_t len = static_cast<size_t>(p - start);
        if (len == tokLen && _strnicmp(start, dlcToken, tokLen) == 0) return true;
    }
    return false;
}

static bool IsDlcTokenAllowedInSession(const char* dlcToken)
{
    if (!dlcToken || !dlcToken[0]) return true;
    if (g_testDlcOverrideValid.load(std::memory_order_acquire)) {
        EnterCriticalSection(&g_lock);
        const bool hostHas = SaveSync_IsDlcTokenInList(g_sessionHostDlcs, dlcToken);
        const bool playerHas = SaveSync_IsDlcTokenInList(g_testClientDlcs, dlcToken);
        LeaveCriticalSection(&g_lock);
        return hostHas && playerHas;
    }
    if (ModSync_IsSessionDlcMaskLocked()) {
        const uint32_t bit = SaveSync_GetDlcMask(dlcToken);
        const uint32_t locked = ModSync_GetLockedCommonDlcMask();
        return (bit == 0u) || ((locked & bit) == bit);
    }
    if (InterlockedCompareExchange(&g_sessionDlcsValid, 0, 0) != 0) {
        const uint32_t bit = SaveSync_GetDlcMask(dlcToken);
        uint32_t common = 0u;
        SaveSync_GetDlcMasks(nullptr, nullptr, &common);
        return (bit == 0u) || ((common & bit) == bit);
    }
    return true;
}

bool SaveSync_CheckBuildingDlcAllowed(const char* typeName)
{
    const SessionState st = SaveSync_GetState();
    if (st != SESSION_HOST_IN_GAME && st != SESSION_CLIENT_IN_GAME) return true;
    if (!ModSync_IsSessionDlcMaskLocked() &&
        !g_testDlcOverrideValid.load(std::memory_order_acquire) &&
        InterlockedCompareExchange(&g_sessionDlcsValid, 0, 0) == 0 &&
        !IsDualTestbed()) {
        return true;
    }

    char dlcToken[16] = {};
    if (!SaveSync_ExtractDlcToken(typeName, dlcToken, sizeof(dlcToken))) return true;
    if (IsDlcTokenAllowedInSession(dlcToken)) return true;

    static ULONGLONG s_lastDlcBlockToastMs = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - s_lastDlcBlockToastMs >= 1500) {
        s_lastDlcBlockToastMs = now;
        char upperDlc[16] = {};
        for (size_t k = 0; dlcToken[k] && k + 1 < sizeof(upperDlc); ++k) {
            upperDlc[k] = static_cast<char>(toupper(static_cast<unsigned char>(dlcToken[k])));
        }
        SaveStatus(Tr("[КООП] Здание [%s] заблокировано: у партнёра не установлено %s (вызовет рассинхрон)!",
                      "[CO-OP] Building [%s] blocked: partner does not have %s installed (would cause desync)!"),
                   typeName, upperDlc);
        char toast[220];
        _snprintf_s(toast, sizeof(toast), _TRUNCATE,
                    Tr("⛔ Здание из %s недоступно: у партнёра нет этого DLC!",
                       "⛔ Building from %s blocked: partner lacks this DLC!"),
                    upperDlc);
        TwoStates_AddToast(toast, 3);
    }
    return false;
}

static void SaveSync_NotifyVehicleDlcBlocked(const char* typeName, const char* dlcToken)
{
    static ULONGLONG s_lastVehDlcBlockToastMs = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - s_lastVehDlcBlockToastMs >= 1500) {
        s_lastVehDlcBlockToastMs = now;
        char upperDlc[16] = {};
        for (size_t k = 0; dlcToken[k] && k + 1 < sizeof(upperDlc); ++k) {
            upperDlc[k] = static_cast<char>(toupper(static_cast<unsigned char>(dlcToken[k])));
        }
        uint32_t commonMask = 0u;
        SaveSync_GetDlcMasks(nullptr, nullptr, &commonMask);
        Logf("republicmp  PURCHASE_DLC: Vehicle [%s] blocked: unshared %s (commonMask=0x%04X)",
             typeName, upperDlc, commonMask);
        SaveStatus(Tr("[КООП] Техника [%s] заблокирована: у партнёра не установлено %s (вызовет рассинхрон)!",
                      "[CO-OP] Vehicle [%s] blocked: partner does not have %s installed (would cause desync)!"),
                   typeName, upperDlc);

        TwoStates_AddToast(Tr("★ ТРАНСПОРТ ИЗ НЕУСТАНОВЛЕННОГО DLC ЗАБЛОКИРОВАН В КООПЕРАТИВЕ ★",
                              "★ VEHICLE FROM UNINSTALLED DLC BLOCKED IN CO-OP ★"), 3);
    }
}

static bool CheckSingleVehicleTypeNameDlcAllowed(const void* typePtr)
{
    static constexpr size_t kVehTypePathOffset = 0x000u;
    char pathBuf[64] = {};
    const bool hasPath = SafeReadAsciiDirect(static_cast<const char*>(typePtr) + kVehTypePathOffset,
                                             pathBuf, sizeof(pathBuf)) && pathBuf[0] != '\0';
    char typeName[64] = {};
    const bool hasTypeName = SafeReadAsciiDirect(static_cast<const char*>(typePtr) + VEH_TYPE_SCRIPT_NAME_OFFSET,
                                                 typeName, sizeof(typeName)) && typeName[0] != '\0';
    if (!hasPath && !hasTypeName) {
        return true;
    }
    if ((hasPath && SaveSync_IsBaseCwcOrWorkshopVehicleString(pathBuf)) ||
        (hasTypeName && SaveSync_IsBaseCwcOrWorkshopVehicleString(typeName))) {
        return true;
    }
    char dlcToken[16] = {};
    const char* matchedLabel = nullptr;
    if (hasTypeName &&
        SaveSync_ExtractDlcToken(SaveSync_StripVehicleNamePrefixes(typeName), dlcToken, sizeof(dlcToken))) {
        matchedLabel = typeName;
    } else if (hasPath &&
               SaveSync_ExtractDlcToken(SaveSync_StripVehicleNamePrefixes(pathBuf), dlcToken, sizeof(dlcToken))) {
        matchedLabel = hasTypeName ? typeName : pathBuf;
    }
    if (!matchedLabel) {
        return true;
    }
    if (IsDlcTokenAllowedInSession(dlcToken)) {
        return true;
    }
    SaveSync_NotifyVehicleDlcBlocked(matchedLabel, dlcToken);
    return false;
}

bool SaveSync_CheckVehicleDlcAllowed(const void* vehicleTypePtr)
{
    if (SaveSync_GetState() == SESSION_IDLE && !Determinism_SessionRunning() && !IsDualTestbed()) {
        return true;
    }
    if (!ModSync_IsSessionDlcMaskLocked() &&
        !g_testDlcOverrideValid.load(std::memory_order_acquire) &&
        InterlockedCompareExchange(&g_sessionDlcsValid, 0, 0) == 0 &&
        !IsDualTestbed()) {
        return true;
    }
    if (!vehicleTypePtr) return true;

    if (!CheckSingleVehicleTypeNameDlcAllowed(vehicleTypePtr)) {
        return false;
    }

    BYTE* v = nullptr;
    BYTE* e = nullptr;
    if (SafeReadPod(static_cast<const char*>(vehicleTypePtr) + 0x7C58, &v) &&
        SafeReadPod(static_cast<const char*>(vehicleTypePtr) + 0x7C60, &e) &&
        v && e > v && (e - v) % 0x110 == 0) {
        constexpr unsigned kMaxTrailersChecked = 64;
        size_t count = static_cast<size_t>(e - v) / 0x110;
        if (count > kMaxTrailersChecked) count = kMaxTrailersChecked;
        for (unsigned i = 0; i < static_cast<unsigned>(count); ++i) {
            BYTE* trType = nullptr;
            if (SafeReadPod(reinterpret_cast<const char*>(v + i * 0x110 + 0x100), &trType) && trType) {
                if (!CheckSingleVehicleTypeNameDlcAllowed(trType)) {
                    return false;
                }
            }
        }
    }
    return true;
}

void SaveSync_SetTestDlcLists(const char* hostList, const char* clientList)
{
    EnterCriticalSection(&g_lock);
    strncpy_s(g_sessionHostDlcs, hostList ? hostList : "", _TRUNCATE);
    strncpy_s(g_testClientDlcs, clientList ? clientList : "", _TRUNCATE);
    const bool hasAny = (hostList != nullptr || clientList != nullptr);
    g_testDlcOverrideValid.store(hasAny, std::memory_order_release);
    InterlockedExchange(&g_sessionDlcsValid, hasAny ? 1 : 0);
    LeaveCriticalSection(&g_lock);
}

static bool DlcsMatch(const SessionDlcs& mine, const SessionDlcs& theirs, bool host, char* why, size_t whySize)
{
    char peer[sizeof(theirs.list) + 1] = {};
    memcpy(peer, theirs.list, sizeof(theirs.list));
    const char* hostList = host ? mine.list : peer;
    const char* playerList = host ? peer : mine.list;

    EnterCriticalSection(&g_lock);
    strncpy_s(g_sessionHostDlcs, hostList, _TRUNCATE);
    if (!g_testDlcOverrideValid.load(std::memory_order_acquire)) {
        strncpy_s(g_testClientDlcs, playerList, _TRUNCATE);
    }
    InterlockedExchange(&g_sessionDlcsValid, 1);
    LeaveCriticalSection(&g_lock);
    Logf("republicmp  SESSION: DLCs - host [%s], player [%s]",
         hostList[0] ? hostList : "none", playerList[0] ? playerList : "none");

    const uint32_t hostMask = SaveSync_GetDlcMask(hostList);
    const uint32_t playerMask = SaveSync_GetDlcMask(playerList);
    if (!host) {
        ModSync_SetHostDlcMask(hostMask);
    }
    const uint32_t commonMask = hostMask & playerMask;
    const uint32_t disabledMask = (hostMask | playerMask) & ~commonMask;
    char hostNames[128] = {}, playerNames[128] = {}, commonNames[128] = {}, disabledNames[128] = {};
    SaveSync_FormatDlcNames(hostMask, hostNames, sizeof(hostNames));
    SaveSync_FormatDlcNames(playerMask, playerNames, sizeof(playerNames));
    SaveSync_FormatDlcNames(commonMask, commonNames, sizeof(commonNames));
    SaveSync_FormatDlcNames(disabledMask, disabledNames, sizeof(disabledNames));

    DiagLog_Printf("DLC", "DLC Handshake: host=0x%04X [%s] client=0x%04X [%s] common=0x%04X [%s] disabled=0x%04X [%s]",
                   hostMask, hostNames, playerMask, playerNames, commonMask, commonNames, disabledMask, disabledNames);

    if (strcmp(mine.list, peer) == 0) return true;
    const bool refuse = mine.check && theirs.check;
    _snprintf_s(why, whySize, _TRUNCATE,
                Tr("разный набор DLC: хост [%s], клиент [%s]%s",
                   "the DLCs differ - host [%s], player [%s]. DLC maps, buildings and vehicles cannot be shown without the DLC%s"),
                hostList[0] ? hostList : Tr("нет", "none"),
                playerList[0] ? playerList : Tr("нет", "none"),
                refuse ? Tr(". Установите одинаковые DLC или отключите «Проверка DLC» в Настройках коопа",
                            "; install the same DLCs, or untick \"Check DLCs\" on either PC to play a map that needs none")
                       : Tr(" (проверка DLC выключена — продолжаем)",
                            " (the DLC check is off - playing anyway)"));
    if (!refuse) {
        Logf("republicmp  SESSION: %s", why);
        SaveStatus("%s %s", host ? "[HOST]" : "[CLIENT]", why);
    }
    return !refuse;
}

static bool VerifyHotJoinLockedDlcs(uint32_t peerDlcMask, uint32_t requiredMask, char* why, size_t whySize)
{
    if (why && whySize > 0) why[0] = '\0';
    const uint32_t missing = requiredMask & ~peerDlcMask;
    if (missing == 0u) return true;
    char missingNames[160] = {};
    SaveSync_FormatDlcNames(missing, missingNames, sizeof(missingNames));
    _snprintf_s(why, whySize, _TRUNCATE,
                Tr("отсутствуют обязательные DLC текущей сессии: %s",
                   "missing required DLCs for this running session: %s"),
                missingNames);
    return false;
}

// ---------------------------------------------------------------------------
// Multi-Peer Slot Management, Roster, Presence & Public Lobby/Hot-Join APIs
// ---------------------------------------------------------------------------

static bool IsPeerPhaseOccupied(int phase)
{
    return phase != PEER_JOIN_EMPTY && phase != PEER_JOIN_DROPPED;
}

static void ResetHostPeerSlotLocked(int peerIdx, bool keepDisconnectedReservation = true)
{
    if (peerIdx < 0 || peerIdx >= LOCKSTEP_MAX_PEERS) return;
    HostPeerSlot& slot = g_peers[peerIdx];
    slot.playerSlot = peerIdx + 2;
    slot.controlSock = INVALID_SOCKET;
    slot.workerThread = nullptr;
    slot.cancelPeer = false;
    slot.phase.store(PEER_JOIN_EMPTY, std::memory_order_release);
    slot.transferPercent.store(-1, std::memory_order_release);
    slot.steamId = 0;
    slot.reconnectToken = 0;
    slot.playerName[0] = '\0';
    slot.peerAddr[0] = '\0';
    slot.statusText[0] = '\0';
    slot.colorIdx = static_cast<uint8_t>((peerIdx + 1) % 10);
    slot.dlcMask = 0;
    slot.handshakeCommonDlcMask = 0xFFFFFFFFu;
    slot.isReconnect = false;
    slot.expectingBarrierReconnect = false;
    slot.isBarrierVeteran = false;
    slot.lastHeartbeatMs = 0;
    slot.deltaManifest.files.clear();
    SaveSync_SpeedMeterReset(&slot.transferMeter, 0);
    if (!keepDisconnectedReservation) {
        g_disconnectedSlots[peerIdx] = DisconnectedSlotInfo{};
    }
}

static void CancelAndCloseAllHostPeers(DWORD waitMs = 3000)
{
    HANDLE toJoin[LOCKSTEP_MAX_PEERS] = {};
    SOCKET toClose[LOCKSTEP_MAX_PEERS] = {};
    int joinCount = 0;
    int closeCount = 0;

    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        g_peers[i].cancelPeer = true;
        if (g_peers[i].controlSock != INVALID_SOCKET) {
            NetworkShutdownSocket(g_peers[i].controlSock);
        }
        if (g_peers[i].workerThread != nullptr) {
            toJoin[joinCount++] = g_peers[i].workerThread;
            g_peers[i].workerThread = nullptr;
        } else if (g_peers[i].controlSock != INVALID_SOCKET) {
            toClose[closeCount++] = g_peers[i].controlSock;
            g_peers[i].controlSock = INVALID_SOCKET;
        }
    }
    LeaveCriticalSection(&g_peersLock);

    for (int i = 0; i < joinCount; ++i) {
        if (GetThreadId(toJoin[i]) != GetCurrentThreadId()) {
            WaitForSingleObject(toJoin[i], waitMs);
        }
        CloseHandle(toJoin[i]);
    }
    for (int i = 0; i < closeCount; ++i) {
        NetworkCloseSocket(toClose[i]);
    }

    const ULONGLONG waitAcceptStart = GetTickCount64();
    while (g_pendingAcceptWorkers.load(std::memory_order_acquire) > 0 &&
           (GetTickCount64() - waitAcceptStart) < static_cast<ULONGLONG>(waitMs)) {
        Sleep(10);
    }

    EnterCriticalSection(&g_peersLock);
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        if (g_peers[i].controlSock != INVALID_SOCKET) {
            NetworkCloseSocket(g_peers[i].controlSock);
            g_peers[i].controlSock = INVALID_SOCKET;
        }
        ResetHostPeerSlotLocked(i, false);
    }
    LeaveCriticalSection(&g_peersLock);
}

static int CountOccupiedHostPeersLocked()
{
    int count = 0;
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        if (IsPeerPhaseOccupied(g_peers[i].phase.load(std::memory_order_acquire))) {
            ++count;
        }
    }
    return count;
}

static int CountHostPeersInPhaseLocked(PeerJoinPhase targetPhase)
{
    int count = 0;
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        if (g_peers[i].phase.load(std::memory_order_acquire) == static_cast<int>(targetPhase)) {
            ++count;
        }
    }
    return count;
}

static bool HasAnyDisconnectedReconnectSlotLocked()
{
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        if (g_disconnectedSlots[i].occupied &&
            !IsPeerPhaseOccupied(g_peers[i].phase.load(std::memory_order_acquire))) {
            return true;
        }
    }
    return false;
}

static void RefreshCachedHostPeerDisplayLocked()
{
    char firstAddr[64] = "";
    int occCount = 0;
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        if (!IsPeerPhaseOccupied(g_peers[i].phase.load(std::memory_order_acquire))) continue;
        ++occCount;
        if (!firstAddr[0]) {
            strncpy_s(firstAddr, sizeof(firstAddr),
                      g_peers[i].peerAddr[0] ? g_peers[i].peerAddr : g_peers[i].playerName, _TRUNCATE);
        }
    }
    char disp[64] = "";
    if (occCount == 1) {
        strncpy_s(disp, sizeof(disp), firstAddr, _TRUNCATE);
    } else if (occCount > 1) {
        _snprintf_s(disp, sizeof(disp), _TRUNCATE, "%s (+%d)", firstAddr, occCount - 1);
    }
    WriteProtectedString(g_cachedPeerIpDisplay, sizeof(g_cachedPeerIpDisplay), disp);
}

static void HostRefreshPresenceAndLanDiscovery(uint16_t listenPort, bool forceClosed = false)
{
    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    const int occupiedPeers = CountOccupiedHostPeersLocked();
    const bool hasReconnectReservation = HasAnyDisconnectedReconnectSlotLocked();
    RefreshCachedHostPeerDisplayLocked();
    LeaveCriticalSection(&g_peersLock);

    const int effMax = TwoStates_GetEffectiveMaxPlayers();
    const uint8_t maxP = static_cast<uint8_t>(std::clamp(effMax, 2, LOCKSTEP_MAX_PLAYERS));
    const uint8_t curP = static_cast<uint8_t>(std::clamp(1 + occupiedPeers, 1, static_cast<int>(maxP)));
    const uint8_t mode = static_cast<uint8_t>(TwoStates_GetMode());

    bool open = false;
    const SessionState st = g_state;
    if (!forceClosed && !g_disconnectRequested && !g_processShuttingDown.load()) {
        if (st == SESSION_HOST_LISTENING) {
            open = !g_resyncing && (curP < maxP);
        } else if (st == SESSION_HOST_IN_GAME && mode != COOP_MODE_TWO_STATES) {
            open = (curP < maxP) && (TwoStates_GetAllowHotJoin() || hasReconnectReservation);
        }
    }

    SteamP2P_SetHostingPresence(open, curP, maxP, mode);
    if (open) {
        char mapName[48] = {};
        GetHostDisplayMapName(mapName, sizeof(mapName));
        char hostName[48] = {};
        GetLocalPlayerDisplayName(hostName, sizeof(hostName));
        LanDiscovery_SetHosting(true, listenPort, mode, hostName, mapName, curP, maxP);
    } else {
        LanDiscovery_SetHosting(false, listenPort, mode, nullptr, nullptr, curP, maxP);
    }
}

static void HostBroadcastCurrentRoster()
{
    LockstepRosterEntry entries[LOCKSTEP_MAX_PLAYERS] = {};
    int count = 0;

    LockstepRosterEntry hostEntry = {};
    hostEntry.playerSlot = 1u;
    hostEntry.colorIdx = 0u;
    hostEntry.active = 1u;
    hostEntry.rttMs = 0u;
    GetLocalPlayerDisplayName(hostEntry.playerName, sizeof(hostEntry.playerName));
    entries[count++] = hostEntry;

    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    for (int i = 0; i < LOCKSTEP_MAX_PEERS && count < LOCKSTEP_MAX_PLAYERS; ++i) {
        if (g_peers[i].phase.load(std::memory_order_acquire) != PEER_JOIN_UPGRADED) continue;
        LockstepRosterEntry pe = {};
        pe.playerSlot = static_cast<uint8_t>(i + 2);
        pe.colorIdx = g_peers[i].colorIdx;
        pe.active = 1u;
        pe.rttMs = 0u;
        strncpy_s(pe.playerName, sizeof(pe.playerName),
                  g_peers[i].playerName[0] ? g_peers[i].playerName : "Client", _TRUNCATE);
        entries[count++] = pe;
    }
    LeaveCriticalSection(&g_peersLock);

    LockstepNet_BroadcastRoster(entries, count);
}

static uint8_t ChooseColorForPeerSlotLocked(int peerIdx, uint8_t preferredColorIdx)
{
    auto isColorTaken = [&](uint8_t c) -> bool {
        if (c == 0u || c >= 10u) return true; // 0 is reserved for Host (slot 1)
        for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
            if (i == peerIdx) continue;
            if (IsPeerPhaseOccupied(g_peers[i].phase.load(std::memory_order_acquire)) &&
                g_peers[i].colorIdx == c) {
                return true;
            }
        }
        return false;
    };

    if (preferredColorIdx < 10u && !isColorTaken(preferredColorIdx)) {
        return preferredColorIdx;
    }
    const uint8_t natural = static_cast<uint8_t>((peerIdx + 1) % 10);
    if (!isColorTaken(natural)) {
        return natural;
    }
    for (uint8_t c = 1u; c < 10u; ++c) {
        if (!isColorTaken(c)) return c;
    }
    return natural;
}

static void FormatPlayerCameraIdToken(uint64_t steamId, uint64_t reconnectToken, char* outId, size_t outCap)
{
    if (!outId || outCap == 0) return;
    if (steamId != 0ULL) {
        _snprintf_s(outId, outCap, _TRUNCATE, "steam:%llu", static_cast<unsigned long long>(steamId));
    } else if (reconnectToken != 0ULL) {
        _snprintf_s(outId, outCap, _TRUNCATE, "tok:%016llx", static_cast<unsigned long long>(reconnectToken));
    } else {
        outId[0] = '\0';
    }
}

static bool CaptureRemotePeerLiveCamera(int playerSlot, float outPos[3], float outLook[3])
{
    PartnerCursorInfo cursors[LOCKSTEP_MAX_PLAYERS] = {};
    int cursorCount = 0;
    LockstepNet_GetPeerCursors(cursors, LOCKSTEP_MAX_PLAYERS, &cursorCount);
    for (int i = 0; i < cursorCount; ++i) {
        if (!cursors[i].valid || static_cast<int>(cursors[i].playerSlot) != playerSlot) continue;
        const bool nonZero = (cursors[i].camPos[0] != 0.0f || cursors[i].camPos[1] != 0.0f ||
                              cursors[i].camPos[2] != 0.0f || cursors[i].camLookAt[0] != 0.0f ||
                              cursors[i].camLookAt[1] != 0.0f || cursors[i].camLookAt[2] != 0.0f);
        if (!nonZero) continue;
        memcpy(outPos, cursors[i].camPos, sizeof(float) * 3u);
        memcpy(outLook, cursors[i].camLookAt, sizeof(float) * 3u);
        return true;
    }
    return TwoStates_GetSavedSlotCamera(playerSlot, outPos, outLook);
}

static void RecordDisconnectedPeerSlot(int playerSlot, const char* reason)
{
    if (playerSlot < 2 || playerSlot > LOCKSTEP_MAX_PLAYERS) return;
    const int peerIdx = playerSlot - 2;

    float camPos[3] = {};
    float camLook[3] = {};
    const bool haveCam = CaptureRemotePeerLiveCamera(playerSlot, camPos, camLook);

    SOCKET sockToClose = INVALID_SOCKET;
    char idToken[64] = {};

    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    HostPeerSlot& slot = g_peers[peerIdx];
    DisconnectedSlotInfo& disc = g_disconnectedSlots[peerIdx];
    disc.occupied = true;
    disc.playerSlot = playerSlot;
    disc.steamId = slot.steamId;
    disc.reconnectToken = slot.reconnectToken;
    disc.colorIdx = slot.colorIdx;
    strncpy_s(disc.playerName, sizeof(disc.playerName),
              slot.playerName[0] ? slot.playerName : "Player", _TRUNCATE);
    strncpy_s(disc.peerAddr, sizeof(disc.peerAddr), slot.peerAddr, _TRUNCATE);
    strncpy_s(disc.dropReason, sizeof(disc.dropReason), reason ? reason : "disconnect", _TRUNCATE);
    disc.droppedTickMs = GetTickCount64();
    disc.hasSavedCam = haveCam;
    if (haveCam) {
        memcpy(disc.camPos, camPos, sizeof(camPos));
        memcpy(disc.camLook, camLook, sizeof(camLook));
    }
    FormatPlayerCameraIdToken(disc.steamId, disc.reconnectToken, idToken, sizeof(idToken));

    if (slot.workerThread == nullptr && slot.controlSock != INVALID_SOCKET) {
        sockToClose = slot.controlSock;
        slot.controlSock = INVALID_SOCKET;
    }
    ResetHostPeerSlotLocked(peerIdx, true);
    LeaveCriticalSection(&g_peersLock);

    if (sockToClose != INVALID_SOCKET) {
        NetworkCloseSocket(sockToClose);
    }
    if (haveCam) {
        TwoStates_SetSavedSlotCamera(playerSlot, camPos, camLook, idToken);
    }
}

static int MatchBarrierVeteranSlotLocked(const SessionHelloV74& hello)
{
    if ((hello.flags & SESSION_HELLO_FLAG_HOTJOIN_BARRIER) == 0u) return -1;
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        const HostPeerSlot& s = g_peers[i];
        if (!s.expectingBarrierReconnect) continue;
        if (hello.reconnectToken != 0ULL && s.reconnectToken == hello.reconnectToken) return i;
        if (hello.steamId != 0ULL && s.steamId == hello.steamId) return i;
    }
    if (hello.requestedSlot >= 2u && hello.requestedSlot <= LOCKSTEP_MAX_PLAYERS) {
        const int idx = static_cast<int>(hello.requestedSlot) - 2;
        if (g_peers[idx].expectingBarrierReconnect) return idx;
    }
    return -1;
}

static int MatchDisconnectedReconnectSlotLocked(const SessionHelloV74& hello, int maxPeerSlots)
{
    for (int i = 0; i < maxPeerSlots && i < LOCKSTEP_MAX_PEERS; ++i) {
        const DisconnectedSlotInfo& d = g_disconnectedSlots[i];
        if (!d.occupied) continue;
        if (IsPeerPhaseOccupied(g_peers[i].phase.load(std::memory_order_acquire))) continue;
        if (hello.steamId != 0ULL && d.steamId == hello.steamId) return i;
        if (hello.reconnectToken != 0ULL && d.reconnectToken == hello.reconnectToken) return i;
    }
    return -1;
}

static int FindFreeFreshPeerSlotLocked(uint8_t requestedSlot, int maxPeerSlots)
{
    if (requestedSlot >= 2u && static_cast<int>(requestedSlot) <= (1 + maxPeerSlots)) {
        const int reqIdx = static_cast<int>(requestedSlot) - 2;
        if (!IsPeerPhaseOccupied(g_peers[reqIdx].phase.load(std::memory_order_acquire)) &&
            !g_disconnectedSlots[reqIdx].occupied) {
            return reqIdx;
        }
    }
    for (int i = 0; i < maxPeerSlots && i < LOCKSTEP_MAX_PEERS; ++i) {
        if (!IsPeerPhaseOccupied(g_peers[i].phase.load(std::memory_order_acquire)) &&
            !g_disconnectedSlots[i].occupied) {
            return i;
        }
    }
    for (int i = 0; i < maxPeerSlots && i < LOCKSTEP_MAX_PEERS; ++i) {
        if (!IsPeerPhaseOccupied(g_peers[i].phase.load(std::memory_order_acquire))) {
            return i;
        }
    }
    return -1;
}

int SaveSync_GetLobbyRoster(SaveSyncLobbyPeerRow* outRows, int maxRows)
{
    if (!outRows || maxRows <= 0 || g_state == SESSION_IDLE) return 0;
    int count = 0;

    if (g_isHost) {
        SaveSyncLobbyPeerRow hostRow = {};
        hostRow.playerSlot = 1;
        hostRow.colorIdx = 0u;
        hostRow.phase = PEER_JOIN_UPGRADED;
        hostRow.ready = true;
        hostRow.isHost = true;
        hostRow.isReconnect = false;
        hostRow.transferPercent = -1;
        hostRow.speedMbSec = 0.0f;
        hostRow.dlcMask = ModSync_GetHostDlcMask();
        hostRow.steamId = SteamP2P_IsAvailable() ? SteamP2P_GetLocalSteamId() : 0ULL;
        GetLocalPlayerDisplayName(hostRow.playerName, sizeof(hostRow.playerName));
        strncpy_s(hostRow.peerAddr, sizeof(hostRow.peerAddr), "local", _TRUNCATE);
        strncpy_s(hostRow.statusText, sizeof(hostRow.statusText), Tr("Хост", "Host"), _TRUNCATE);
        outRows[count++] = hostRow;

        EnsurePeersLock();
        EnterCriticalSection(&g_peersLock);
        for (int i = 0; i < LOCKSTEP_MAX_PEERS && count < maxRows; ++i) {
            const HostPeerSlot& s = g_peers[i];
            const int ph = s.phase.load(std::memory_order_acquire);
            if (!IsPeerPhaseOccupied(ph)) continue;
            SaveSyncLobbyPeerRow r = {};
            r.playerSlot = i + 2;
            r.colorIdx = s.colorIdx;
            r.phase = ph;
            r.ready = (ph == PEER_JOIN_LOBBY_READY || ph == PEER_JOIN_UPGRADED);
            r.isHost = false;
            r.isReconnect = s.isReconnect;
            r.transferPercent = s.transferPercent.load(std::memory_order_acquire);
            r.speedMbSec = s.transferMeter.speedEmaMbSec;
            r.dlcMask = s.dlcMask;
            r.steamId = s.steamId;
            strncpy_s(r.playerName, sizeof(r.playerName),
                      s.playerName[0] ? s.playerName : "Player", _TRUNCATE);
            strncpy_s(r.peerAddr, sizeof(r.peerAddr), s.peerAddr, _TRUNCATE);
            strncpy_s(r.statusText, sizeof(r.statusText), s.statusText, _TRUNCATE);
            outRows[count++] = r;
        }
        LeaveCriticalSection(&g_peersLock);
        return count;
    }

    LockstepRosterEntry lsRoster[LOCKSTEP_MAX_PLAYERS] = {};
    const int lsCount = LockstepNet_GetRoster(lsRoster, LOCKSTEP_MAX_PLAYERS);
    if (lsCount > 0) {
        for (int i = 0; i < lsCount && count < maxRows; ++i) {
            if (!lsRoster[i].active) continue;
            SaveSyncLobbyPeerRow r = {};
            r.playerSlot = static_cast<int>(lsRoster[i].playerSlot);
            r.colorIdx = lsRoster[i].colorIdx;
            r.phase = PEER_JOIN_UPGRADED;
            r.ready = true;
            r.isHost = (lsRoster[i].playerSlot == 1u);
            r.transferPercent = -1;
            strncpy_s(r.playerName, sizeof(r.playerName), lsRoster[i].playerName, _TRUNCATE);
            strncpy_s(r.statusText, sizeof(r.statusText),
                      r.isHost ? Tr("Хост", "Host") : Tr("В игре", "In game"), _TRUNCATE);
            outRows[count++] = r;
        }
        return count;
    }

    const int mySlot = SaveSync_GetLocalPlayerSlot();
    if (mySlot >= 2 && count < maxRows) {
        SaveSyncLobbyPeerRow hRow = {};
        hRow.playerSlot = 1;
        hRow.colorIdx = 0u;
        hRow.phase = PEER_JOIN_UPGRADED;
        hRow.ready = true;
        hRow.isHost = true;
        hRow.transferPercent = -1;
        EnsurePeersLock();
        EnterCriticalSection(&g_peersLock);
        hRow.steamId = g_clientCtx.hostSteamId;
        strncpy_s(hRow.playerName, sizeof(hRow.playerName),
                  g_clientCtx.hostPlayerName[0] ? g_clientCtx.hostPlayerName : "Host", _TRUNCATE);
        strncpy_s(hRow.peerAddr, sizeof(hRow.peerAddr), g_clientCtx.hostPeerAddr, _TRUNCATE);
        LeaveCriticalSection(&g_peersLock);
        strncpy_s(hRow.statusText, sizeof(hRow.statusText), Tr("Хост", "Host"), _TRUNCATE);
        outRows[count++] = hRow;

        if (count < maxRows) {
            SaveSyncLobbyPeerRow cRow = {};
            cRow.playerSlot = mySlot;
            cRow.colorIdx = SaveSync_GetLocalPreferredColorIdx();
            cRow.phase = (g_state == SESSION_CLIENT_IN_GAME) ? PEER_JOIN_UPGRADED : PEER_JOIN_LOBBY_READY;
            cRow.ready = true;
            cRow.isHost = false;
            cRow.transferPercent = -1;
            cRow.dlcMask = g_clientCtx.localDlcMask.load(std::memory_order_acquire);
            cRow.steamId = SteamP2P_IsAvailable() ? SteamP2P_GetLocalSteamId() : 0ULL;
            GetLocalPlayerDisplayName(cRow.playerName, sizeof(cRow.playerName));
            strncpy_s(cRow.statusText, sizeof(cRow.statusText),
                      (g_state == SESSION_CLIENT_IN_GAME) ? Tr("В игре", "In game") : Tr("Готов", "Ready"),
                      _TRUNCATE);
            outRows[count++] = cRow;
        }
    }
    return count;
}

bool SaveSync_CanHostStartLobbyGame()
{
    if (!g_isHost || g_state != SESSION_HOST_LISTENING || g_disconnectRequested) return false;
    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    const int readyCount = CountHostPeersInPhaseLocked(PEER_JOIN_LOBBY_READY);
    LeaveCriticalSection(&g_peersLock);
    return readyCount >= 1;
}

bool SaveSync_RequestStartLobbyGame()
{
    if (!g_isHost || g_state != SESSION_HOST_LISTENING || g_disconnectRequested) return false;
    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    const int readyCount = CountHostPeersInPhaseLocked(PEER_JOIN_LOBBY_READY);
    const int precheckCount = CountHostPeersInPhaseLocked(PEER_JOIN_PRECHECKING);
    LeaveCriticalSection(&g_peersLock);
    if (readyCount <= 0 && precheckCount <= 0) return false;
    g_lobbyStartRequested.store(true, std::memory_order_release);
    return true;
}

bool SaveSync_HostKickPeer(int playerSlot)
{
    if (!g_isHost || playerSlot < 2 || playerSlot > LOCKSTEP_MAX_PLAYERS) return false;
    const SessionState st = g_state;
    if (st != SESSION_HOST_LISTENING && st != SESSION_HOST_IN_GAME) return false;

    const int peerIdx = playerSlot - 2;
    HANDLE threadToJoin = nullptr;
    SOCKET sockToClose = INVALID_SOCKET;
    bool wasLiveUpgraded = false;
    char kickedName[48] = "";

    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    HostPeerSlot& slot = g_peers[peerIdx];
    const int ph = slot.phase.load(std::memory_order_acquire);
    if (!IsPeerPhaseOccupied(ph)) {
        LeaveCriticalSection(&g_peersLock);
        return false;
    }
    strncpy_s(kickedName, sizeof(kickedName), slot.playerName[0] ? slot.playerName : "Player", _TRUNCATE);
    if (ph == PEER_JOIN_UPGRADED) {
        wasLiveUpgraded = true;
        ResetHostPeerSlotLocked(peerIdx, false);
    } else {
        slot.cancelPeer = true;
        g_disconnectedSlots[peerIdx] = DisconnectedSlotInfo{};
        if (ph == PEER_JOIN_LOBBY_READY && slot.controlSock != INVALID_SOCKET) {
            SendMsg(slot.controlSock, MSG_ABORT, 0, -1,
                    Tr("вы были исключены хостом", "kicked from server by host"));
        }
        if (slot.controlSock != INVALID_SOCKET) {
            NetworkShutdownSocket(slot.controlSock);
        }
        if (slot.workerThread != nullptr) {
            threadToJoin = slot.workerThread;
            slot.workerThread = nullptr;
        } else {
            if (slot.controlSock != INVALID_SOCKET) {
                sockToClose = slot.controlSock;
                slot.controlSock = INVALID_SOCKET;
            }
            ResetHostPeerSlotLocked(peerIdx, false);
        }
    }
    LeaveCriticalSection(&g_peersLock);

    if (threadToJoin) {
        if (GetThreadId(threadToJoin) != GetCurrentThreadId()) {
            WaitForSingleObject(threadToJoin, 2000);
        }
        CloseHandle(threadToJoin);
        EnterCriticalSection(&g_peersLock);
        if (g_peers[peerIdx].controlSock != INVALID_SOCKET) {
            sockToClose = g_peers[peerIdx].controlSock;
            g_peers[peerIdx].controlSock = INVALID_SOCKET;
        }
        ResetHostPeerSlotLocked(peerIdx, false);
        LeaveCriticalSection(&g_peersLock);
    }
    if (sockToClose != INVALID_SOCKET) {
        NetworkCloseSocket(sockToClose);
    }
    if (!ModSync_IsSessionDlcMaskLocked()) {
        ModSync_SetPeerDlcMask(playerSlot, 0u, false);
    }
    if (wasLiveUpgraded) {
        LockstepNet_HostRemovePeer(playerSlot, "kick", true);
        HostBroadcastCurrentRoster();
        if (!TwoStates_IsActive() && LockstepNet_ActivePeerCount() == 0) {
            Determinism_RequestSpeed(0);
        }
    }
    HostRefreshPresenceAndLanDiscovery(EffectiveSaveSyncPort());
    SaveStatus("[HOST] kicked player #%d (%s)", playerSlot, kickedName);
    return true;
}

bool SaveSync_GetHotJoinStatus(SaveSyncHotJoinStatus* outStatus)
{
    if (!outStatus) return false;
    memset(outStatus, 0, sizeof(*outStatus));

    if (g_isHost) {
        const SessionState st = g_state;
        const bool inBarrier = g_inHotJoinBarrier.load(std::memory_order_acquire);
        if (st != SESSION_HOST_IN_GAME && !(st == SESSION_HOST_JOINING && inBarrier)) {
            return false;
        }
        int joiningCount = 0;
        char latestName[48] = "";
        EnsurePeersLock();
        EnterCriticalSection(&g_peersLock);
        for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
            const HostPeerSlot& s = g_peers[i];
            const int ph = s.phase.load(std::memory_order_acquire);
            if (!IsPeerPhaseOccupied(ph) || ph == PEER_JOIN_UPGRADED) continue;
            if (s.isBarrierVeteran) continue;
            ++joiningCount;
            if (s.playerName[0]) {
                strncpy_s(latestName, sizeof(latestName), s.playerName, _TRUNCATE);
            }
        }
        LeaveCriticalSection(&g_peersLock);

        if (!inBarrier && joiningCount <= 0) return false;
        outStatus->active = true;
        outStatus->inBarrier = inBarrier;
        outStatus->joiningCount = joiningCount;
        outStatus->barrierTick = g_activeBarrierTick.load(std::memory_order_acquire);
        strncpy_s(outStatus->latestPeerName, sizeof(outStatus->latestPeerName),
                  latestName[0] ? latestName : "Player", _TRUNCATE);
        if (inBarrier) {
            _snprintf_s(outStatus->bannerText, sizeof(outStatus->bannerText), _TRUNCATE,
                        Tr("Синхронизация мира для нового игрока (%s) на тике %llu...",
                           "Synchronizing world for %s at tick %llu..."),
                        outStatus->latestPeerName,
                        static_cast<unsigned long long>(outStatus->barrierTick));
        } else {
            _snprintf_s(outStatus->bannerText, sizeof(outStatus->bannerText), _TRUNCATE,
                        Tr("Подключается %s (фоновая проверка модов и сохранения без паузы)...",
                           "%s is joining (background preflight, zero pause)..."),
                        outStatus->latestPeerName);
        }
        return true;
    }

    if (g_clientCtx.inHotJoinBarrier.load(std::memory_order_acquire)) {
        outStatus->active = true;
        outStatus->inBarrier = true;
        outStatus->joiningCount = 1;
        outStatus->barrierTick = g_clientCtx.pendingBarrierTick.load(std::memory_order_acquire);
        _snprintf_s(outStatus->bannerText, sizeof(outStatus->bannerText), _TRUNCATE,
                    Tr("Подключение нового игрока — синхронизация на тике %llu...",
                       "New player hot-joining — synchronizing at tick %llu..."),
                    static_cast<unsigned long long>(outStatus->barrierTick));
        return true;
    }
    return false;
}

void SaveSync_GetPlayerCounts(int* outCur, int* outMax)
{
    const int effMax = TwoStates_GetEffectiveMaxPlayers();
    const SessionState st = g_state;
    if (st == SESSION_IDLE) {
        if (LockstepNet_IsConnected()) {
            const int activePeers = LockstepNet_ActivePeerCount();
            if (outCur) *outCur = LockstepNet_IsHost() ? (1 + activePeers) : 2;
        } else {
            if (outCur) *outCur = 0;
        }
        if (outMax) *outMax = effMax;
        return;
    }

    if (g_isHost) {
        EnsurePeersLock();
        EnterCriticalSection(&g_peersLock);
        const int occ = CountOccupiedHostPeersLocked();
        LeaveCriticalSection(&g_peersLock);
        if (outCur) *outCur = std::clamp(1 + occ, 1, effMax);
        if (outMax) *outMax = effMax;
        return;
    }

    LockstepRosterEntry roster[LOCKSTEP_MAX_PLAYERS] = {};
    const int rCount = LockstepNet_GetRoster(roster, LOCKSTEP_MAX_PLAYERS);
    int activeCount = 0;
    for (int i = 0; i < rCount; ++i) {
        if (roster[i].active) ++activeCount;
    }
    const int cliMax = std::clamp(static_cast<int>(g_clientCtx.welcomeMaxPlayers.load(std::memory_order_acquire)),
                                  2, LOCKSTEP_MAX_PLAYERS);
    const int cliCur = (activeCount > 0)
        ? activeCount
        : std::clamp(static_cast<int>(g_clientCtx.welcomeCurPlayers.load(std::memory_order_acquire)), 1, cliMax);
    if (outCur) *outCur = cliCur;
    if (outMax) *outMax = cliMax;
}

// ---------------------------------------------------------------------------
// Join Diagnostics, Control Framing & Step 7 Socket Upgrade
// ---------------------------------------------------------------------------

static void HostStep(SOCKET sock, int step, const char* text, int percent = -1)
{
    SyncBlock_SetStep(step, JOIN_STEPS, text, percent);
    SaveStatus("[HOST] step %d/%d: %s", step, JOIN_STEPS, text);
    (void)sock;
}

static bool TryRecvJoinLogBundle(SOCKET sock, int byteSize, int playerSlot = 2, volatile bool* cancelFlag = nullptr)
{
    if (byteSize <= 0 || byteSize > (2 << 20)) return true;
    std::vector<unsigned char> logBuf(static_cast<size_t>(byteSize));
    if (!NetworkRecvExact(sock, logBuf.data(), logBuf.size(), (cancelFlag != nullptr) ? cancelFlag : &g_disconnectRequested)) {
        return false;
    }
    DiagLog_SaveRemoteClientLogBundleEx(logBuf.data(), logBuf.size(), playerSlot);
    return true;
}

static void SendJoinDiagLogBundleIfEnabled(SOCKET sock, const char* reason)
{
    if (!TwoStates_GetSendClientLogs()) return;
    std::vector<unsigned char> logBundle;
    if (DiagLog_BuildClientLogBundle(logBundle, reason)) {
        if (SendMsg(sock, MSG_CLIENT_LOGS, static_cast<int>(logBundle.size()), -1, "")) {
            NetworkSendExact(sock, logBundle.data(), logBundle.size());
        }
    }
}

static bool WaitForReadableMsgWithTimeout(SOCKET sock, ULONGLONG deadlineTick, volatile bool* cancelFlag)
{
    volatile bool* effCancel = cancelFlag ? cancelFlag : &g_disconnectRequested;
    for (;;) {
        if (*effCancel || g_disconnectRequested) return false;
        const ULONGLONG now = GetTickCount64();
        if (now >= deadlineTick) return false;
        const ULONGLONG rem = deadlineTick - now;
        const DWORD stepMs = (rem > 200ULL) ? 200u : static_cast<DWORD>(rem);
        const int pr = NetworkPollReadableBytes(sock, stepMs, sizeof(SessionMsg));
        if (pr > 0) return true;
        if (pr < 0) return false;
    }
}

static bool WaitForJoinControlMsgEx(SOCKET sock, int targetCodeA, int targetCodeB, bool isHost,
                                    const char* disconnectErr, const char* abortFmt, const char* stepFmt,
                                    DWORD timeoutMs = 0, SessionMsg* outMatchedMsg = nullptr,
                                    bool setSessionErrors = true, int playerSlot = 2,
                                    volatile bool* cancelFlag = nullptr)
{
    volatile bool* effCancel = cancelFlag ? cancelFlag : &g_disconnectRequested;
    ULONGLONG deadlineTick = (timeoutMs > 0) ? (GetTickCount64() + static_cast<ULONGLONG>(timeoutMs)) : 0ULL;
    int lastLoggedPeerStep = -1;
    for (;;) {
        if (*effCancel || g_disconnectRequested) return false;
        if (timeoutMs > 0 && !WaitForReadableMsgWithTimeout(sock, deadlineTick, effCancel)) {
            if (setSessionErrors && !g_disconnectRequested && !(*effCancel) && disconnectErr && disconnectErr[0]) {
                SetSessionError("%s", disconnectErr);
            }
            return false;
        }
        SessionMsg m = {};
        if (!RecvMsgEx(sock, &m, effCancel)) {
            if (setSessionErrors && !g_disconnectRequested && !(*effCancel) && disconnectErr && disconnectErr[0]) {
                SetSessionError("%s", disconnectErr);
            }
            return false;
        }
        if (m.code == targetCodeA || m.code == targetCodeB) {
            if (outMatchedMsg != nullptr) *outMatchedMsg = m;
            return true;
        }
        if (m.code == MSG_ABORT) {
            if (setSessionErrors && abortFmt && abortFmt[0]) {
                SetSessionError(abortFmt, m.text);
                if (isHost) SaveStatus("[HOST] player #%d gave up: %s", playerSlot, m.text);
            }
            return false;
        }
        if (m.code == MSG_CLIENT_LOGS) {
            if (!TryRecvJoinLogBundle(sock, m.step, playerSlot, effCancel)) return false;
            if (timeoutMs > 0) {
                deadlineTick = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
            }
            continue;
        }
        if (m.code == MSG_STEP) {
            if (timeoutMs > 0) {
                deadlineTick = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
            }
            char text[160] = {};
            _snprintf_s(text, sizeof(text), _TRUNCATE, stepFmt ? stepFmt : "%s", m.text);
            const int uiStep = isHost ? ((m.step < 5) ? 5 : m.step) : m.step;
            if (setSessionErrors && isHost && m.step != 5 && m.step != lastLoggedPeerStep) {
                lastLoggedPeerStep = m.step;
                HostStep(sock, uiStep, text, m.percent);
            } else if (!isHost || setSessionErrors) {
                SyncBlock_SetStep(uiStep, JOIN_STEPS, text, m.percent);
            }
        }
    }
}

static bool WaitForJoinControlMsg(SOCKET sock, int targetCode, bool isHost,
                                  const char* disconnectErr, const char* abortFmt, const char* stepFmt,
                                  DWORD timeoutMs = 0)
{
    return WaitForJoinControlMsgEx(sock, targetCode, targetCode, isHost,
                                   disconnectErr, abortFmt, stepFmt, timeoutMs, nullptr, true);
}

void SaveSync_FormatWorldLoadHeartbeatText(bool isHostLoader, unsigned long long elapsedSec,
                                           bool russian, char* outBuf, size_t outCap)
{
    if (!outBuf || outCap == 0) return;
    if (isHostLoader) {
        _snprintf_s(outBuf, outCap, _TRUNCATE,
                    russian ? "загрузка карты у хоста (%llu с)" : "host loading world (%llus)",
                    elapsedSec);
    } else {
        _snprintf_s(outBuf, outCap, _TRUNCATE,
                    russian ? "загрузка мира (%llu с)" : "loading the world (%llus)",
                    elapsedSec);
    }
}

bool SaveSync_SendWorldLoadHeartbeatForTest(uintptr_t controlSockHandle, bool isHostLoader,
                                            unsigned long long elapsedSec)
{
    const SOCKET sock = static_cast<SOCKET>(controlSockHandle);
    if (sock == INVALID_SOCKET) return false;
    char hbText[64] = {};
    SaveSync_FormatWorldLoadHeartbeatText(
        isHostLoader, elapsedSec, Lang_Get() == MP_LANG_RU, hbText, sizeof(hbText));
    return SendMsg(sock, MSG_STEP, isHostLoader ? 7 : 6, -1, hbText);
}

struct WorldLoadHeartbeatCtx {
    SOCKET sock = INVALID_SOCKET;
    bool isHostLoader = true;
    bool checkPeerGone = false;
    bool sendFailed = false;
    ULONGLONG startTick = 0;
    ULONGLONG lastHeartbeatTick = 0;
};

static void TickWorldLoadHeartbeat(WorldLoadHeartbeatCtx* ctx)
{
    if (!ctx || g_disconnectRequested) return;
    const ULONGLONG now = GetTickCount64();
    if (ctx->startTick == 0) {
        ctx->startTick = now;
        ctx->lastHeartbeatTick = now;
    }
    if ((now - ctx->lastHeartbeatTick) < static_cast<ULONGLONG>(SAVE_SYNC_LOAD_HEARTBEAT_INTERVAL_MS)) {
        return;
    }
    ctx->lastHeartbeatTick = now;
    const unsigned long long elapsedSec =
        static_cast<unsigned long long>((now >= ctx->startTick) ? ((now - ctx->startTick) / 1000ULL) : 0ULL);
    char localText[128] = {};
    if (ctx->isHostLoader) {
        _snprintf_s(localText, sizeof(localText), _TRUNCATE,
                    Tr("Загрузка общего мира (%llu с)...", "Loading the shared world (%llus)..."),
                    elapsedSec);
        SyncBlock_SetStep(5, JOIN_STEPS, localText, -1);
    } else {
        _snprintf_s(localText, sizeof(localText), _TRUNCATE,
                    Tr("Загрузка мира (%llu с)...", "Loading the world (%llus)..."),
                    elapsedSec);
        SyncBlock_SetStep(6, JOIN_STEPS, localText, -1);
    }
    if (ctx->sock != INVALID_SOCKET && !ctx->sendFailed) {
        if (!SaveSync_SendWorldLoadHeartbeatForTest(
                static_cast<uintptr_t>(ctx->sock), ctx->isHostLoader, elapsedSec)) {
            ctx->sendFailed = true;
        }
    }
}

static bool WorldLoadPollAbortAndHeartbeatCb(void* rawCtx)
{
    WorldLoadHeartbeatCtx* ctx = static_cast<WorldLoadHeartbeatCtx*>(rawCtx);
    if (!ctx) return false;
    if (ctx->checkPeerGone && NetworkPeerGone(ctx->sock)) {
        return true;
    }
    TickWorldLoadHeartbeat(ctx);
    return false;
}

static bool HostAwaitPeerStep7Ready(SOCKET controlSock, DWORD readyTimeoutMs,
                                    bool setSessionErrors, bool* outPeerRequestedFallback,
                                    int playerSlot = 2, volatile bool* cancelFlag = nullptr)
{
    if (outPeerRequestedFallback) *outPeerRequestedFallback = false;
    if (controlSock == INVALID_SOCKET) return false;

    const char* dropErr = setSessionErrors
        ? Tr("Второй игрок отключился во время загрузки мира", "the player dropped while loading")
        : "";
    const char* abortFmt = setSessionErrors
        ? Tr("Второй игрок отменил подключение: %s", "the player gave up: %s")
        : "";
    SessionMsg readyMsg = {};
    if (!WaitForJoinControlMsgEx(
            controlSock, MSG_READY, MSG_READY, true,
            dropErr, abortFmt,
            Tr("Ожидание игрока — %s", "Waiting for the player - %s"),
            readyTimeoutMs, &readyMsg, setSessionErrors, playerSlot, cancelFlag)) {
        return false;
    }
    if (readyMsg.percent != SAVE_SYNC_STEP7_UPGRADE_CAPABLE) {
        if (outPeerRequestedFallback) *outPeerRequestedFallback = true;
        Logf("republicmp  [SAVE_SYNC] step7_socket_upgrade role=HOST ok=0 reason=legacy_peer_fallback slot=%d",
             playerSlot);
        return false;
    }
    return true;
}

static bool HostCompletePeerStep7Upgrade(SOCKET controlSock, DWORD ackTimeoutMs,
                                         bool setSessionErrors, int playerSlot = 2,
                                         volatile bool* cancelFlag = nullptr)
{
    if (controlSock == INVALID_SOCKET) return false;
    const char* dropErr = setSessionErrors
        ? Tr("Второй игрок отключился во время загрузки мира", "the player dropped while loading")
        : "";
    const char* abortFmt = setSessionErrors
        ? Tr("Второй игрок отменил подключение: %s", "the player gave up: %s")
        : "";
    if (!SendMsg(controlSock, MSG_LOCKSTEP_UPGRADE, 7, 100, "lockstep upgrade")) {
        if (setSessionErrors && !g_disconnectRequested) {
            SetSessionError("%s", dropErr);
        }
        Logf("republicmp  [SAVE_SYNC] step7_socket_upgrade role=HOST ok=0 reason=send_upgrade_failed slot=%d",
             playerSlot);
        return false;
    }
    SessionMsg ackMsg = {};
    if (!WaitForJoinControlMsgEx(
            controlSock, MSG_LOCKSTEP_ACK, MSG_LOCKSTEP_ACK, true,
            dropErr, abortFmt,
            Tr("Запуск Lockstep — %s", "Starting Lockstep - %s"),
            ackTimeoutMs, &ackMsg, setSessionErrors, playerSlot, cancelFlag)) {
        Logf("republicmp  [SAVE_SYNC] step7_socket_upgrade role=HOST ok=0 reason=ack_timeout_or_drop slot=%d",
             playerSlot);
        return false;
    }
    if (!NetworkPrepareLockstepSocket(controlSock)) {
        if (setSessionErrors && !g_disconnectRequested) {
            SetSessionError("%s", dropErr);
        }
        Logf("republicmp  [SAVE_SYNC] step7_socket_upgrade role=HOST ok=0 reason=prepare_failed slot=%d",
             playerSlot);
        return false;
    }
    Logf("republicmp  [SAVE_SYNC] step7_socket_upgrade role=HOST ok=1 transport=%s slot=%d",
         SteamP2P_IsSteamSocket(controlSock) ? "SteamP2P" : "TCP", playerSlot);
    return true;
}

static bool HostUpgradeSocketForLockstep(SOCKET controlSock, DWORD readyTimeoutMs, DWORD ackTimeoutMs,
                                         bool setSessionErrors, bool* outPeerRequestedFallback,
                                         int playerSlot = 2, volatile bool* cancelFlag = nullptr)
{
    if (!HostAwaitPeerStep7Ready(controlSock, readyTimeoutMs, setSessionErrors,
                                 outPeerRequestedFallback, playerSlot, cancelFlag)) {
        return false;
    }
    return HostCompletePeerStep7Upgrade(controlSock, ackTimeoutMs, setSessionErrors, playerSlot, cancelFlag);
}

static bool ClientUpgradeSocketForLockstep(SOCKET controlSock, DWORD readyTimeoutMs,
                                           bool setSessionErrors, bool* outHostRequestedFallback)
{
    if (outHostRequestedFallback) *outHostRequestedFallback = false;
    if (controlSock == INVALID_SOCKET) return false;

    const char* dropErr = setSessionErrors
        ? Tr("Хост отключился во время загрузки общего мира", "the host dropped while loading the shared world")
        : "";
    const char* abortFmt = setSessionErrors
        ? Tr("Хост прервал загрузку: %s", "the host gave up: %s")
        : "";
    if (!SendMsg(controlSock, MSG_READY, 7, SAVE_SYNC_STEP7_UPGRADE_CAPABLE, "client ready")) {
        if (setSessionErrors && !g_disconnectRequested) {
            SetSessionError("%s", dropErr);
        }
        return false;
    }

    const ULONGLONG waitStart = GetTickCount64();
    SessionMsg reply = {};
    const bool signaled = WaitForJoinControlMsgEx(
        controlSock, MSG_LOCKSTEP_UPGRADE, MSG_READY, false,
        dropErr, abortFmt,
        Tr("Ожидание хоста — %s", "Waiting for the host - %s"),
        readyTimeoutMs, &reply, setSessionErrors);
    const ULONGLONG waitedMs = GetTickCount64() - waitStart;
    Logf("republicmp  [SAVE_SYNC] step7_ready_wait waitedMs=%llu signaled=%d code=%d",
         static_cast<unsigned long long>(waitedMs), signaled ? 1 : 0, signaled ? reply.code : -1);
    if (!signaled) {
        return false;
    }
    if (reply.code == MSG_READY) {
        if (outHostRequestedFallback) *outHostRequestedFallback = true;
        Logf("republicmp  [SAVE_SYNC] step7_socket_upgrade role=CLIENT ok=0 reason=host_listen_fallback");
        return false;
    }

    SyncBlock_SetStep(7, JOIN_STEPS,
                      Tr("Переключение канала в режим Lockstep...", "Activating Lockstep simulation channel..."),
                      -1);
    if (!SendMsg(controlSock, MSG_LOCKSTEP_ACK, 7, 100, "lockstep ack") ||
        !NetworkPrepareLockstepSocket(controlSock)) {
        if (setSessionErrors && !g_disconnectRequested) {
            SetSessionError("%s", dropErr);
        }
        Logf("republicmp  [SAVE_SYNC] step7_socket_upgrade role=CLIENT ok=0 reason=ack_or_prepare_failed");
        return false;
    }
    Logf("republicmp  [SAVE_SYNC] step7_socket_upgrade role=CLIENT ok=1 transport=%s",
         SteamP2P_IsSteamSocket(controlSock) ? "SteamP2P" : "TCP");
    return true;
}

struct Step7ListenReadyCtx {
    SOCKET controlSock;
    unsigned short port;
};

static void NotifyClientLockstepListening(void* ctx)
{
    if (!ctx) return;
    const Step7ListenReadyCtx* readyCtx = static_cast<const Step7ListenReadyCtx*>(ctx);
    const unsigned short port = (readyCtx->port != 0)
        ? readyCtx->port
        : static_cast<unsigned short>(LOCKSTEP_PORT);
    const bool isSteamControl = (readyCtx->controlSock != INVALID_SOCKET) &&
                                SteamP2P_IsSteamSocket(readyCtx->controlSock);
    if (!isSteamControl && !NetworkIsCurrentListenTcpBound()) {
        Logf("republicmp  [SAVE_SYNC] step7_listen_abort reason=tcp_bind_failed port=%u",
             static_cast<unsigned>(port));
        NetworkAbortCurrentListenWait();
        return;
    }
    Logf("republicmp  [SAVE_SYNC] step7_listen_ready port=%u", static_cast<unsigned>(port));
    if (readyCtx->controlSock != INVALID_SOCKET &&
        !SendMsg(readyCtx->controlSock, MSG_READY, 7, -1, "lockstep listening")) {
        Logf("republicmp  [SAVE_SYNC] step7_listen_abort reason=control_send_failed port=%u",
             static_cast<unsigned>(port));
        NetworkAbortCurrentListenWait();
    }
}

static bool WaitForStep7HostReady(SOCKET sock, const char* disconnectErr,
                                  const char* abortFmt, const char* stepFmt,
                                  DWORD timeoutMs)
{
    const ULONGLONG waitStart = GetTickCount64();
    const bool signaled = WaitForJoinControlMsg(
        sock, MSG_READY, false, disconnectErr, abortFmt, stepFmt, timeoutMs);
    const ULONGLONG waitedMs = GetTickCount64() - waitStart;
    Logf("republicmp  [SAVE_SYNC] step7_ready_wait waitedMs=%llu signaled=%d",
         static_cast<unsigned long long>(waitedMs), signaled ? 1 : 0);
    return signaled;
}

static void LogSaveSyncTransferDone(const char* role, bool rejoin, bool usedDelta,
                                    bool isSteam, uint64_t bytes,
                                    LARGE_INTEGER startQpc, LARGE_INTEGER endQpc,
                                    LARGE_INTEGER freq, bool ok)
{
    ULONGLONG elapsedUs = 0ULL;
    if (freq.QuadPart > 0 && endQpc.QuadPart > startQpc.QuadPart) {
        const unsigned long long ticks = static_cast<unsigned long long>(endQpc.QuadPart - startQpc.QuadPart);
        const unsigned long long hz = static_cast<unsigned long long>(freq.QuadPart);
        elapsedUs = (ticks / hz) * 1000000ULL + ((ticks % hz) * 1000000ULL) / hz;
    }
    const ULONGLONG ms = elapsedUs / 1000ULL;
    const double secs = (elapsedUs > 0ULL) ? (static_cast<double>(elapsedUs) / 1000000.0) : 0.000001;
    const double mbps = (bytes > 0ULL) ? ((static_cast<double>(bytes) / (1024.0 * 1024.0)) / secs) : 0.0;
    SaveStatus("[SAVE_SYNC] transfer_done role=%s rejoin=%d delta=%d transport=%s bytes=%llu ms=%llu mbps=%.2f ok=%d",
               role, rejoin ? 1 : 0, usedDelta ? 1 : 0,
               isSteam ? "SteamP2P" : "TCP",
               static_cast<unsigned long long>(bytes),
               static_cast<unsigned long long>(ms),
               mbps, ok ? 1 : 0);
}

static void HostLogDeltaPackStats(const SaveDeltaStats& deltaStats)
{
    SaveStatus("[SAVE_DELTA] host: used=%d raw=%llu archive=%llu reused=%llu files=%u (skipped=%u patched=%u full=%u) aborts80=%u blkStream=%llu packMs=%llu reason=%s",
               deltaStats.usedDelta ? 1 : 0,
               static_cast<unsigned long long>(deltaStats.rawBytes),
               static_cast<unsigned long long>(deltaStats.archiveBytes),
               static_cast<unsigned long long>(deltaStats.reusedBytes),
               deltaStats.totalFiles, deltaStats.skippedFiles,
               deltaStats.patchedFiles, deltaStats.fullFiles,
               deltaStats.aborts80,
               static_cast<unsigned long long>(deltaStats.blockStreamBytes),
               static_cast<unsigned long long>(deltaStats.elapsedMs),
               deltaStats.reason.empty() ? "delta" : deltaStats.reason.c_str());
}

static bool HostRecvDeltaManifest(SOCKET sock, SaveDeltaManifest* outManifest,
                                  bool setSessionErr = true, volatile bool* cancelFlag = nullptr)
{
    if (!outManifest) return false;
    volatile bool* effCancel = cancelFlag ? cancelFlag : &g_disconnectRequested;
    const ULONGLONG startTick = GetTickCount64();
    outManifest->blockSize = SAVE_DELTA_BLOCK_SIZE;
    outManifest->files.clear();

    auto logRecv = [&](uint32_t bytes, size_t files, uint64_t blocks, uint32_t blkSize,
                       bool parseOk, const char* err) {
        const ULONGLONG ms = GetTickCount64() - startTick;
        Logf("republicmp  [SAVE_DELTA] manifest_recv role=HOST bytes=%u files=%zu blocks=%llu blockSize=%u parseOk=%d err=%s ms=%llu",
             static_cast<unsigned>(bytes), files,
             static_cast<unsigned long long>(blocks), blkSize,
             parseOk ? 1 : 0, err ? err : "none",
             static_cast<unsigned long long>(ms));
    };

    uint32_t manifestLen = 0;
    if (!NetworkRecvExact(sock, &manifestLen, sizeof(manifestLen), effCancel)) {
        logRecv(0u, 0u, 0ULL, 0u, false, "io_err");
        if (setSessionErr) {
            SetSessionError(Tr("Игрок отключился при обмене метаданными сохранения",
                               "the player dropped during save delta manifest exchange"));
        }
        return false;
    }
    if (manifestLen > SAVE_DELTA_MAX_MANIFEST) {
        logRecv(manifestLen, 0u, 0ULL, 0u, false, "oversize");
        if (setSessionErr) {
            SetSessionError(Tr("Некорректный размер дельта-манифеста (%u байт)",
                               "invalid save delta manifest size (%u bytes)"), manifestLen);
        }
        return false;
    }
    bool parseOk = true;
    const char* parseErr = "none";
    uint64_t totalBlocks = 0;
    if (manifestLen > 0) {
        std::vector<uint8_t> buf(manifestLen);
        if (!NetworkRecvExact(sock, buf.data(), buf.size(), effCancel)) {
            logRecv(manifestLen, 0u, 0ULL, 0u, false, "io_err");
            if (setSessionErr) {
                SetSessionError(Tr("Игрок отключился при передаче дельта-манифеста",
                                   "the player dropped while sending save delta manifest"));
            }
            return false;
        }
        if (!SaveDelta_ParseManifest(buf.data(), buf.size(), outManifest, &parseErr)) {
            parseOk = false;
            Logf("republicmp  [SAVE_DELTA] host: manifest parse failed (%u bytes, err=%s) - falling back to full ZIP",
                 static_cast<unsigned>(manifestLen), parseErr ? parseErr : "bounds");
            outManifest->files.clear();
        } else {
            for (const SaveDeltaFileEntry& fe : outManifest->files) {
                totalBlocks += static_cast<uint64_t>(fe.blockHashes.size());
            }
        }
    }
    logRecv(manifestLen, outManifest->files.size(), totalBlocks, outManifest->blockSize, parseOk, parseErr);
    return true;
}

// ---------------------------------------------------------------------------
// Incoming Precheck / Hot-Join Phase 1 Worker (Zero-Pause Background Preflight)
// ---------------------------------------------------------------------------

struct IncomingWorkerParam {
    SOCKET sock;
    bool inGamePhase;
    uint16_t listenPort;
};

static void SetPeerStatusText(int peerIdx, const char* text)
{
    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    if (peerIdx >= 0 && peerIdx < LOCKSTEP_MAX_PEERS) {
        strncpy_s(g_peers[peerIdx].statusText, sizeof(g_peers[peerIdx].statusText),
                  text ? text : "", _TRUNCATE);
    }
    LeaveCriticalSection(&g_peersLock);
}

static void AbortPeerPrecheckAndReleaseSlot(int peerIdx, SOCKET sock, const char* abortReason)
{
    if (abortReason && abortReason[0] && sock != INVALID_SOCKET) {
        SendMsg(sock, MSG_ABORT, 0, -1, abortReason);
    }
    HANDLE selfHandle = nullptr;
    int playerSlot = peerIdx + 2;
    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    if (peerIdx >= 0 && peerIdx < LOCKSTEP_MAX_PEERS) {
        HostPeerSlot& slot = g_peers[peerIdx];
        playerSlot = slot.playerSlot;
        const bool preserveBarrierVeteran =
            !slot.cancelPeer && slot.isBarrierVeteran && !g_disconnectRequested;
        if (preserveBarrierVeteran) {
            DisconnectedSlotInfo& disc = g_disconnectedSlots[peerIdx];
            disc.occupied = true;
            disc.playerSlot = slot.playerSlot;
            disc.steamId = slot.steamId;
            disc.reconnectToken = slot.reconnectToken;
            disc.colorIdx = slot.colorIdx;
            strncpy_s(disc.playerName, sizeof(disc.playerName),
                      slot.playerName[0] ? slot.playerName : "Player", _TRUNCATE);
            strncpy_s(disc.peerAddr, sizeof(disc.peerAddr), slot.peerAddr, _TRUNCATE);
            strncpy_s(disc.dropReason, sizeof(disc.dropReason), "barrier_precheck_drop", _TRUNCATE);
            disc.droppedTickMs = GetTickCount64();
        }
        if (slot.controlSock == sock) {
            slot.controlSock = INVALID_SOCKET;
        }
        selfHandle = slot.workerThread;
        slot.workerThread = nullptr;
        // Keep DisconnectedSlotInfo reservation intact if a reconnect attempt failed precheck.
        ResetHostPeerSlotLocked(peerIdx, true);
    }
    LeaveCriticalSection(&g_peersLock);

    if (!ModSync_IsSessionDlcMaskLocked()) {
        ModSync_SetPeerDlcMask(playerSlot, 0u, false);
    }
    if (sock != INVALID_SOCKET) {
        NetworkCloseSocket(sock);
    }
    if (selfHandle) {
        CloseHandle(selfHandle);
    }
    HostRefreshPresenceAndLanDiscovery(EffectiveSaveSyncPort());
}

static bool AssignHostPeerSlotForIncomingHello(SOCKET sock, const SessionHelloV74& hello,
                                               bool inGamePhase, SessionWelcomeV74* outWelcome,
                                               int* outPeerIdx, bool* outIsBarrierVeteran)
{
    if (outPeerIdx) *outPeerIdx = -1;
    if (outIsBarrierVeteran) *outIsBarrierVeteran = false;

    char peerAddr[64] = {};
    NetworkGetPeerName(sock, peerAddr, sizeof(peerAddr));

    MakeWelcomeV74(outWelcome, g_resyncing || inGamePhase);

    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    const SessionState st = g_state;
    const int effMax = TwoStates_GetEffectiveMaxPlayers();
    const int maxPeerSlots = std::clamp(effMax - 1, 1, LOCKSTEP_MAX_PEERS);
    const int curOccupied = CountOccupiedHostPeersLocked();

    const int vetIdx = MatchBarrierVeteranSlotLocked(hello);
    if (vetIdx >= 0) {
        HostPeerSlot& slot = g_peers[vetIdx];
        slot.expectingBarrierReconnect = false;
        slot.isBarrierVeteran = true;
        slot.controlSock = sock;
        slot.cancelPeer = false;
        slot.phase.store(PEER_JOIN_PRECHECKING, std::memory_order_release);
        strncpy_s(slot.peerAddr, sizeof(slot.peerAddr), peerAddr, _TRUNCATE);
        strncpy_s(slot.statusText, sizeof(slot.statusText),
                  Tr("Синхронизация барьера...", "Barrier sync..."), _TRUNCATE);
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                        &slot.workerThread, 0, FALSE, DUPLICATE_SAME_ACCESS);

        outWelcome->accepted = 1u;
        outWelcome->assignedPlayerSlot = static_cast<uint8_t>(vetIdx + 2);
        outWelcome->assignedColorIdx = slot.colorIdx;
        outWelcome->curPlayers = static_cast<uint8_t>(std::clamp(1 + curOccupied, 1, effMax));
        outWelcome->maxPlayers = static_cast<uint8_t>(effMax);
        outWelcome->joinPhase = SESSION_JOIN_HOTJOIN_BARRIER;
        outWelcome->dlcMaskLocked = 1u;
        outWelcome->effectiveCommonDlcMask = ModSync_GetLockedCommonDlcMask();
        outWelcome->hotJoinTick = g_activeBarrierTick.load(std::memory_order_acquire);
        LeaveCriticalSection(&g_peersLock);

        if (outPeerIdx) *outPeerIdx = vetIdx;
        if (outIsBarrierVeteran) *outIsBarrierVeteran = true;
        return true;
    }

    auto rejectLocked = [&](const char* reason) -> bool {
        outWelcome->accepted = 0u;
        outWelcome->curPlayers = static_cast<uint8_t>(std::clamp(1 + curOccupied, 1, effMax));
        outWelcome->maxPlayers = static_cast<uint8_t>(effMax);
        strncpy_s(outWelcome->rejectReason, sizeof(outWelcome->rejectReason), reason, _TRUNCATE);
        LeaveCriticalSection(&g_peersLock);
        return false;
    };

    if (g_disconnectRequested || (st != SESSION_HOST_LISTENING && st != SESSION_HOST_IN_GAME)) {
        return rejectLocked(Tr("Сервер сейчас выполняет загрузку мира — попробуйте через несколько секунд",
                               "Server is currently loading the world — try again in a few seconds"));
    }
    if (st == SESSION_HOST_LISTENING && g_lobbyStartRequested.load(std::memory_order_acquire)) {
        return rejectLocked(Tr("Хост уже запускает игру — подключитесь после загрузки мира",
                               "Host is starting the game — join once the world finishes loading"));
    }
    if ((1 + curOccupied) >= effMax) {
        return rejectLocked(Tr("Сервер полон", "Server is full"));
    }

    int assignedIdx = MatchDisconnectedReconnectSlotLocked(hello, maxPeerSlots);
    const bool matchedReconnect = (assignedIdx >= 0);
    if (!matchedReconnect) {
        if (st == SESSION_HOST_IN_GAME) {
            if (TwoStates_GetMode() == COOP_MODE_TWO_STATES) {
                return rejectLocked(Tr("Режим «Два государства» поддерживает максимум 2 игроков",
                                       "Two-States mode allows a maximum of 2 players"));
            }
            if (!TwoStates_GetAllowHotJoin()) {
                return rejectLocked(Tr("Подключение во время игры отключено хостом",
                                       "Mid-game hot-join is disabled by the host"));
            }
        }
        assignedIdx = FindFreeFreshPeerSlotLocked(hello.requestedSlot, maxPeerSlots);
    }
    if (assignedIdx < 0) {
        return rejectLocked(Tr("Нет свободных слотов игроков", "No free player slots available"));
    }

    HostPeerSlot& slot = g_peers[assignedIdx];
    ResetHostPeerSlotLocked(assignedIdx, true);
    slot.playerSlot = assignedIdx + 2;
    slot.controlSock = sock;
    slot.cancelPeer = false;
    slot.steamId = hello.steamId;
    slot.reconnectToken = hello.reconnectToken;
    strncpy_s(slot.playerName, sizeof(slot.playerName),
              hello.playerName[0] ? hello.playerName : "Player", _TRUNCATE);
    strncpy_s(slot.peerAddr, sizeof(slot.peerAddr), peerAddr, _TRUNCATE);
    strncpy_s(slot.statusText, sizeof(slot.statusText),
              Tr("Проверка модов и DLC...", "Checking mods & DLCs..."), _TRUNCATE);
    slot.isReconnect = matchedReconnect;
    if (matchedReconnect) {
        const DisconnectedSlotInfo& disc = g_disconnectedSlots[assignedIdx];
        slot.colorIdx = ChooseColorForPeerSlotLocked(assignedIdx, disc.colorIdx);
        if (disc.hasSavedCam) {
            char camId[64] = {};
            FormatPlayerCameraIdToken(slot.steamId, slot.reconnectToken, camId, sizeof(camId));
            TwoStates_SetSavedSlotCamera(slot.playerSlot, disc.camPos, disc.camLook, camId);
        }
    } else {
        slot.colorIdx = ChooseColorForPeerSlotLocked(assignedIdx, hello.preferredColorIdx);
    }
    slot.lastHeartbeatMs = GetTickCount64();
    slot.phase.store(PEER_JOIN_PRECHECKING, std::memory_order_release);
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                    &slot.workerThread, 0, FALSE, DUPLICATE_SAME_ACCESS);

    const int newCurPlayers = std::clamp(2 + curOccupied, 2, effMax);
    outWelcome->accepted = 1u;
    outWelcome->assignedPlayerSlot = static_cast<uint8_t>(slot.playerSlot);
    outWelcome->assignedStateOwner = (TwoStates_GetMode() == COOP_MODE_TWO_STATES) ? 2u : 1u;
    outWelcome->assignedColorIdx = slot.colorIdx;
    outWelcome->curPlayers = static_cast<uint8_t>(newCurPlayers);
    outWelcome->maxPlayers = static_cast<uint8_t>(effMax);
    outWelcome->joinPhase = (st == SESSION_HOST_IN_GAME) ? SESSION_JOIN_HOTJOIN : SESSION_JOIN_LOBBY;
    outWelcome->dlcMaskLocked = ModSync_IsSessionDlcMaskLocked() ? 1u : 0u;
    outWelcome->effectiveCommonDlcMask = ModSync_GetActiveCommonDlcMask();
    outWelcome->hotJoinTick = 0ULL;
    LeaveCriticalSection(&g_peersLock);

    outWelcome->twoStatesMode = TwoStates_GetMode();
    outWelcome->assignedStateOwner = (outWelcome->twoStatesMode == COOP_MODE_TWO_STATES) ? 2u : 1u;
    outWelcome->expandBorders = TwoStates_GetExpandBorders() ? 1 : 0;
    outWelcome->borderHalfWidth = TwoStates_GetBorderHalfWidth();
    outWelcome->borderOrientation = TwoStates_GetBorderOrientation();
    TwoStates_PrepareHostSave(g_resyncing || inGamePhase, outWelcome->stateRub, outWelcome->stateUsd);

    if (outPeerIdx) *outPeerIdx = assignedIdx;
    return true;
}

static bool HostExchangePeerDlcsModsAndManifest(int peerIdx, SOCKET sock, bool inGamePhase)
{
    volatile bool* cancelFlag = &g_peers[peerIdx].cancelPeer;
    const int playerSlot = peerIdx + 2;

    SessionDlcs myDlcs = {};
    SessionDlcs theirDlcs = {};
    MakeDlcs(&myDlcs);
    if (!NetworkSendExact(sock, &myDlcs, sizeof(myDlcs)) ||
        !NetworkRecvExact(sock, &theirDlcs, sizeof(theirDlcs), cancelFlag) ||
        memcmp(theirDlcs.magic, "RPMPDLC", 8) != 0) {
        return false;
    }

    char peerList[sizeof(theirDlcs.list) + 1] = {};
    memcpy(peerList, theirDlcs.list, sizeof(theirDlcs.list));
    const uint32_t peerDlcMask = SaveSync_GetDlcMask(peerList);

    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    g_peers[peerIdx].dlcMask = peerDlcMask;
    LeaveCriticalSection(&g_peersLock);

    char dlcWhy[512] = {};
    if (ModSync_IsSessionDlcMaskLocked()) {
        const uint32_t lockedMask = ModSync_GetLockedCommonDlcMask();
        if (!VerifyHotJoinLockedDlcs(peerDlcMask, lockedMask, dlcWhy, sizeof(dlcWhy))) {
            SaveStatus("[HOST] hot-join player #%d refused: %s", playerSlot, dlcWhy);
            SendMsg(sock, MSG_ABORT, 0, -1, dlcWhy);
            return false;
        }
        InterlockedExchange(&g_sessionDlcsValid, 1);
    } else {
        if (!DlcsMatch(myDlcs, theirDlcs, true, dlcWhy, sizeof(dlcWhy))) {
            SetSessionError(Tr("Вход отклонён: %s", "join refused: %s"), dlcWhy);
            SaveStatus("[HOST] join refused (slot #%d): %s", playerSlot, dlcWhy);
            return false;
        }
        const uint32_t reqSaveMask = ModSync_GetRequiredSaveDlcMask();
        if (!VerifyHotJoinLockedDlcs(peerDlcMask, reqSaveMask, dlcWhy, sizeof(dlcWhy))) {
            SetSessionError(Tr("Вход отклонён: %s", "join refused: %s"), dlcWhy);
            SaveStatus("[HOST] join refused (slot #%d): %s", playerSlot, dlcWhy);
            SendMsg(sock, MSG_ABORT, 0, -1, dlcWhy);
            return false;
        }
        ModSync_SetPeerDlcMask(playerSlot, peerDlcMask, true);
    }

    SetPeerStatusText(peerIdx, Tr("Синхронизация модов Steam Workshop...", "Checking Steam Workshop mods..."));
    if (!SendMsg(sock, MSG_MOD_SYNC, 1, 0, Tr("проверка модов", "checking mods"))) {
        return false;
    }

    char modWhy[256] = {};
    ModSyncHostResult modRes = MOD_SYNC_HOST_ERROR;
    const uint32_t hsCommonMask = ModSync_GetActiveCommonDlcMask();
    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    g_peers[peerIdx].handshakeCommonDlcMask = hsCommonMask;
    LeaveCriticalSection(&g_peersLock);
    if (ModSync_HasHostManifestSnapshot()) {
        modRes = ModSync_WriteHostManifestToSocket(
            sock, modWhy, sizeof(modWhy), hsCommonMask, true);
    } else if (!inGamePhase) {
        char activeDir[MAX_PATH] = {};
        ResolveCurrentActiveSaveDir(activeDir, sizeof(activeDir));
        modRes = ModSync_HostHandshake(sock, activeDir, modWhy, sizeof(modWhy));
    } else {
        strncpy_s(modWhy, sizeof(modWhy), "host mod manifest snapshot not ready", _TRUNCATE);
    }

    if (modRes == MOD_SYNC_HOST_CLIENT_MISSING) {
        char missingToast[256] = {};
        _snprintf_s(missingToast, sizeof(missingToast), _TRUNCATE,
                    Tr("Игрок #%d скачивает %s недостающих модов из Steam Workshop...",
                       "Player #%d is downloading %s missing mods from Steam Workshop..."),
                    playerSlot, modWhy[0] ? modWhy : "N");
        SaveStatus("[HOST] %s", missingToast);
        TwoStates_AddToast(missingToast, 5);
        return false;
    }
    if (modRes != MOD_SYNC_HOST_OK) {
        SaveStatus("[HOST] mod sync failed for player #%d: %s", playerSlot, modWhy);
        return false;
    }

    SetPeerStatusText(peerIdx, Tr("Получение дельта-манифеста...", "Receiving save delta manifest..."));
    SaveDeltaManifest manifest = {};
    if (!HostRecvDeltaManifest(sock, &manifest, false, cancelFlag)) {
        return false;
    }

    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    g_peers[peerIdx].deltaManifest = std::move(manifest);
    LeaveCriticalSection(&g_peersLock);
    return true;
}

static DWORD WINAPI IncomingConnectionWorker(LPVOID rawParam)
{
    IncomingWorkerParam param = *static_cast<IncomingWorkerParam*>(rawParam);
    delete static_cast<IncomingWorkerParam*>(rawParam);

    struct AcceptCountGuard {
        ~AcceptCountGuard() { g_pendingAcceptWorkers.fetch_sub(1, std::memory_order_acq_rel); }
    } countGuard;

    const SOCKET sock = param.sock;
    SessionHelloV74 hello = {};
    if (!NetworkRecvExact(sock, &hello, sizeof(hello), &g_disconnectRequested)) {
        NetworkCloseSocket(sock);
        return 0;
    }
    hello.playerName[sizeof(hello.playerName) - 1] = '\0';

    char headerWhy[256] = {};
    if (!HelloHeaderMatches(hello.magic, hello.protocol, hello.version, hello.dllCrc,
                            headerWhy, sizeof(headerWhy))) {
        SessionWelcomeV74 rej = {};
        MakeWelcomeV74(&rej, false);
        rej.accepted = 0u;
        strncpy_s(rej.rejectReason, sizeof(rej.rejectReason), headerWhy, _TRUNCATE);
        NetworkSendExact(sock, &rej, sizeof(rej));
        NetworkCloseSocket(sock);
        SetSessionError(Tr("Вход отклонён: %s", "join refused: %s"), headerWhy);
        SaveStatus("[HOST] join refused: %s", headerWhy);
        return 0;
    }

    SessionWelcomeV74 welcome = {};
    int peerIdx = -1;
    bool isBarrierVeteran = false;
    if (!AssignHostPeerSlotForIncomingHello(sock, hello, param.inGamePhase,
                                            &welcome, &peerIdx, &isBarrierVeteran)) {
        NetworkSendExact(sock, &welcome, sizeof(welcome));
        NetworkCloseSocket(sock);
        return 0;
    }

    if (!NetworkSendExact(sock, &welcome, sizeof(welcome))) {
        AbortPeerPrecheckAndReleaseSlot(peerIdx, sock, nullptr);
        return 0;
    }

    if (isBarrierVeteran) {
        SaveDeltaManifest vetManifest = {};
        if (!HostRecvDeltaManifest(sock, &vetManifest, false, &g_peers[peerIdx].cancelPeer)) {
            AbortPeerPrecheckAndReleaseSlot(peerIdx, sock, nullptr);
            return 0;
        }
        HANDLE selfHandle = nullptr;
        bool abortedMidBarrier = false;
        EnsurePeersLock();
        EnterCriticalSection(&g_peersLock);
        if (g_peers[peerIdx].cancelPeer || g_disconnectRequested ||
            g_peers[peerIdx].controlSock != sock) {
            abortedMidBarrier = true;
        } else {
            g_peers[peerIdx].deltaManifest = std::move(vetManifest);
            g_peers[peerIdx].lastHeartbeatMs = GetTickCount64();
            strncpy_s(g_peers[peerIdx].statusText, sizeof(g_peers[peerIdx].statusText),
                      Tr("Готов к синхронизации", "Ready for barrier sync"), _TRUNCATE);
            g_peers[peerIdx].phase.store(PEER_JOIN_LOBBY_READY, std::memory_order_release);
            selfHandle = g_peers[peerIdx].workerThread;
            g_peers[peerIdx].workerThread = nullptr;
        }
        LeaveCriticalSection(&g_peersLock);
        if (abortedMidBarrier) {
            AbortPeerPrecheckAndReleaseSlot(peerIdx, sock, nullptr);
            return 0;
        }
        if (selfHandle) CloseHandle(selfHandle);
        return 0;
    }

    HostRefreshPresenceAndLanDiscovery(param.listenPort);
    if (!HostExchangePeerDlcsModsAndManifest(peerIdx, sock, welcome.joinPhase == SESSION_JOIN_HOTJOIN)) {
        AbortPeerPrecheckAndReleaseSlot(peerIdx, sock, nullptr);
        return 0;
    }

    HANDLE selfHandle = nullptr;
    char readyPeerName[48] = "";
    char readyPeerAddr[64] = "";
    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    if (g_peers[peerIdx].cancelPeer || g_disconnectRequested) {
        LeaveCriticalSection(&g_peersLock);
        AbortPeerPrecheckAndReleaseSlot(peerIdx, sock, nullptr);
        return 0;
    }
    strncpy_s(readyPeerName, sizeof(readyPeerName), g_peers[peerIdx].playerName, _TRUNCATE);
    strncpy_s(readyPeerAddr, sizeof(readyPeerAddr), g_peers[peerIdx].peerAddr, _TRUNCATE);
    g_peers[peerIdx].lastHeartbeatMs = GetTickCount64();
    strncpy_s(g_peers[peerIdx].statusText, sizeof(g_peers[peerIdx].statusText),
              Tr("Готов", "Ready"), _TRUNCATE);
    g_peers[peerIdx].phase.store(PEER_JOIN_LOBBY_READY, std::memory_order_release);
    selfHandle = g_peers[peerIdx].workerThread;
    g_peers[peerIdx].workerThread = nullptr;
    LeaveCriticalSection(&g_peersLock);
    if (selfHandle) CloseHandle(selfHandle);

    if (welcome.joinPhase == SESSION_JOIN_HOTJOIN) {
        ULONGLONG expectedZero = 0ULL;
        const ULONGLONG nowMs = GetTickCount64();
        (void)g_firstHotJoinReadyMs.compare_exchange_strong(
            expectedZero, nowMs != 0ULL ? nowMs : 1ULL, std::memory_order_acq_rel);
        SaveStatus("[HOST] hot-join preflight complete for #%d %s (%s) - queuing fast T_join barrier",
                   peerIdx + 2, readyPeerName, readyPeerAddr);
    } else {
        SaveStatus("[HOST] player #%d %s (%s) is ready in waiting lobby",
                   peerIdx + 2, readyPeerName, readyPeerAddr);
    }
    HostRefreshPresenceAndLanDiscovery(param.listenPort);
    return 0;
}

static void SpawnIncomingConnectionWorker(SOCKET sock, bool inGamePhase, uint16_t listenPort)
{
    if (sock == INVALID_SOCKET) return;
    IncomingWorkerParam* param = new IncomingWorkerParam{ sock, inGamePhase, listenPort };
    g_pendingAcceptWorkers.fetch_add(1, std::memory_order_acq_rel);
    HANDLE h = CreateThread(nullptr, 0, IncomingConnectionWorker, param, 0, nullptr);
    if (!h) {
        g_pendingAcceptWorkers.fetch_sub(1, std::memory_order_acq_rel);
        delete param;
        NetworkCloseSocket(sock);
        return;
    }
    CloseHandle(h);
}

static void PollAndMaintainLobbyReadyPeers(bool inGameHotJoinQueue, uint16_t listenPort)
{
    const ULONGLONG now = GetTickCount64();
    int droppedSlots[LOCKSTEP_MAX_PEERS] = {};
    SOCKET droppedSocks[LOCKSTEP_MAX_PEERS] = {};
    int droppedCount = 0;

    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        HostPeerSlot& s = g_peers[i];
        if (s.phase.load(std::memory_order_acquire) != PEER_JOIN_LOBBY_READY) continue;
        if (s.workerThread != nullptr || s.controlSock == INVALID_SOCKET) continue;

        bool dead = NetworkPeerGone(s.controlSock);
        if (!dead && (now - s.lastHeartbeatMs) >= static_cast<ULONGLONG>(LOBBY_HEARTBEAT_INTERVAL_MS)) {
            s.lastHeartbeatMs = now;
            const char* hbText = inGameHotJoinQueue
                ? Tr("ожидание точки синхронизации...", "awaiting sync barrier...")
                : Tr("ожидание старта игры в лобби...", "waiting in lobby for host to start...");
            if (!SendMsg(s.controlSock, MSG_STEP, 2, -1, hbText)) {
                dead = true;
            }
        }
        if (dead) {
            droppedSlots[droppedCount] = i + 2;
            droppedSocks[droppedCount] = s.controlSock;
            s.controlSock = INVALID_SOCKET;
            ++droppedCount;
            ResetHostPeerSlotLocked(i, true);
        }
    }
    LeaveCriticalSection(&g_peersLock);

    for (int k = 0; k < droppedCount; ++k) {
        NetworkCloseSocket(droppedSocks[k]);
        if (!ModSync_IsSessionDlcMaskLocked()) {
            ModSync_SetPeerDlcMask(droppedSlots[k], 0u, false);
        }
        SaveStatus("[HOST] waiting player #%d disconnected before launch", droppedSlots[k]);
    }
    if (droppedCount > 0) {
        HostRefreshPresenceAndLanDiscovery(listenPort);
    }
}

static bool ShouldAutoStartWaitingLobby(bool isResyncRejoin)
{
    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    const int readyPeers = CountHostPeersInPhaseLocked(PEER_JOIN_LOBBY_READY);
    const int precheckingPeers = CountHostPeersInPhaseLocked(PEER_JOIN_PRECHECKING);
    LeaveCriticalSection(&g_peersLock);

    if (readyPeers <= 0) return false;
    if (g_lobbyStartRequested.load(std::memory_order_acquire)) return true;
    if (isResyncRejoin) return true;

    const int effMax = TwoStates_GetEffectiveMaxPlayers();
    if (effMax <= 2 || (1 + readyPeers) >= effMax) {
        return true;
    }
    const int expectedAuto = SaveSync_GetExpectedAutoClients();
    if (expectedAuto > 0 && readyPeers >= expectedAuto && precheckingPeers == 0) {
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Ref-Counted HostStagingBatch, Bounded Parallel Streamers & Pipelined Step 7
// ---------------------------------------------------------------------------

static void CleanupHostStaging(const char* madeZip, const char* madeSaveDir,
                               const char* origSaveField, const char* origSaveDat,
                               bool keepModSidecars)
{
    if (madeZip && madeZip[0]) DeleteFileA(madeZip);
    if (madeSaveDir && madeSaveDir[0]) {
        KeepOnlyNewestHostSave(madeSaveDir);
        if (keepModSidecars) {
            const bool includeModContext = (GetModuleHandleA("frontline.dll") != nullptr);
            const size_t kept = SaveSync_PruneStagingKeepModSidecars(madeSaveDir, includeModContext);
            if (kept > 0u) {
                Logf("republicmp  [SAVE_SYNC] host_staging_sidecars_kept dir=[%s] files=%zu context=%d",
                     madeSaveDir, kept, includeModContext ? 1 : 0);
            }
        } else {
            std::error_code rmEc;
            std::filesystem::remove_all(madeSaveDir, rmEc);
        }
    }
    if ((origSaveField && origSaveField[0]) || (origSaveDat && origSaveDat[0])) {
        SafeRestoreHostWorldSaveNames(origSaveField, origSaveDat);
    }
}

struct BatchReadyPeerUpgrade {
    bool ready = false;
    int peerIdx = -1;
    int playerSlot = 0;
    SOCKET sock = INVALID_SOCKET;
    uint8_t colorIdx = 1u;
    bool wasReconnectOrVeteran = false;
    char peerName[48] = "";
    char peerAddr[64] = "";
};

struct HostStagingBatch {
    std::atomic<int> refs{1};
    std::atomic<int> activeSenders{0};
    std::atomic<int> upgradedCount{0};
    std::atomic<bool> keepModSidecars{false};
    std::atomic<bool> requestedLegacyFallback{false};
    CRITICAL_SECTION barrierLock = {};
    CONDITION_VARIABLE barrierCv = {};
    bool barrierSyncInitialized = false;
    int spawnedCount = 0;
    int barrierSettledCount = 0;
    bool hostLoadDone = false;
    bool hostLoadFailed = false;
    DWORD barrierHeartbeatIntervalMs = SAVE_SYNC_LOAD_HEARTBEAT_INTERVAL_MS;
    DWORD barrierWaitTimeoutMs = LOCKSTEP_CONNECT_TIMEOUT_MS;
    BatchReadyPeerUpgrade readyUpgrades[LOCKSTEP_MAX_PEERS] = {};
    HANDLE sendSemaphore = nullptr;
    uint64_t joinTick = 0;
    uint32_t lockedDlcMask = 0;
    bool isHotJoinBarrier = false;
    bool isResync = false;
    bool singlePeerFallbackAllowed = false;
    char tag[16] = "";
    char liveSaveName[64] = "";
    char saveDir[MAX_PATH] = "";
    char sharedColdZip[MAX_PATH] = "";
    char peerZips[LOCKSTEP_MAX_PEERS][MAX_PATH] = {};
    char origSaveField[128] = "";
    char origSaveDat[128] = "";
    char activeSaveName[128] = "";

    HostStagingBatch()
    {
        InitializeCriticalSection(&barrierLock);
        InitializeConditionVariable(&barrierCv);
        barrierSyncInitialized = true;
    }

    ~HostStagingBatch()
    {
        for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
            if (readyUpgrades[i].sock != INVALID_SOCKET) {
                NetworkCloseSocket(readyUpgrades[i].sock);
                readyUpgrades[i].sock = INVALID_SOCKET;
            }
        }
        if (barrierSyncInitialized) {
            DeleteCriticalSection(&barrierLock);
            barrierSyncInitialized = false;
        }
    }
};

static void ReleaseHostStagingBatch(HostStagingBatch* batch)
{
    if (!batch) return;
    if (batch->refs.fetch_sub(1, std::memory_order_acq_rel) != 1) {
        return;
    }
    if (batch->sendSemaphore) {
        CloseHandle(batch->sendSemaphore);
        batch->sendSemaphore = nullptr;
    }
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        if (batch->peerZips[i][0]) {
            DeleteFileA(batch->peerZips[i]);
        }
    }
    CleanupHostStaging(batch->sharedColdZip, batch->saveDir, "", "",
                       batch->keepModSidecars.load(std::memory_order_acquire));
    delete batch;
}

struct BatchWorkerBarrierGuard {
    HostStagingBatch* batch = nullptr;
    bool settled = false;

    explicit BatchWorkerBarrierGuard(HostStagingBatch* b) : batch(b) {}

    void SettleOnce()
    {
        if (settled || !batch) return;
        settled = true;
        EnterCriticalSection(&batch->barrierLock);
        ++batch->barrierSettledCount;
        LeaveCriticalSection(&batch->barrierLock);
        WakeAllConditionVariable(&batch->barrierCv);
    }

    ~BatchWorkerBarrierGuard()
    {
        SettleOnce();
    }
};

static void MarkBatchHostLoadComplete(HostStagingBatch* batch, bool hostLoadOk)
{
    if (!batch) return;
    EnterCriticalSection(&batch->barrierLock);
    batch->hostLoadDone = true;
    batch->hostLoadFailed = !hostLoadOk;
    LeaveCriticalSection(&batch->barrierLock);
    WakeAllConditionVariable(&batch->barrierCv);
}

static bool HostWaitBatchStep7Barrier(HostStagingBatch* batch, int peerIdx, int playerSlot,
                                      SOCKET controlSock, volatile bool* cancelFlag,
                                      uint32_t* outHeartbeatsSent = nullptr)
{
    if (outHeartbeatsSent) *outHeartbeatsSent = 0u;
    if (!batch || controlSock == INVALID_SOCKET) return false;
    if (peerIdx >= 0 && peerIdx < LOCKSTEP_MAX_PEERS) {
        SetPeerStatusText(peerIdx, Tr("Ожидание остальных игроков...", "Waiting for other players..."));
    }

    const ULONGLONG waitStart = GetTickCount64();
    ULONGLONG lastHeartbeatTick = waitStart;
    const DWORD hbIntervalMs = (batch->barrierHeartbeatIntervalMs > 0u)
        ? batch->barrierHeartbeatIntervalMs
        : SAVE_SYNC_LOAD_HEARTBEAT_INTERVAL_MS;

    for (;;) {
        if (g_disconnectRequested || (cancelFlag && *cancelFlag)) {
            return false;
        }
        EnterCriticalSection(&batch->barrierLock);
        const bool hostFailed = batch->hostLoadFailed;
        const bool allReady = (batch->hostLoadDone || batch->hostLoadFailed) &&
                              (batch->barrierSettledCount >= batch->spawnedCount);
        if (!hostFailed && !allReady) {
            const ULONGLONG nowLocked = GetTickCount64();
            const ULONGLONG sinceHb = (nowLocked >= lastHeartbeatTick) ? (nowLocked - lastHeartbeatTick) : 0ULL;
            const DWORD untilHbMs = (sinceHb < static_cast<ULONGLONG>(hbIntervalMs))
                ? static_cast<DWORD>(static_cast<ULONGLONG>(hbIntervalMs) - sinceHb)
                : 1u;
            const DWORD sleepMs = std::min<DWORD>(100u, std::max<DWORD>(1u, untilHbMs));
            SleepConditionVariableCS(&batch->barrierCv, &batch->barrierLock, sleepMs);
        }
        const bool postFailed = batch->hostLoadFailed;
        const bool postReady = (batch->hostLoadDone || batch->hostLoadFailed) &&
                               (batch->barrierSettledCount >= batch->spawnedCount);
        LeaveCriticalSection(&batch->barrierLock);

        if (postFailed) {
            return false;
        }
        if (postReady) {
            return !g_disconnectRequested && !(cancelFlag && *cancelFlag);
        }
        if (g_disconnectRequested || (cancelFlag && *cancelFlag) || NetworkPeerGone(controlSock)) {
            return false;
        }

        const ULONGLONG now = GetTickCount64();
        if (batch->barrierWaitTimeoutMs > 0u &&
            (now - waitStart) >= static_cast<ULONGLONG>(batch->barrierWaitTimeoutMs)) {
            Logf("republicmp  [SAVE_SYNC] step7_batch_barrier role=HOST ok=0 reason=barrier_timeout slot=%d",
                 playerSlot);
            return false;
        }
        if ((now - lastHeartbeatTick) >= static_cast<ULONGLONG>(hbIntervalMs)) {
            const unsigned long long waitedSec =
                static_cast<unsigned long long>((now >= waitStart) ? ((now - waitStart) / 1000ULL) : 0ULL);
            char hbText[96] = {};
            _snprintf_s(hbText, sizeof(hbText), _TRUNCATE,
                        (Lang_Get() == MP_LANG_RU)
                            ? "ожидание остальных игроков (%llu с)"
                            : "waiting for all players to load (%llus)",
                        waitedSec);
            if (!SendMsg(controlSock, MSG_STEP, 7, -1, hbText)) {
                return false;
            }
            lastHeartbeatTick = now;
            if (outHeartbeatsSent) {
                ++(*outHeartbeatsSent);
            }
        }
    }
}

static bool HostRunBatchPeerStep7BarrierUpgrade(HostStagingBatch* batch,
                                                BatchWorkerBarrierGuard* barrierGuard,
                                                int peerIdx, int playerSlot,
                                                SOCKET controlSock,
                                                DWORD readyTimeoutMs, DWORD ackTimeoutMs,
                                                bool setSessionErrors,
                                                bool* outPeerRequestedFallback,
                                                volatile bool* cancelFlag,
                                                uint32_t* outHeartbeatsSent = nullptr)
{
    if (!batch || !barrierGuard) return false;
    if (!HostAwaitPeerStep7Ready(controlSock, readyTimeoutMs, setSessionErrors,
                                 outPeerRequestedFallback, playerSlot, cancelFlag)) {
        barrierGuard->SettleOnce();
        return false;
    }
    barrierGuard->SettleOnce();
    if (!HostWaitBatchStep7Barrier(batch, peerIdx, playerSlot, controlSock, cancelFlag, outHeartbeatsSent)) {
        return false;
    }
    return HostCompletePeerStep7Upgrade(controlSock, ackTimeoutMs, setSessionErrors, playerSlot, cancelFlag);
}

static void WaitHostDeferredModSidecars(const char* saveDir, const char* activeSaveName, bool rejoin)
{
    if (GetModuleHandleA("frontline.dll") == nullptr) return;
    bool activeHasSrwar = false;
    if (activeSaveName && activeSaveName[0]) {
        char activeDir[MAX_PATH] = {};
        if (GetGameSaveDir(activeDir, sizeof(activeDir), activeSaveName)) {
            activeHasSrwar = ProbeNonEmptyRegularFile(std::filesystem::path(activeDir) / "srwar.ini", nullptr, nullptr);
        }
    }
    const bool expectSrwar = (rejoin || g_hadPartnerInSession || activeHasSrwar);
    const DWORD maxWaitMs = expectSrwar ? 4000u : 500u;
    const ULONGLONG waitStart = GetTickCount64();
    const bool ready = SaveSync_WaitForDeferredModSidecarForTest(
        saveDir, "srwar.ini", maxWaitMs, 50u, &g_disconnectRequested);
    Logf("republicmp  [SAVE_SYNC] host_mod_sidecar_wait file=srwar.ini ready=%d waitedMs=%llu expect=%d maxWaitMs=%lu rejoin=%d",
         ready ? 1 : 0,
         static_cast<unsigned long long>(GetTickCount64() - waitStart),
         expectSrwar ? 1 : 0,
         static_cast<unsigned long>(maxWaitMs),
         rejoin ? 1 : 0);
}

static BOOL CALLBACK DetectMainThreadWindowCb(HWND hwnd, LPARAM lParam)
{
    if (!hwnd || GetParent(hwnd) != nullptr || GetWindow(hwnd, GW_OWNER) != nullptr) {
        return TRUE;
    }
    char clsName[64] = {};
    if (GetClassNameA(hwnd, clsName, sizeof(clsName)) <= 0) {
        return TRUE;
    }
    if (_stricmp(clsName, "IME") == 0 ||
        _stricmp(clsName, "MSCTFIME UI") == 0 ||
        _stricmp(clsName, "republicmp_dummy_wnd") == 0) {
        return TRUE;
    }
    *reinterpret_cast<BOOL*>(lParam) = TRUE;
    return FALSE;
}

static bool IsCurrentThreadMainSimThread()
{
    const DWORD curTid = GetCurrentThreadId();
    if (curTid == 0 || curTid == g_renderPresentThreadId.load(std::memory_order_acquire)) {
        return false;
    }
    bool isSessionWorker = false;
    TsmEnsureCriticalSection(&g_sessionThreadLockOnce, &g_sessionThreadLock);
    EnterCriticalSection(&g_sessionThreadLock);
    if (g_sessionThread && GetThreadId(g_sessionThread) == curTid) {
        isSessionWorker = true;
    }
    LeaveCriticalSection(&g_sessionThreadLock);
    if (isSessionWorker) {
        return false;
    }

    const DWORD knownSimTid = g_mainSimThreadId.load(std::memory_order_acquire);
    if (knownSimTid != 0) {
        return curTid == knownSimTid;
    }
    BOOL foundMainWnd = FALSE;
    EnumThreadWindows(curTid, &DetectMainThreadWindowCb, reinterpret_cast<LPARAM>(&foundMainWnd));
    if (foundMainWnd) {
        g_mainSimThreadId.store(curTid, std::memory_order_release);
        return true;
    }
    return false;
}

using MockCitizenDeleteFn = void (*)(void* world, void* cit);
using EngineDeleteCitizenFn = void (__fastcall*)(void* world, void* cit,
                                                 uint8_t countEscaped, uint8_t countDead,
                                                 int32_t touristExitMode, uintptr_t a6);

static constexpr float kLoadWorldTouristMaxStayTimer = 60.0f;
static constexpr ptrdiff_t kMaxWorldCitizensForScrub = 500000;

static bool CanInvokeEngineDeleteCitizen(const unsigned char* exeBase)
{
    if (!exeBase || exeBase != g_exeBase || !IsCanonicalAlignedPtrX64(exeBase, 1u)) {
        return false;
    }
    static const uint8_t kDeleteCitPrologue[18] = {
        0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x18, 0x55, 0x56,
        0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57
    };
    static const uint8_t kDeleteCitPostHookBody[15] = {
        0x48, 0x81, 0xEC, 0xF0, 0x00, 0x00, 0x00,
        0x0F, 0x29, 0x70, 0xB8, 0x0F, 0x29, 0x78, 0xA8
    };
    static const uint8_t kInlineHookJmpRip[6] = { 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00 };

    if (!SafeOriginalBytesMatch(g_exeBase + (RVA_CITIZEN_REMOVE + 18u),
                                kDeleteCitPostHookBody, sizeof(kDeleteCitPostHookBody))) {
        return false;
    }
    const uint8_t* fnAddr = exeBase + RVA_CITIZEN_REMOVE;
    return SafeOriginalBytesMatch(fnAddr, kDeleteCitPrologue, sizeof(kDeleteCitPrologue)) ||
           SafeBytesMatch(fnAddr, kInlineHookJmpRip, sizeof(kInlineHookJmpRip));
}

static bool ReadWorldCitizensCountSeh(const unsigned char* world, ptrdiff_t* outCount)
{
    if (!outCount) return false;
    *outCount = 0;
    if (!IsCanonicalAlignedPtrX64(world, 1u)) return false;
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        unsigned char* const* b = *reinterpret_cast<unsigned char* const* const*>(world + WORLD_CITIZENS_OFFSET);
        unsigned char* const* e = *reinterpret_cast<unsigned char* const* const*>(world + WORLD_CITIZENS_OFFSET + sizeof(void*));
        if (!b && !e) {
            *outCount = 0;
            ok = true;
        } else if (IsCanonicalAlignedPtrX64(b) && IsCanonicalAlignedPtrX64(e) && e >= b) {
            const uintptr_t byteSpan = reinterpret_cast<uintptr_t>(e) - reinterpret_cast<uintptr_t>(b);
            if ((byteSpan % sizeof(void*)) == 0 && (e - b) <= kMaxWorldCitizensForScrub) {
                *outCount = (e - b);
                ok = true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static void InspectCitizenAtIndexForLoadWorldScrubSeh(const unsigned char* world, ptrdiff_t idx,
                                                      unsigned char** outCit, bool* outShouldErase,
                                                      bool* outVecValid)
{
    *outCit = nullptr;
    *outShouldErase = false;
    *outVecValid = false;
    DiagLog_BeginSafeSeh();
    __try {
        unsigned char* const* b = *reinterpret_cast<unsigned char* const* const*>(world + WORLD_CITIZENS_OFFSET);
        unsigned char* const* e = *reinterpret_cast<unsigned char* const* const*>(world + WORLD_CITIZENS_OFFSET + sizeof(void*));
        if (IsCanonicalAlignedPtrX64(b) && IsCanonicalAlignedPtrX64(e) && e > b) {
            const uintptr_t byteSpan = reinterpret_cast<uintptr_t>(e) - reinterpret_cast<uintptr_t>(b);
            const ptrdiff_t curCount = e - b;
            if ((byteSpan % sizeof(void*)) == 0 && curCount <= kMaxWorldCitizensForScrub) {
                *outVecValid = true;
                if (idx >= 0 && idx < curCount) {
                    unsigned char* cit = b[idx];
                    if (IsCanonicalAlignedPtrX64(cit)) {
                        const void* home = *reinterpret_cast<const void* const*>(cit + CIT_HOME_BUILDING_OFFSET);
                        if (home == nullptr) {
                            const int32_t touristFlag = *reinterpret_cast<const int32_t*>(cit + CIT_INFANT_FLAG_OFFSET);
                            bool erase = false;
                            if (touristFlag != 0) {
                                const float stayTimer = *reinterpret_cast<const float*>(cit + CIT_SHIFT_PROGRESS_OFFSET);
                                erase = (stayTimer > kLoadWorldTouristMaxStayTimer);
                            } else {
                                const int32_t foreignNation = *reinterpret_cast<const int32_t*>(cit + CIT_FOREIGN_NATION_OFFSET);
                                erase = (foreignNation == 0);
                            }
                            if (erase) {
                                *outCit = cit;
                                *outShouldErase = true;
                            }
                        }
                    }
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outCit = nullptr;
        *outShouldErase = false;
    }
    DiagLog_EndSafeSeh();
}

static bool InvokeCitizenDeleteForScrubSeh(void* world, void* cit,
                                           MockCitizenDeleteFn mockDeleteFn,
                                           EngineDeleteCitizenFn engineDeleteFn)
{
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        if (mockDeleteFn) {
            mockDeleteFn(world, cit);
            ok = true;
        } else if (engineDeleteFn) {
            engineDeleteFn(world, cit, 0u, 0u, 0, 0u);
            ok = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static size_t SaveSync_ScrubLoadWorldErasedCitizens(unsigned char* exeBase, MockCitizenDeleteFn mockDeleteFn)
{
    if (!IsCanonicalAlignedPtrX64(exeBase, 1u)) return 0;
    EngineDeleteCitizenFn engineDeleteFn = nullptr;
    if (!mockDeleteFn) {
        if (!CanInvokeEngineDeleteCitizen(exeBase)) return 0;
        engineDeleteFn = reinterpret_cast<EngineDeleteCitizenFn>(exeBase + RVA_CITIZEN_REMOVE);
    }

    unsigned char* world = exeBase + WORLD_RVA;
    ptrdiff_t initCount = 0;
    if (!ReadWorldCitizensCountSeh(world, &initCount) || initCount <= 0) {
        return 0;
    }

    Determinism_PrivateScope privateRng;
    size_t erasedCount = 0;
    for (ptrdiff_t idx = initCount - 1; idx >= 0; --idx) {
        unsigned char* cit = nullptr;
        bool shouldErase = false;
        bool vecValid = false;
        InspectCitizenAtIndexForLoadWorldScrubSeh(world, idx, &cit, &shouldErase, &vecValid);
        if (!vecValid) break;
        if (!shouldErase || !cit) continue;
        if (InvokeCitizenDeleteForScrubSeh(world, cit, mockDeleteFn, engineDeleteFn)) {
            ++erasedCount;
        }
    }
    return erasedCount;
}

void SaveSync_ScrubLoadWorldErasedCitizensForTest(unsigned char* exeBase,
                                                  void (*mockDeleteFn)(void* world, void* cit))
{
    (void)SaveSync_ScrubLoadWorldErasedCitizens(exeBase, mockDeleteFn);
}

static void TryDrainPendingPreSaveCitizenScrubOnMainThread()
{
    if (!g_preSaveCitizenScrubPending.load(std::memory_order_acquire)) return;
    if (!IsCurrentThreadMainSimThread()) return;
    if (!g_preSaveCitizenScrubPending.exchange(false, std::memory_order_acq_rel)) return;

    const size_t erased = SaveSync_ScrubLoadWorldErasedCitizens(g_exeBase, nullptr);
    if (erased > 0u) {
        Logf("republicmp  [SAVE_SYNC] pre_save_citizen_scrub erased=%zu", erased);
    }
    g_preSaveCitizenScrubDone.store(true, std::memory_order_release);
}

bool SaveSync_HasPendingPreSaveCitizenScrub()
{
    return g_preSaveCitizenScrubPending.load(std::memory_order_acquire);
}

void SaveSync_DrainPreSaveCitizenScrubOnMainThread()
{
    TryDrainPendingPreSaveCitizenScrubOnMainThread();
}

static void RunPreSaveCitizenScrubOnMainSimThread()
{
    if (!g_exeBase || !CanInvokeEngineDeleteCitizen(g_exeBase)) return;
    if (IsCurrentThreadMainSimThread()) {
        const size_t erased = SaveSync_ScrubLoadWorldErasedCitizens(g_exeBase, nullptr);
        if (erased > 0u) {
            Logf("republicmp  [SAVE_SYNC] pre_save_citizen_scrub erased=%zu", erased);
        }
        return;
    }

    g_preSaveCitizenScrubDone.store(false, std::memory_order_release);
    g_preSaveCitizenScrubPending.store(true, std::memory_order_release);
    const ULONGLONG waitStart = GetTickCount64();
    while (!g_preSaveCitizenScrubDone.load(std::memory_order_acquire)) {
        if (g_disconnectRequested || g_processShuttingDown.load() ||
            (GetTickCount64() - waitStart) >= 3000ULL) {
            (void)g_preSaveCitizenScrubPending.exchange(false, std::memory_order_acq_rel);
            break;
        }
        Sleep(5);
    }
}

static void BroadcastStepToBatchPeers(const std::vector<int>& peerIndices, int code, int step, int pct, const char* text)
{
    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    for (int peerIdx : peerIndices) {
        if (g_peers[peerIdx].controlSock != INVALID_SOCKET) {
            SendMsg(g_peers[peerIdx].controlSock, code, step, pct, text);
        }
    }
    LeaveCriticalSection(&g_peersLock);
}

static bool HostSaveImmutableBatchWorld(HostStagingBatch* batch, const std::vector<int>& peerIndices)
{
    if (!GetGameSaveDir(batch->saveDir, sizeof(batch->saveDir), batch->liveSaveName)) {
        SetSessionError(Tr("Не удалось сформировать путь сохранения", "couldn't build the save path"));
        BroadcastStepToBatchPeers(peerIndices, MSG_ABORT, 0, -1, "host couldn't save the world");
        return false;
    }
    HostStep(INVALID_SOCKET, 2, Tr("Сохранение мира для передачи", "Saving the world"));
    BroadcastStepToBatchPeers(peerIndices, MSG_STEP, 2, -1, Tr("сохранение мира", "saving the world"));

    std::error_code parentEc;
    std::filesystem::create_directories(std::filesystem::path(batch->saveDir).parent_path(), parentEc);
    if (!CreateDirectoryA(batch->saveDir, nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
        const DWORD err = GetLastError();
        Logf("republicmp  SESSION: CreateDirectoryA failed for [%s] (err=%lu)", batch->saveDir, static_cast<unsigned long>(err));
        SetSessionError(Tr("Не удалось создать папку сохранения (код %lu)", "couldn't create the save folder (error %lu)"), err);
        BroadcastStepToBatchPeers(peerIndices, MSG_ABORT, 0, -1, "host couldn't save the world");
        return false;
    }

    RunPreSaveCitizenScrubOnMainSimThread();
    TriggerSaveGame(batch->liveSaveName);
    if (!WaitForSaveToFinish(0, &g_disconnectRequested)) {
        BroadcastStepToBatchPeers(peerIndices, MSG_ABORT, 0, -1, "host stopped hosting");
        return false;
    }
    if (TwoStates_GetExpandBorders()) {
        TwoStates_PatchSaveScriptIni(batch->saveDir, 0.0f);
    }
    (void)CoopPluginSync_SaveToDir(batch->saveDir);
    WaitHostDeferredModSidecars(batch->saveDir, batch->activeSaveName,
                                batch->isHotJoinBarrier || batch->isResync);
    return true;
}

static bool HostPackSharedColdZipIfNeeded(HostStagingBatch* batch, const std::vector<int>& peerIndices)
{
    bool anyCold = false;
    SOCKET firstColdSock = INVALID_SOCKET;
    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    for (int peerIdx : peerIndices) {
        if (g_peers[peerIdx].deltaManifest.files.empty()) {
            anyCold = true;
            g_peers[peerIdx].phase.store(PEER_JOIN_PACKING, std::memory_order_release);
            if (firstColdSock == INVALID_SOCKET) {
                firstColdSock = g_peers[peerIdx].controlSock;
            }
        }
    }
    LeaveCriticalSection(&g_peersLock);
    if (!anyCold) return true;

    char coldBasePath[MAX_PATH] = {};
    char coldStem[64] = {};
    _snprintf_s(coldStem, sizeof(coldStem), _TRUNCATE, "mp_syncsave_cold_%s", batch->tag);
    if (!GetGameSaveDir(coldBasePath, sizeof(coldBasePath), coldStem)) {
        SetSessionError(Tr("Ошибка формирования пути архива", "couldn't build cold archive path"));
        return false;
    }
    _snprintf_s(batch->sharedColdZip, sizeof(batch->sharedColdZip), _TRUNCATE, "%s.republicmp.zip", coldBasePath);

    HostStep(INVALID_SOCKET, 3, Tr("Упаковка общего сохранения...", "Packing shared save archive..."), 0);
    ProgressCtx packCtx = {};
    packCtx.relaySock = firstColdSock;
    packCtx.step = 3;
    packCtx.text = Tr("упаковка сохранения", "packing the save");
    packCtx.lastRelayed = -100;
    packCtx.updateSyncBlock = true;

    SaveDeltaStats coldStats = {};
    if (!SaveDelta_PackZip(batch->saveDir, nullptr, batch->sharedColdZip, &coldStats,
                           ZipProgressCb, &packCtx, &g_disconnectRequested)) {
        if (!g_disconnectRequested) {
            SetSessionError(Tr("Ошибка упаковки сохранения", "packing the save failed"));
        }
        BroadcastStepToBatchPeers(peerIndices, MSG_ABORT, 0, -1,
                                  g_disconnectRequested ? "host stopped hosting" : "host couldn't pack the save");
        return false;
    }
    HostLogDeltaPackStats(coldStats);
    return !g_disconnectRequested;
}

struct PeerBatchSendParam {
    HostStagingBatch* batch;
    int peerIdx;
};

static bool AcquireBatchSendPermit(HANDLE sem, volatile bool* peerCancel)
{
    while (!g_disconnectRequested && !(peerCancel && *peerCancel)) {
        const DWORD wr = WaitForSingleObject(sem, 100u);
        if (wr == WAIT_OBJECT_0) return true;
        if (wr != WAIT_TIMEOUT) return false;
    }
    return false;
}

static bool PackAndStreamWorldToPeer(HostStagingBatch* batch, int peerIdx, SOCKET sock,
                                     const SaveDeltaManifest& manifest, bool* outUsedDelta)
{
    if (outUsedDelta) *outUsedDelta = false;
    HostPeerSlot& slot = g_peers[peerIdx];
    const int playerSlot = peerIdx + 2;
    const bool isWarm = !manifest.files.empty();

    if (!AcquireBatchSendPermit(batch->sendSemaphore, &slot.cancelPeer)) {
        return false;
    }
    struct PermitReleaseGuard {
        HostStagingBatch* b;
        ~PermitReleaseGuard() {
            b->activeSenders.fetch_sub(1, std::memory_order_acq_rel);
            ReleaseSemaphore(b->sendSemaphore, 1, nullptr);
        }
    } permitGuard{ batch };

    const int curSenders = batch->activeSenders.fetch_add(1, std::memory_order_acq_rel) + 1;
    const char* zipToSend = batch->sharedColdZip;

    if (isWarm) {
        slot.phase.store(PEER_JOIN_PACKING, std::memory_order_release);
        slot.transferPercent.store(0, std::memory_order_release);
        SetPeerStatusText(peerIdx, Tr("Упаковка дельты...", "Packing delta..."));
        SendMsg(sock, MSG_STEP, 3, 0, Tr("упаковка сохранения", "packing the save"));

        char peerStem[64] = {};
        char peerBasePath[MAX_PATH] = {};
        _snprintf_s(peerStem, sizeof(peerStem), _TRUNCATE, "mp_syncsave_peer_%d_%s", playerSlot, batch->tag);
        if (!GetGameSaveDir(peerBasePath, sizeof(peerBasePath), peerStem)) {
            return false;
        }
        _snprintf_s(batch->peerZips[peerIdx], sizeof(batch->peerZips[peerIdx]), _TRUNCATE,
                    "%s.republicmp.zip", peerBasePath);

        ProgressCtx packCtx = {};
        packCtx.relaySock = sock;
        packCtx.step = 3;
        packCtx.text = Tr("упаковка сохранения", "packing the save");
        packCtx.lastRelayed = -100;
        packCtx.peerPercentOut = &slot.transferPercent;
        packCtx.updateSyncBlock = false;

        SaveDeltaStats deltaStats = {};
        if (!SaveDelta_PackZip(batch->saveDir, &manifest, batch->peerZips[peerIdx], &deltaStats,
                               ZipProgressCb, &packCtx, &slot.cancelPeer) ||
            g_disconnectRequested) {
            SendMsg(sock, MSG_ABORT, 0, -1, "host couldn't pack the save");
            return false;
        }
        if (outUsedDelta) *outUsedDelta = deltaStats.usedDelta;
        HostLogDeltaPackStats(deltaStats);
        zipToSend = batch->peerZips[peerIdx];
    }

    const char* hostLogReason = DiagLog_HasPrevCrashOrDesyncLog() ? "HOST_PREV_CRASH" : "HOST_JOIN";
    SendJoinDiagLogBundleIfEnabled(sock, hostLogReason);

    slot.phase.store(PEER_JOIN_STREAMING, std::memory_order_release);
    slot.transferPercent.store(0, std::memory_order_release);
    SetPeerStatusText(peerIdx, Tr("Передача сохранения...", "Streaming save..."));

    char fileMeta[64] = {};
    FormatFileFollowsMeta(batch->lockedDlcMask, batch->joinTick, playerSlot,
                          TwoStates_GetSpeedControlMode(), fileMeta, sizeof(fileMeta));
    if (!SendMsg(sock, MSG_FILE_FOLLOWS, 4, -1, fileMeta)) {
        return false;
    }

    const int liveSenders = std::max(1, std::max(curSenders, batch->activeSenders.load(std::memory_order_acquire)));
    const size_t scaledWindow = std::max<size_t>(
        512u * 1024u,
        NETWORK_ACK_DEFAULT_WINDOW_BYTES / static_cast<size_t>(liveSenders));

    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    SaveSync_SpeedMeterReset(&slot.transferMeter, GetTickCount64());
    LeaveCriticalSection(&g_peersLock);

    ProgressCtx sendCtx = {};
    sendCtx.relaySock = INVALID_SOCKET;
    sendCtx.step = 4;
    sendCtx.meter = &slot.transferMeter;
    sendCtx.peerPercentOut = &slot.transferPercent;
    sendCtx.updateSyncBlock = false;
    sendCtx.lockPeersForMeter = true;

    const uint64_t totalSize = GetFileSize64(zipToSend);
    const bool isSteam = SteamP2P_IsSteamSocket(sock);
    LARGE_INTEGER qpcFreq = {}, qpcStart = {}, qpcEnd = {};
    QueryPerformanceFrequency(&qpcFreq);
    QueryPerformanceCounter(&qpcStart);
    bool sendOk = false;
    {
        SaveTransferGuard transferGuard;
        AckPacedTransferGuard ackGuard;
        sendOk = NetworkSendFileAckPaced(
            sock, zipToSend, NetworkProgressCb, &sendCtx, &slot.cancelPeer, scaledWindow);
    }
    QueryPerformanceCounter(&qpcEnd);
    LogSaveSyncTransferDone("HOST", batch->isHotJoinBarrier || batch->isResync,
                            outUsedDelta ? *outUsedDelta : false,
                            isSteam, sendOk ? totalSize : 0ULL,
                            qpcStart, qpcEnd, qpcFreq, sendOk);
    return sendOk && !g_disconnectRequested && !slot.cancelPeer;
}

static DWORD WINAPI PeerBatchSendAndUpgradeWorker(LPVOID rawParam)
{
    PeerBatchSendParam param = *static_cast<PeerBatchSendParam*>(rawParam);
    delete static_cast<PeerBatchSendParam*>(rawParam);

    HostStagingBatch* batch = param.batch;
    const int peerIdx = param.peerIdx;
    const int playerSlot = peerIdx + 2;

    struct BatchRefGuard {
        HostStagingBatch* b;
        ~BatchRefGuard() { ReleaseHostStagingBatch(b); }
    } batchGuard{ batch };
    BatchWorkerBarrierGuard barrierGuard(batch);

    SOCKET sock = INVALID_SOCKET;
    SaveDeltaManifest manifestCopy;
    char peerName[48] = "";
    char peerAddr[64] = "";
    uint8_t colorIdx = 1u;
    bool wasReconnectOrVeteran = false;

    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    sock = g_peers[peerIdx].controlSock;
    manifestCopy = g_peers[peerIdx].deltaManifest;
    strncpy_s(peerName, sizeof(peerName),
              g_peers[peerIdx].playerName[0] ? g_peers[peerIdx].playerName : "Player", _TRUNCATE);
    strncpy_s(peerAddr, sizeof(peerAddr), g_peers[peerIdx].peerAddr, _TRUNCATE);
    colorIdx = g_peers[peerIdx].colorIdx;
    wasReconnectOrVeteran = g_peers[peerIdx].isReconnect || g_peers[peerIdx].isBarrierVeteran;
    LeaveCriticalSection(&g_peersLock);

    auto failPeer = [&](const char* reason) {
        barrierGuard.SettleOnce();
        if (wasReconnectOrVeteran && !g_disconnectRequested) {
            RecordDisconnectedPeerSlot(playerSlot, reason);
        } else {
            EnsurePeersLock();
            EnterCriticalSection(&g_peersLock);
            if (g_peers[peerIdx].controlSock == sock) {
                g_peers[peerIdx].controlSock = INVALID_SOCKET;
            }
            ResetHostPeerSlotLocked(peerIdx, true);
            LeaveCriticalSection(&g_peersLock);
        }
        if (sock != INVALID_SOCKET) {
            NetworkCloseSocket(sock);
            sock = INVALID_SOCKET;
        }
        SaveStatus("[HOST] player #%d (%s) dropped during sync (%s)", playerSlot, peerName, reason);
    };

    if (sock == INVALID_SOCKET) {
        failPeer("no_socket");
        return 0;
    }

    bool usedDelta = false;
    if (!PackAndStreamWorldToPeer(batch, peerIdx, sock, manifestCopy, &usedDelta)) {
        failPeer("transfer_failed");
        return 0;
    }

    g_peers[peerIdx].phase.store(PEER_JOIN_LOADING, std::memory_order_release);
    g_peers[peerIdx].transferPercent.store(100, std::memory_order_release);
    SetPeerStatusText(peerIdx, Tr("Загрузка мира у игрока...", "Loading world..."));

    bool usePortFallback = false;
    const bool upgraded = HostRunBatchPeerStep7BarrierUpgrade(
        batch, &barrierGuard, peerIdx, playerSlot, sock,
        LOCKSTEP_CONNECT_TIMEOUT_MS, SAVE_SYNC_STEP7_UPGRADE_ACK_TIMEOUT_MS,
        batch->singlePeerFallbackAllowed, &usePortFallback, &g_peers[peerIdx].cancelPeer);

    if (!upgraded) {
        if (usePortFallback && batch->singlePeerFallbackAllowed) {
            batch->requestedLegacyFallback.store(true, std::memory_order_release);
            return 0;
        }
        failPeer("step7_upgrade_failed");
        return 0;
    }

    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    if (g_peers[peerIdx].controlSock == sock) {
        g_peers[peerIdx].controlSock = INVALID_SOCKET;
    }
    LeaveCriticalSection(&g_peersLock);

    EnterCriticalSection(&batch->barrierLock);
    BatchReadyPeerUpgrade& readySlot = batch->readyUpgrades[peerIdx];
    readySlot.ready = true;
    readySlot.peerIdx = peerIdx;
    readySlot.playerSlot = playerSlot;
    readySlot.sock = sock;
    readySlot.colorIdx = colorIdx;
    readySlot.wasReconnectOrVeteran = wasReconnectOrVeteran;
    strncpy_s(readySlot.peerName, sizeof(readySlot.peerName), peerName, _TRUNCATE);
    strncpy_s(readySlot.peerAddr, sizeof(readySlot.peerAddr), peerAddr, _TRUNCATE);
    LeaveCriticalSection(&batch->barrierLock);
    return 0;
}

static void WaitForWorldLoadToClear(DWORD timeoutMs = 30000, WorldLoadHeartbeatCtx* hbCtx = nullptr)
{
    const ULONGLONG start = GetTickCount64();
    while (SaveSync_IsWorldLoadInProgress() &&
           !g_processShuttingDown.load() &&
           (GetTickCount64() - start) < timeoutMs) {
        TickWorldLoadHeartbeat(hbCtx);
        Sleep(50);
    }
}

static bool HostLoadSharedWorld(const SessionWelcomeV74& hostParams, const char* liveSaveName,
                                uint64_t joinTick, bool preserveHostCamera)
{
    if (!g_lockstep) return true;
    HostStep(INVALID_SOCKET, 5, Tr("Загрузка общего мира...", "Loading the shared world while players load it"));
    if (!Determinism_BeginSession(true)) {
        SetSessionError(Tr("Слой детерминизма недоступен (см. лог)",
                           "lockstep is not available - see the log (determinism layer)"));
        TwoStates_OnSessionEnded();
        ResetChannels();
        return false;
    }
    Determinism_SetPendingHotJoinTick(joinTick);
    TwoStates_SetLocalPlayerSlotHint(1);
    TwoStates_OnSessionJoined(true, hostParams.twoStatesMode, hostParams.borderHalfWidth,
                              hostParams.expandBorders != 0, hostParams.stateRub,
                              hostParams.stateUsd, hostParams.borderOrientation);
    if (preserveHostCamera) {
        TwoStates_CapturePreResyncCamera();
    }

    WorldLoadHeartbeatCtx hbCtx = {};
    hbCtx.sock = INVALID_SOCKET;
    hbCtx.isHostLoader = true;
    hbCtx.checkPeerGone = false;
    hbCtx.startTick = GetTickCount64();
    hbCtx.lastHeartbeatTick = hbCtx.startTick;

    TriggerLoadSave(liveSaveName);
    const bool loadFinished = WaitForLoadToFinish(
        0, &g_disconnectRequested, &WorldLoadPollAbortAndHeartbeatCb, &hbCtx);
    if (loadFinished) {
        WaitForWorldLoadToClear(30000u, &hbCtx);
        char liveSaveDir[MAX_PATH] = {};
        if (GetGameSaveDir(liveSaveDir, sizeof(liveSaveDir), liveSaveName) &&
            CoopPluginSync_HasSavedStateInDir(liveSaveDir)) {
            (void)CoopPluginSync_LoadFromDir(liveSaveDir);
        }
        g_hostManifestRefreshPending.store(true, std::memory_order_release);
    } else {
        Determinism_EndSession();
    }
    if (!loadFinished || !Determinism_SessionRunning()) {
        if (!g_disconnectRequested) {
            SetSessionError(Tr("Не удалось загрузить общий мир", "loading the shared world failed"));
        }
        Determinism_EndSession();
        TwoStates_OnSessionEnded();
        ResetChannels();
        return false;
    }
    return true;
}

static bool HostFallbackListenLockstep(SOCKET controlSock)
{
    HostStep(controlSock, 7, Tr("Запуск синхронной симуляции Lockstep...",
                                "Waiting for the player's lockstep connection"));
    Step7ListenReadyCtx readyCtx = { controlSock, static_cast<unsigned short>(LOCKSTEP_PORT) };
    NetworkSetNextListenReadyCallback(0, &NotifyClientLockstepListening, &readyCtx);
    const bool lockstepHosted = LockstepNet_Host(LOCKSTEP_CONNECT_TIMEOUT_MS, &g_disconnectRequested);
    NetworkSetNextListenReadyCallback(0, nullptr, nullptr);
    if (!lockstepHosted && !g_disconnectRequested) {
        SetSessionError(Tr("Соединение Lockstep от игрока не пришло — порт TCP %d должен быть открыт у хоста",
                           "the player's lockstep connection didn't arrive - TCP port %d must reach the host"),
                        LOCKSTEP_PORT);
    }
    return lockstepHosted;
}

static void WaitLobbyPrecheckingPeersBriefly(DWORD maxGraceMs)
{
    const ULONGLONG start = GetTickCount64();
    while (!g_disconnectRequested && (GetTickCount64() - start) < static_cast<ULONGLONG>(maxGraceMs)) {
        EnsurePeersLock();
        EnterCriticalSection(&g_peersLock);
        const int precheck = CountHostPeersInPhaseLocked(PEER_JOIN_PRECHECKING);
        LeaveCriticalSection(&g_peersLock);
        if (precheck == 0) break;
        Sleep(25);
    }
}

static void CollectReadyBatchPeersAndLockDlcMask(bool isHotJoinBarrier, std::vector<int>* outPeerIndices,
                                                 uint32_t* outLockedDlcMask)
{
    outPeerIndices->clear();
    std::vector<uint32_t> readyDlcMasks;
    uint32_t handshakeIntersect = 0xFFFFFFFFu;

    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        const int ph = g_peers[i].phase.load(std::memory_order_acquire);
        if (ph == PEER_JOIN_LOBBY_READY) {
            outPeerIndices->push_back(i);
            readyDlcMasks.push_back(g_peers[i].dlcMask);
            handshakeIntersect &= g_peers[i].handshakeCommonDlcMask;
        } else if (!isHotJoinBarrier && ph == PEER_JOIN_PRECHECKING) {
            // Cancel stragglers that did not finish precheck before lobby launch.
            g_peers[i].cancelPeer = true;
            if (g_peers[i].controlSock != INVALID_SOCKET) {
                NetworkShutdownSocket(g_peers[i].controlSock);
            }
        }
    }
    LeaveCriticalSection(&g_peersLock);

    if (!ModSync_IsSessionDlcMaskLocked()) {
        const uint32_t lobbyCommon = ModSync_ComputeLobbyCommonDlcMask(
            ModSync_GetHostDlcMask(),
            readyDlcMasks.empty() ? nullptr : readyDlcMasks.data(),
            static_cast<int>(readyDlcMasks.size()),
            ModSync_GetRequiredSaveDlcMask());
        const uint32_t commonMask = readyDlcMasks.empty() ? lobbyCommon : (lobbyCommon & handshakeIntersect);
        ModSync_LockSessionDlcMask(commonMask);
    }
    const uint32_t lockedMask = ModSync_GetLockedCommonDlcMask();
    InterlockedExchange(&g_sessionDlcsValid, 1);
    if (g_exeBase) {
        (void)ModSync_ApplyLockedCommonDlcMask(g_exeBase, ModSync_GetHostDlcMask(), lockedMask, true);
    }
    if (outLockedDlcMask) *outLockedDlcMask = lockedMask;
}

static void WaitForBatchWorkerHandles(const std::vector<int>& batchPeers, std::vector<HANDLE>& workerHandles)
{
    for (size_t i = 0; i < workerHandles.size(); ++i) {
        while (WaitForSingleObject(workerHandles[i], 200u) == WAIT_TIMEOUT) {
            int minPct = 100;
            float sumSpeed = 0.0f;
            int streamingCount = 0;
            EnsurePeersLock();
            EnterCriticalSection(&g_peersLock);
            for (int peerIdx : batchPeers) {
                const int ph = g_peers[peerIdx].phase.load(std::memory_order_acquire);
                if (ph == PEER_JOIN_STREAMING || ph == PEER_JOIN_PACKING) {
                    ++streamingCount;
                    const int pct = g_peers[peerIdx].transferPercent.load(std::memory_order_acquire);
                    if (pct >= 0 && pct < minPct) minPct = pct;
                    sumSpeed += g_peers[peerIdx].transferMeter.speedEmaMbSec;
                }
            }
            LeaveCriticalSection(&g_peersLock);
            if (streamingCount > 0) {
                SyncBlock_SetPercentEx(minPct, 0LL, 0LL, sumSpeed);
            }
        }
        CloseHandle(workerHandles[i]);
    }
    workerHandles.clear();

    HANDLE dupThreads[LOCKSTEP_MAX_PEERS] = {};
    int dupCount = 0;
    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    for (int peerIdx : batchPeers) {
        if (g_peers[peerIdx].workerThread != nullptr) {
            dupThreads[dupCount++] = g_peers[peerIdx].workerThread;
            g_peers[peerIdx].workerThread = nullptr;
        }
    }
    LeaveCriticalSection(&g_peersLock);
    for (int i = 0; i < dupCount; ++i) {
        CloseHandle(dupThreads[i]);
    }
}

static void RegisterBatchUpgradedPeersAtomically(HostStagingBatch* batch)
{
    if (!batch) return;
    for (int peerIdx = 0; peerIdx < LOCKSTEP_MAX_PEERS; ++peerIdx) {
        BatchReadyPeerUpgrade upg = {};
        EnterCriticalSection(&batch->barrierLock);
        if (batch->readyUpgrades[peerIdx].ready && batch->readyUpgrades[peerIdx].sock != INVALID_SOCKET) {
            upg = batch->readyUpgrades[peerIdx];
            batch->readyUpgrades[peerIdx].ready = false;
            batch->readyUpgrades[peerIdx].sock = INVALID_SOCKET;
        }
        LeaveCriticalSection(&batch->barrierLock);

        if (!upg.ready || upg.sock == INVALID_SOCKET) continue;

        if (!LockstepNet_HostAddPeer(upg.playerSlot, static_cast<uintptr_t>(upg.sock), batch->joinTick,
                                     upg.peerName, upg.colorIdx, &g_disconnectRequested)) {
            // LockstepNet_HostAddPeer closes upg.sock on failure.
            if (upg.wasReconnectOrVeteran && !g_disconnectRequested) {
                RecordDisconnectedPeerSlot(upg.playerSlot, "lockstep_add_failed");
            } else {
                EnsurePeersLock();
                EnterCriticalSection(&g_peersLock);
                ResetHostPeerSlotLocked(peerIdx, true);
                LeaveCriticalSection(&g_peersLock);
            }
            SaveStatus("[HOST] player #%d (%s) dropped during sync (lockstep_add_failed)",
                       upg.playerSlot, upg.peerName);
            continue;
        }

        EnsurePeersLock();
        EnterCriticalSection(&g_peersLock);
        g_disconnectedSlots[peerIdx].occupied = false;
        g_peers[peerIdx].isBarrierVeteran = false;
        g_peers[peerIdx].expectingBarrierReconnect = false;
        strncpy_s(g_peers[peerIdx].statusText, sizeof(g_peers[peerIdx].statusText),
                  Tr("В игре", "In game"), _TRUNCATE);
        g_peers[peerIdx].phase.store(PEER_JOIN_UPGRADED, std::memory_order_release);
        LeaveCriticalSection(&g_peersLock);

        g_hadPartnerInSession = true;
        SetLastPartnerPeer(upg.peerName[0] ? upg.peerName : upg.peerAddr);
        batch->upgradedCount.fetch_add(1, std::memory_order_acq_rel);
        SaveStatus("[HOST] player #%d %s (%s) upgraded to Lockstep (joinTick=%llu)",
                   upg.playerSlot, upg.peerName, upg.peerAddr,
                   static_cast<unsigned long long>(batch->joinTick));
    }
}

static void CleanupUnspawnedBatchPeers(const std::vector<int>& batchPeers, const std::vector<bool>& workerSpawned)
{
    for (size_t bi = 0; bi < batchPeers.size() && bi < workerSpawned.size(); ++bi) {
        if (workerSpawned[bi]) continue;
        const int peerIdx = batchPeers[bi];
        if (peerIdx < 0 || peerIdx >= LOCKSTEP_MAX_PEERS) continue;

        SOCKET sockToAbort = INVALID_SOCKET;
        bool shouldReserve = false;
        EnsurePeersLock();
        EnterCriticalSection(&g_peersLock);
        HostPeerSlot& slot = g_peers[peerIdx];
        const int ph = slot.phase.load(std::memory_order_acquire);
        if (IsPeerPhaseOccupied(ph) && ph != PEER_JOIN_UPGRADED && slot.workerThread == nullptr) {
            shouldReserve = (slot.isReconnect || slot.isBarrierVeteran) && !g_disconnectRequested;
            if (!shouldReserve) {
                sockToAbort = slot.controlSock;
                slot.controlSock = INVALID_SOCKET;
                ResetHostPeerSlotLocked(peerIdx, true);
            } else {
                sockToAbort = slot.controlSock;
            }
        }
        LeaveCriticalSection(&g_peersLock);

        if (sockToAbort != INVALID_SOCKET) {
            SendMsg(sockToAbort, MSG_ABORT, 0, -1, "host sync batch aborted");
        }
        if (shouldReserve) {
            RecordDisconnectedPeerSlot(peerIdx + 2, "batch_abort");
        } else if (sockToAbort != INVALID_SOCKET) {
            NetworkCloseSocket(sockToAbort);
        }
        if (!shouldReserve && !ModSync_IsSessionDlcMaskLocked()) {
            ModSync_SetPeerDlcMask(peerIdx + 2, 0u, false);
        }
    }
}

static bool HostRunSyncBatch(uint64_t joinTick, bool isHotJoinBarrier, bool isResync, bool* outFatalHostError)
{
    if (outFatalHostError) *outFatalHostError = false;
    if (!isHotJoinBarrier) {
        WaitLobbyPrecheckingPeersBriefly(1500u);
    }

    std::vector<int> batchPeers;
    uint32_t lockedDlcMask = 0u;
    CollectReadyBatchPeersAndLockDlcMask(isHotJoinBarrier, &batchPeers, &lockedDlcMask);
    if (batchPeers.empty() && !isHotJoinBarrier) {
        if (!isResync) {
            ModSync_UnlockSessionDlcMask();
        }
        return false;
    }

    SetState(SESSION_HOST_JOINING);
    HostRefreshPresenceAndLanDiscovery(EffectiveSaveSyncPort(), true);
    SyncBlock_SetActive(true, isHotJoinBarrier
        ? Tr("Подключение нового игрока — синхронизация мира...", "Player hot-joining — synchronizing world...")
        : (isResync ? Tr("Повторная синхронизация мира...", "Re-syncing the world")
                    : Tr("Запуск кооперативной сессии...", "Starting co-op session...")));
    EnsureGamePaused();

    HostStagingBatch* batch = new HostStagingBatch();
    batch->joinTick = joinTick;
    batch->lockedDlcMask = lockedDlcMask;
    batch->isHotJoinBarrier = isHotJoinBarrier;
    batch->isResync = isResync;
    batch->singlePeerFallbackAllowed = (!isHotJoinBarrier && batchPeers.size() == 1u);
    GenerateRandomSaveTag(batch->tag, sizeof(batch->tag));
    _snprintf_s(batch->liveSaveName, sizeof(batch->liveSaveName), _TRUNCATE, "mp_syncsave_host_%s", batch->tag);
    SafeSaveHostWorldSaveNames(batch->origSaveField, sizeof(batch->origSaveField),
                               batch->origSaveDat, sizeof(batch->origSaveDat),
                               batch->activeSaveName, sizeof(batch->activeSaveName));

    SessionWelcomeV74 hostParams = {};
    MakeWelcomeV74(&hostParams, isHotJoinBarrier || isResync);

    bool fatalHostError = false;
    bool batchSucceeded = false;
    std::vector<bool> workerSpawned(batchPeers.size(), false);

    do {
        if (!HostSaveImmutableBatchWorld(batch, batchPeers)) break;
        if (!HostPackSharedColdZipIfNeeded(batch, batchPeers)) break;

        batch->sendSemaphore = CreateSemaphoreA(
            nullptr, HOST_SEND_SEMAPHORE_PERMITS, HOST_SEND_SEMAPHORE_PERMITS, nullptr);
        if (!batch->sendSemaphore) {
            SetSessionError(Tr("Ошибка создания семафора передачи", "failed to create transfer semaphore"));
            break;
        }

        LockstepNet_HostInitSession();
        LockstepNet_SetSpeedControlMode(TwoStates_GetSpeedControlMode());

        std::vector<HANDLE> workerHandles;
        workerHandles.reserve(batchPeers.size());
        EnterCriticalSection(&batch->barrierLock);
        for (size_t bi = 0; bi < batchPeers.size(); ++bi) {
            const int peerIdx = batchPeers[bi];
            batch->refs.fetch_add(1, std::memory_order_acq_rel);
            PeerBatchSendParam* wp = new PeerBatchSendParam{ batch, peerIdx };
            HANDLE h = CreateThread(nullptr, 0, PeerBatchSendAndUpgradeWorker, wp, 0, nullptr);
            if (!h) {
                delete wp;
                batch->refs.fetch_sub(1, std::memory_order_acq_rel);
                continue;
            }
            ++batch->spawnedCount;
            HANDLE dupH = nullptr;
            (void)DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(),
                                  &dupH, 0, FALSE, DUPLICATE_SAME_ACCESS);
            EnsurePeersLock();
            EnterCriticalSection(&g_peersLock);
            g_peers[peerIdx].workerThread = dupH;
            LeaveCriticalSection(&g_peersLock);
            workerHandles.push_back(h);
            workerSpawned[bi] = true;
        }
        LeaveCriticalSection(&batch->barrierLock);
        WakeAllConditionVariable(&batch->barrierCv);

        HostStep(INVALID_SOCKET, 4, Tr("Передача мира и параллельная загрузка...",
                                       "Streaming world & loading shared simulation..."), -1);
        const bool hostLoadOk = HostLoadSharedWorld(
            hostParams, batch->liveSaveName, joinTick, isHotJoinBarrier || isResync);
        SafeRestoreHostWorldSaveNames(batch->origSaveField, batch->origSaveDat);
        MarkBatchHostLoadComplete(batch, hostLoadOk);

        if (!hostLoadOk) {
            fatalHostError = true;
            EnsurePeersLock();
            EnterCriticalSection(&g_peersLock);
            for (int peerIdx : batchPeers) {
                g_peers[peerIdx].cancelPeer = true;
                if (g_peers[peerIdx].controlSock != INVALID_SOCKET) {
                    SendMsg(g_peers[peerIdx].controlSock, MSG_ABORT, 0, -1, "host world load failed");
                    NetworkShutdownSocket(g_peers[peerIdx].controlSock);
                }
            }
            LeaveCriticalSection(&g_peersLock);
            WakeAllConditionVariable(&batch->barrierCv);
        } else {
            HostStep(INVALID_SOCKET, 6, Tr("Ожидание загрузки мира у игроков...",
                                           "Waiting for players to finish loading world..."), -1);
        }

        WaitForBatchWorkerHandles(batchPeers, workerHandles);

        if (!hostLoadOk) {
            ResetChannels();
            break;
        }

        RegisterBatchUpgradedPeersAtomically(batch);

        if (batch->requestedLegacyFallback.load(std::memory_order_acquire) && batchPeers.size() == 1u) {
            const int onlyIdx = batchPeers[0];
            SOCKET ctrlSock = g_peers[onlyIdx].controlSock;
            if (HostFallbackListenLockstep(ctrlSock)) {
                EnsurePeersLock();
                EnterCriticalSection(&g_peersLock);
                if (g_peers[onlyIdx].controlSock != INVALID_SOCKET) {
                    NetworkCloseSocket(g_peers[onlyIdx].controlSock);
                    g_peers[onlyIdx].controlSock = INVALID_SOCKET;
                }
                g_peers[onlyIdx].phase.store(PEER_JOIN_UPGRADED, std::memory_order_release);
                LeaveCriticalSection(&g_peersLock);
                batch->upgradedCount.fetch_add(1, std::memory_order_acq_rel);
                g_hadPartnerInSession = true;
            } else {
                EnsurePeersLock();
                EnterCriticalSection(&g_peersLock);
                if (g_peers[onlyIdx].controlSock != INVALID_SOCKET) {
                    NetworkCloseSocket(g_peers[onlyIdx].controlSock);
                    g_peers[onlyIdx].controlSock = INVALID_SOCKET;
                }
                ResetHostPeerSlotLocked(onlyIdx, true);
                LeaveCriticalSection(&g_peersLock);
            }
        }

        const int upgraded = batch->upgradedCount.load(std::memory_order_acquire);
        if (upgraded <= 0 && !isHotJoinBarrier) {
            ResetChannels();
            break;
        }

        HostBroadcastCurrentRoster();
        g_lastWorldSentTick = GetTickCount64();
        g_resyncRequested = false;
        batchSucceeded = true;
    } while (false);

    CleanupUnspawnedBatchPeers(batchPeers, workerSpawned);
    if (!batchSucceeded && !isHotJoinBarrier && !isResync && !g_disconnectRequested) {
        ModSync_UnlockSessionDlcMask();
    }

    SafeRestoreHostWorldSaveNames(batch->origSaveField, batch->origSaveDat);
    batch->keepModSidecars.store(batchSucceeded, std::memory_order_release);
    ReleaseHostStagingBatch(batch);

    SyncBlock_SetActive(false, nullptr);
    if (outFatalHostError) *outFatalHostError = fatalHostError;
    if (!batchSucceeded && g_disconnectRequested) {
        EnsureGameUnpaused();
    }
    return batchSucceeded;
}

// ---------------------------------------------------------------------------
// Mid-Game Phase 2 Hot-Join Barrier at T_join & Live Session Monitor
// ---------------------------------------------------------------------------

static void CaptureAllLiveCamerasBeforeBarrier()
{
    float hostPos[3] = {}, hostLook[3] = {};
    if (TwoStates_GetCameraView(hostPos, hostLook)) {
        TwoStates_SetSavedSlotCamera(1, hostPos, hostLook, "host");
    }
    TwoStates_CapturePreResyncCamera();

    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        if (g_peers[i].phase.load(std::memory_order_acquire) != PEER_JOIN_UPGRADED) continue;
        const int slot = i + 2;
        char idToken[64] = {};
        FormatPlayerCameraIdToken(g_peers[i].steamId, g_peers[i].reconnectToken, idToken, sizeof(idToken));
        LeaveCriticalSection(&g_peersLock);

        float pPos[3] = {}, pLook[3] = {};
        if (CaptureRemotePeerLiveCamera(slot, pPos, pLook)) {
            TwoStates_SetSavedSlotCamera(slot, pPos, pLook, idToken);
        }
        EnterCriticalSection(&g_peersLock);
    }
    LeaveCriticalSection(&g_peersLock);
}

static void WaitHostStepFrameQuiescedForBarrier()
{
    Determinism_RequestSpeed(0);
    EnsureGamePaused();
    const ULONGLONG start = GetTickCount64();
    while (Determinism_InStepFrame() && (GetTickCount64() - start) < 1000ULL) {
        Sleep(5);
    }
    Sleep(35); // Let render/sim frame observe SESSION_HOST_JOINING & SyncBlock hold so no new grants issue.
    while (Determinism_InStepFrame() && (GetTickCount64() - start) < 1200ULL) {
        Sleep(5);
    }
}

static void WaitVeteransReconnectForBarrier(NetworkHostListener* listener, uint64_t barrierTick, uint16_t listenPort)
{
    int veteranCount = 0;
    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        if (g_peers[i].phase.load(std::memory_order_acquire) != PEER_JOIN_UPGRADED) continue;
        g_peers[i].expectingBarrierReconnect = true;
        g_peers[i].isBarrierVeteran = true;
        g_peers[i].phase.store(PEER_JOIN_PRECHECKING, std::memory_order_release);
        strncpy_s(g_peers[i].statusText, sizeof(g_peers[i].statusText),
                  Tr("Сохранение локальной дельты...", "Saving local delta..."), _TRUNCATE);
        ++veteranCount;
    }
    LeaveCriticalSection(&g_peersLock);

    if (veteranCount == 0) return;

    LockstepNet_SendHotJoinBarrier(barrierTick);
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(HOTJOIN_VETERAN_BARRIER_TIMEOUT_MS);

    while (!g_disconnectRequested && GetTickCount64() < deadline) {
        const SOCKET s = NetworkHostAcceptNext(listener, 25u, 30000u, &g_disconnectRequested);
        if (s != INVALID_SOCKET) {
            SpawnIncomingConnectionWorker(s, true, listenPort);
        }
        PollAndMaintainLobbyReadyPeers(true, listenPort);

        bool anyStillWaiting = false;
        EnsurePeersLock();
        EnterCriticalSection(&g_peersLock);
        for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
            if (!g_peers[i].isBarrierVeteran) continue;
            const int ph = g_peers[i].phase.load(std::memory_order_acquire);
            if (g_peers[i].expectingBarrierReconnect || ph == PEER_JOIN_PRECHECKING) {
                anyStillWaiting = true;
                break;
            }
        }
        LeaveCriticalSection(&g_peersLock);
        if (!anyStillWaiting) break;
    }

    int timedOutSlots[LOCKSTEP_MAX_PEERS] = {};
    HANDLE timedOutThreads[LOCKSTEP_MAX_PEERS] = {};
    int timedOutCount = 0;
    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        if (!g_peers[i].isBarrierVeteran) continue;
        const int ph = g_peers[i].phase.load(std::memory_order_acquire);
        if (g_peers[i].expectingBarrierReconnect || ph != PEER_JOIN_LOBBY_READY) {
            g_peers[i].cancelPeer = true;
            if (g_peers[i].controlSock != INVALID_SOCKET) {
                NetworkShutdownSocket(g_peers[i].controlSock);
            }
            timedOutThreads[timedOutCount] = g_peers[i].workerThread;
            g_peers[i].workerThread = nullptr;
            timedOutSlots[timedOutCount++] = i + 2;
        }
    }
    LeaveCriticalSection(&g_peersLock);

    for (int k = 0; k < timedOutCount; ++k) {
        if (timedOutThreads[k] != nullptr) {
            if (GetThreadId(timedOutThreads[k]) != GetCurrentThreadId()) {
                WaitForSingleObject(timedOutThreads[k], 2000);
            }
            CloseHandle(timedOutThreads[k]);
        }
        LockstepNet_HostRemovePeer(timedOutSlots[k], "barrier_timeout", false);
        RecordDisconnectedPeerSlot(timedOutSlots[k], "barrier_timeout");
        SaveStatus("[HOST] veteran player #%d timed out at hot-join barrier - slot reserved for reconnect",
                   timedOutSlots[k]);
    }
}

static bool ExecuteHotJoinBarrier(NetworkHostListener* listener, uint16_t listenPort, bool* outFatalHostError)
{
    bool wasPaused = true;
    int prevSpeed = 1;
    Determinism_SessionSpeed(&wasPaused, &prevSpeed);

    CaptureAllLiveCamerasBeforeBarrier();

    g_inHotJoinBarrier.store(true, std::memory_order_release);
    SetState(SESSION_HOST_JOINING);
    SyncBlock_SetActive(true, Tr("Подключение нового игрока — синхронизация мира...",
                                 "Player hot-joining — synchronizing world..."));
    WaitHostStepFrameQuiescedForBarrier();

    const uint64_t barrierTick = Determinism_StepCount();
    g_activeBarrierTick.store(barrierTick, std::memory_order_release);
    SaveStatus("[HOST] executing hot-join barrier at T_join=%llu",
               static_cast<unsigned long long>(barrierTick));

    WaitVeteransReconnectForBarrier(listener, barrierTick, listenPort);
    g_firstHotJoinReadyMs.store(0ULL, std::memory_order_release);

    const bool ok = HostRunSyncBatch(barrierTick, true, false, outFatalHostError);
    g_inHotJoinBarrier.store(false, std::memory_order_release);
    g_activeBarrierTick.store(0ULL, std::memory_order_release);

    const bool fatal = (outFatalHostError != nullptr && *outFatalHostError);
    if (!g_disconnectRequested && !fatal) {
        SetState(SESSION_HOST_IN_GAME);
        HostRefreshPresenceAndLanDiscovery(listenPort);
        if (ok && !wasPaused && LockstepNet_ActivePeerCount() > 0) {
            Determinism_RequestSpeed(prevSpeed >= 2 ? 2 : 1);
        } else {
            Determinism_RequestSpeed(0);
        }
    }
    return ok;
}

static void HandleHostMode0PeerHealthEvents(uint16_t listenPort)
{
    LockstepPeerHealthEvent events[LOCKSTEP_MAX_PEERS] = {};
    const int n = LockstepNet_CheckPeerHealthAndDrainEvents(
        LOCKSTEP_SILENCE_TCP_MS, LOCKSTEP_SILENCE_STEAM_MS, events, LOCKSTEP_MAX_PEERS);
    if (n <= 0) return;

    for (int i = 0; i < n; ++i) {
        const LockstepPeerHealthEvent& ev = events[i];
        if (ev.playerSlot < 2 || ev.playerSlot > LOCKSTEP_MAX_PLAYERS) continue;

        const char* pName = ev.peerName[0] ? ev.peerName : "Player";
        RecordDisconnectedPeerSlot(ev.playerSlot, ev.reason);

        if (strcmp(ev.reason, "desync") == 0) {
            SaveStatus("[HOST] player #%d %s isolated & evicted (desync) - game continues, slot reserved for reconnect",
                       ev.playerSlot, pName);
        } else {
            char toast[256] = {};
            _snprintf_s(toast, sizeof(toast), _TRUNCATE,
                        Tr("⚠ Игрок #%d %s отключился (%s) — игра продолжается",
                           "⚠ Player #%d %s disconnected (%s) — game continues"),
                        ev.playerSlot, pName, ev.reason);
            TwoStates_AddToast(toast, 2);
            SaveStatus("[HOST] player #%d %s left (%s) - slot reserved for reconnect",
                       ev.playerSlot, pName, ev.reason);
        }
    }

    HostBroadcastCurrentRoster();
    HostRefreshPresenceAndLanDiscovery(listenPort);

    if (LockstepNet_ActivePeerCount() == 0) {
        Determinism_RequestSpeed(0);
        SaveStatus("[HOST] 0 clients currently connected - simulation paused, port %u open for hot-join/reconnect",
                   static_cast<unsigned>(listenPort));
    }
}

static const char* MonitorHostMode0Session(NetworkHostListener* listener, uint16_t listenPort, bool* outFatalHostError)
{
    if (outFatalHostError) *outFatalHostError = false;
    ULONGLONG lastPing = 0;
    g_desyncSince = 0;
    g_firstHotJoinReadyMs.store(0ULL, std::memory_order_release);
    HostRefreshPresenceAndLanDiscovery(listenPort);
    LogLockstepTransportDiag("session_start", "host", nullptr, 0ULL, LOCKSTEP_SILENCE_TCP_MS);

    while (!g_disconnectRequested && !g_processShuttingDown.load()) {
        const ULONGLONG now = GetTickCount64();
        if (now - lastPing >= 1000ULL) {
            if (LockstepNet_ActivePeerCount() > 0) {
                LockstepNet_Ping();
            }
            lastPing = now;
        }

        HandleHostMode0PeerHealthEvents(listenPort);

        for (;;) {
            const SOCKET incoming = NetworkHostAcceptNext(listener, 0u, 30000u, &g_disconnectRequested);
            if (incoming == INVALID_SOCKET) break;
            SpawnIncomingConnectionWorker(incoming, true, listenPort);
        }

        PollAndMaintainLobbyReadyPeers(true, listenPort);

        int readyHotJoiners = 0;
        EnsurePeersLock();
        EnterCriticalSection(&g_peersLock);
        readyHotJoiners = CountHostPeersInPhaseLocked(PEER_JOIN_LOBBY_READY);
        LeaveCriticalSection(&g_peersLock);

        if (readyHotJoiners == 0) {
            g_firstHotJoinReadyMs.store(0ULL, std::memory_order_release);
        } else {
            ULONGLONG firstReady = g_firstHotJoinReadyMs.load(std::memory_order_acquire);
            if (firstReady == 0ULL) {
                firstReady = now;
                g_firstHotJoinReadyMs.store(firstReady, std::memory_order_release);
            }
            if ((now >= firstReady) &&
                (now - firstReady) >= static_cast<ULONGLONG>(HOTJOIN_BATCH_WINDOW_MS)) {
                bool fatalErr = false;
                if (!ExecuteHotJoinBarrier(listener, listenPort, &fatalErr)) {
                    if (outFatalHostError) *outFatalHostError = fatalErr;
                    if (fatalErr || g_disconnectRequested) return nullptr;
                }
                continue;
            }
        }

        const int autoMin = g_autoResyncMinutes;
        const bool autoDue = (autoMin > 0 && LockstepNet_ActivePeerCount() > 0 &&
                              (now - g_lastWorldSentTick) >= static_cast<ULONGLONG>(autoMin) * 60000ULL);
        if ((g_resyncRequested || autoDue) && LockstepNet_ActivePeerCount() > 0) {
            g_resyncRequested = false;
            SaveStatus("[HOST] synchronizing all players at T_join barrier");
            bool fatalErr = false;
            if (!ExecuteHotJoinBarrier(listener, listenPort, &fatalErr)) {
                if (outFatalHostError) *outFatalHostError = fatalErr;
                if (fatalErr || g_disconnectRequested) return nullptr;
            }
            continue;
        }

        NetworkSleepCancelableMs(50u, &g_disconnectRequested);
    }
    return nullptr;
}

static const char* MonitorHostMode1Session(NetworkHostListener* listener)
{
    bool reported = false;
    ULONGLONG lastPing = 0;
    g_desyncSince = 0;
    const ULONGLONG silenceLimitMs = SaveSync_ComputeLockstepSilenceTimeoutMs(LockstepNet_IsSteamP2P());
    bool silenceWarned = false;
    LogLockstepTransportDiag("session_start", "host", nullptr, 0ULL, silenceLimitMs);

    while (LockstepNet_IsConnected()) {
        if (g_disconnectRequested) return nullptr;

        const SOCKET stray = NetworkHostAcceptNext(listener, 0u, 15000u, &g_disconnectRequested);
        if (stray != INVALID_SOCKET) {
            SpawnIncomingConnectionWorker(stray, true, EffectiveSaveSyncPort());
        }

        const ULONGLONG now = GetTickCount64();
        if (now - lastPing >= 1000ULL) {
            LockstepNet_Ping();
            lastPing = now;
        }
        const ULONGLONG silenceMs = LockstepNet_MsSinceReceived();
        if (silenceMs < 2000ULL) {
            silenceWarned = false;
        } else if (!silenceWarned && silenceMs >= LOCKSTEP_SILENCE_WARN_MS) {
            silenceWarned = true;
            LogLockstepTransportDiag("silence_warn", "host", nullptr, silenceMs, silenceLimitMs);
        }
        if (silenceMs > silenceLimitMs) {
            LogLockstepTransportDiag("disconnect_diag", "host", "silence_timeout", silenceMs, silenceLimitMs);
            RecordDisconnectedPeerSlot(2, "silence_timeout");
            return Tr("второй игрок перестал отвечать", "the other game stopped answering");
        }
        const char* desync = LockstepNet_Desync();
        if (desync[0] && !reported) {
            reported = true;
            g_desyncSince = now;
            SaveStatus("[LOCKSTEP] %s", desync);
        }
        const int delay = g_desyncResyncSeconds;
        const bool onDesync = desync[0] && delay >= 0 && (now - g_desyncSince) >= static_cast<ULONGLONG>(delay) * 1000ULL;
        const int autoMin = g_autoResyncMinutes;
        const bool autoDue = (autoMin > 0 && (now - g_lastWorldSentTick) >= static_cast<ULONGLONG>(autoMin) * 60000ULL);
        if (g_resyncRequested || onDesync || autoDue) {
            g_resyncRequested = false;
            SaveStatus(onDesync ? "[HOST] the games differ - re-syncing" : "[HOST] re-syncing");
            RecordDisconnectedPeerSlot(2, "resync");
            LockstepNet_SendResync();
            Sleep(RESYNC_ANNOUNCE_FLUSH_MS);
            g_resyncing = true;
            return kResyncReason;
        }
        NetworkSleepCancelableMs(100u, &g_disconnectRequested);
    }

    if (g_disconnectRequested) return nullptr;
    if (!g_resyncing) {
        LogLockstepTransportDiag("disconnect_diag", "host", "conn_closed",
                                 LockstepNet_MsSinceReceived(), silenceLimitMs);
    }
    RecordDisconnectedPeerSlot(2, "conn_closed");
    return Tr("Lockstep-соединение закрыто", "the lockstep connection closed");
}

static bool ClientPrepareAndSaveAtHotJoinBarrier(uint64_t barrierTick)
{
    const ULONGLONG drainStart = GetTickCount64();
    while (!g_disconnectRequested && LockstepNet_IsConnected() &&
           Determinism_StepCount() < barrierTick &&
           (GetTickCount64() - drainStart) < 5000ULL) {
        Sleep(10);
    }
    const ULONGLONG frameWaitStart = GetTickCount64();
    while (Determinism_InStepFrame() && (GetTickCount64() - frameWaitStart) < 1000ULL) {
        Sleep(5);
    }

    g_clientCtx.pendingBarrierTick.store(barrierTick, std::memory_order_release);
    g_clientCtx.inHotJoinBarrier.store(true, std::memory_order_release);
    SyncBlock_SetActive(true, Tr("Подключение нового игрока — синхронизация мира...",
                                 "New player joining — synchronizing world..."));
    EnsureGamePaused();

    TwoStates_CapturePreResyncCamera();
    std::vector<uint8_t> toolcoBytes;
    size_t toolcoOffices = 0;
    const bool haveLiveToolco = SaveSync_SerializeLiveToolco(g_exeBase, &toolcoBytes, &toolcoOffices);

    char backupDir[MAX_PATH] = {};
    if (GetGameSaveDir(backupDir, sizeof(backupDir), "coop_client_backup") && SaveSync_IsWorldLoaded()) {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(backupDir).parent_path(), ec);
        CreateDirectoryA(backupDir, nullptr);

        char origField[128] = {};
        char origDat[128] = {};
        SafeSaveHostWorldSaveNames(origField, sizeof(origField), origDat, sizeof(origDat), nullptr, 0);
        TriggerSaveGame("coop_client_backup");
        (void)WaitForSaveToFinish(15000u, &g_disconnectRequested);
        SafeRestoreHostWorldSaveNames(origField, origDat);
    }

    if (haveLiveToolco && !toolcoBytes.empty()) {
        (void)SaveSync_PersistClientToolcoSnapshot(g_exeBase, backupDir[0] ? backupDir : nullptr);
    }
    LockstepNet_Close();
    return !g_disconnectRequested;
}

static const char* FormatClientEvictedDesyncReason(const char* rawDesync)
{
    static thread_local char tlsDesyncReason[256] = {};
    _snprintf_s(tlsDesyncReason, sizeof(tlsDesyncReason), _TRUNCATE,
                Tr("Рассинхронизация симуляции (%s). Нажмите «Переподключиться» для загрузки актуального мира хоста.",
                   "Simulation desync (%s). Click Reconnect to re-synchronize with the host's world."),
                (rawDesync && rawDesync[0]) ? rawDesync : "state mismatch");
    return tlsDesyncReason;
}

static const char* MonitorClientSession()
{
    bool reportedDesync = false;
    ULONGLONG lastPing = 0;
    g_desyncSince = 0;
    const ULONGLONG silenceLimitMs = SaveSync_ComputeLockstepSilenceTimeoutMs(LockstepNet_IsSteamP2P());
    bool silenceWarned = false;
    LogLockstepTransportDiag("session_start", "client", nullptr, 0ULL, silenceLimitMs);

    while (LockstepNet_IsConnected()) {
        if (g_disconnectRequested) return nullptr;

        uint64_t barrierTick = 0ULL;
        if (LockstepNet_TakeHotJoinBarrier(&barrierTick)) {
            if (ClientPrepareAndSaveAtHotJoinBarrier(barrierTick)) {
                return kHotJoinBarrierReason;
            }
            return nullptr;
        }
        if (LockstepNet_TakeResync()) {
            SaveSync_OnResyncAnnounced();
            return kResyncReason;
        }

        const char* desync = LockstepNet_Desync();
        if (desync[0]) {
            if (!reportedDesync) {
                reportedDesync = true;
                g_desyncSince = GetTickCount64();
                SaveStatus("[LOCKSTEP] %s", desync);
            }
            if (!TwoStates_IsActive()) {
                LockstepNet_SendClientLogs("DESYNC");
                DiagLog_Flush();
                NetworkSleepCancelableMs(300u, &g_disconnectRequested);
                return FormatClientEvictedDesyncReason(desync);
            }
        }

        const ULONGLONG now = GetTickCount64();
        if (now - lastPing >= 1000ULL) {
            LockstepNet_Ping();
            lastPing = now;
        }
        const ULONGLONG silenceMs = LockstepNet_MsSinceReceived();
        if (silenceMs < 2000ULL) {
            silenceWarned = false;
        } else if (!silenceWarned && silenceMs >= LOCKSTEP_SILENCE_WARN_MS) {
            silenceWarned = true;
            LogLockstepTransportDiag("silence_warn", "client", nullptr, silenceMs, silenceLimitMs);
        }
        if (silenceMs > silenceLimitMs) {
            LogLockstepTransportDiag("disconnect_diag", "client", "silence_timeout", silenceMs, silenceLimitMs);
            return Tr("хост не отвечает (потеряна связь или закрыта игра)",
                      "host stopped responding (connection lost or closed)");
        }
        NetworkSleepCancelableMs(50u, &g_disconnectRequested);
    }

    uint64_t postCloseBarrierTick = 0ULL;
    if (LockstepNet_TakeHotJoinBarrier(&postCloseBarrierTick)) {
        if (ClientPrepareAndSaveAtHotJoinBarrier(postCloseBarrierTick)) {
            return kHotJoinBarrierReason;
        }
        return nullptr;
    }
    if (LockstepNet_TakeResync()) {
        SaveSync_OnResyncAnnounced();
        return kResyncReason;
    }
    if (g_disconnectRequested) return nullptr;

    const char* trailingDesync = LockstepNet_Desync();
    if (trailingDesync[0] && !TwoStates_IsActive()) {
        return FormatClientEvictedDesyncReason(trailingDesync);
    }
    if (!g_resyncing) {
        LogLockstepTransportDiag("disconnect_diag", "client", "conn_closed",
                                 LockstepNet_MsSinceReceived(), silenceLimitMs);
    }
    return Tr("хост закрыл сервер или разорвал соединение", "host closed the server or dropped connection");
}

static void RunHostSession()
{
    if (!NetworkInit()) {
        SetSessionError(Tr("Ошибка инициализации сети (Winsock)", "network init failed"));
        return;
    }

    const uint16_t listenPort = EffectiveSaveSyncPort();
    NetworkHostListener listener = {};
    if (!NetworkHostListen(&listener, listenPort)) {
        SetSessionError(Tr("Не удалось открыть порт %u (возможно, уже занят)",
                           "couldn't listen on port %u (already in use?)"),
                        static_cast<unsigned>(listenPort));
        return;
    }

    bool rejoin = false;
    ULONGLONG resyncWaitStartMs = 0ULL;

    while (!g_disconnectRequested && !g_processShuttingDown.load()) {
        g_lobbyStartRequested.store(false, std::memory_order_release);
        SetState(SESSION_HOST_LISTENING);
        EnsureGamePaused();
        if (g_disconnectRequested || g_processShuttingDown.load()) break;

        HostRefreshPresenceAndLanDiscovery(listenPort);
        if (!rejoin) {
            SaveStatus("[HOST] hosting on port %u (%s, maxPlayers=%d) - waiting in lobby",
                       static_cast<unsigned>(listenPort),
                       SteamP2P_IsAvailable() ? "TCP + LAN + Steam P2P" : "TCP + LAN",
                       TwoStates_GetEffectiveMaxPlayers());
        } else {
            resyncWaitStartMs = GetTickCount64();
        }

        bool launchLobby = false;
        while (!g_disconnectRequested && !g_processShuttingDown.load()) {
            const SOCKET sock = NetworkHostAcceptNext(&listener, 50u, 30000u, &g_disconnectRequested);
            if (sock != INVALID_SOCKET) {
                SpawnIncomingConnectionWorker(sock, false, listenPort);
            }
            PollAndMaintainLobbyReadyPeers(false, listenPort);

            if (ShouldAutoStartWaitingLobby(rejoin)) {
                launchLobby = true;
                break;
            }
            if (rejoin && (GetTickCount64() - resyncWaitStartMs) > RESYNC_REJOIN_TIMEOUT_MS) {
                rejoin = false;
                g_resyncing = false;
                SetSessionError(Tr("Второй игрок не вернулся для пересинхронизации",
                                   "the player didn't come back for the re-sync"));
                SaveStatus("[HOST] the player didn't come back for the re-sync - waiting for a player again");
                HostRefreshPresenceAndLanDiscovery(listenPort);
            }
        }
        if (!launchLobby || g_disconnectRequested || g_processShuttingDown.load()) break;

        g_lobbyStartRequested.store(false, std::memory_order_release);
        g_lockstep = g_lockstepChosen;
        SetSessionError("");

        bool fatalHostError = false;
        const bool joined = HostRunSyncBatch(0ULL, false, rejoin, &fatalHostError);
        rejoin = false;
        g_resyncing = false;
        if (!joined) {
            if (g_disconnectRequested || g_processShuttingDown.load() || fatalHostError) break;
            SaveStatus("[HOST] lobby launch aborted (%s) - returning to waiting lobby",
                       SaveSync_GetLastError());
            continue;
        }

        SetState(SESSION_HOST_IN_GAME);
        HostRefreshPresenceAndLanDiscovery(listenPort);
        int curP = 1, maxP = 2;
        SaveSync_GetPlayerCounts(&curP, &maxP);
        SaveStatus("[HOST] session running (%d/%d players) - paused until resumed", curP, maxP);

        if (TwoStates_GetMode() != COOP_MODE_TWO_STATES) {
            bool liveFatal = false;
            (void)MonitorHostMode0Session(&listener, listenPort, &liveFatal);
            ResetChannels();
            break;
        }

        const char* why = MonitorHostMode1Session(&listener);
        if (!why || g_disconnectRequested) {
            ResetChannels();
            break;
        }
        if (why == kResyncReason) {
            SetState(SESSION_HOST_LISTENING);
            EnsureGamePaused();
            ResetChannels();
            rejoin = true;
            SaveStatus("[HOST] re-syncing - waiting for partner to reconnect");
            continue;
        }
        const char* lastPeer = SaveSync_GetLastPartnerPeer();
        SetState(SESSION_HOST_LISTENING);
        EnsureGamePaused();
        ResetChannels();
        ModSync_OnPartnerDisconnected();
        SetSessionError(Tr("Связь с %s прервана (%s) — игра на паузе, ждём переподключения",
                           "%s disconnected (%s) - game paused, waiting for reconnect"),
                        lastPeer[0] ? lastPeer : "Player 2", why);
        SaveStatus("[HOST] %s left (%s) - waiting for reconnect",
                   lastPeer[0] ? lastPeer : "Player 2", why);
    }

    NetworkHostCloseListener(&listener);
    CancelAndCloseAllHostPeers(3000u);
    SteamP2P_SetHostingPresence(false);
    LanDiscovery_SetHosting(false, listenPort, 0, nullptr, nullptr);
    g_inHotJoinBarrier.store(false, std::memory_order_release);
    g_activeBarrierTick.store(0ULL, std::memory_order_release);
    g_firstHotJoinReadyMs.store(0ULL, std::memory_order_release);
    g_hostManifestRefreshPending.store(false, std::memory_order_release);
    ModSync_EndSession();
    TwoStates_OnSessionEnded();
    g_hadPartnerInSession = false;
    SetLastPartnerPeer("");
    WriteProtectedString(g_cachedPeerIpDisplay, sizeof(g_cachedPeerIpDisplay), "");
    ResetChannels();
    SaveStatus("[HOST] stopped hosting");
}

// ---------------------------------------------------------------------------
// Client Handshake, Toolco Isolation & World Sync
// ---------------------------------------------------------------------------

static void ClientStep(int step, const char* text, int percent = -1)
{
    SyncBlock_SetStep(step, JOIN_STEPS, text, percent);
    SaveStatus("[CLIENT] step %d/%d: %s", step, JOIN_STEPS, text);
}

static bool JoinHostGone(void* sockPtr)
{
    return NetworkPeerGone(*static_cast<SOCKET*>(sockPtr));
}

static bool ClientSendDeltaManifestFromDir(SOCKET sock, const char* backupDir, bool setSessionErr)
{
    std::vector<uint8_t> manifestBytes;
    if (g_skipDeltaManifestOnce.load(std::memory_order_acquire)) {
        std::error_code ec;
        const bool dirExists = (backupDir != nullptr && backupDir[0] != '\0' &&
                                std::filesystem::exists(std::filesystem::path(backupDir), ec) && !ec);
        Logf("republicmp  [SAVE_DELTA] client: skipping delta manifest after prior unpack failure (forcing full ZIP)");
        Logf("republicmp  [SAVE_DELTA] manifest_build role=CLIENT reason=prior_fail dirExists=%d files=0 skippedUnreadable=0 blocks=0 bytes=0 ms=0",
             dirExists ? 1 : 0);
    } else {
        if (!SaveDelta_BuildManifest(backupDir ? backupDir : "", manifestBytes, &g_disconnectRequested)) {
            return false;
        }
        if (manifestBytes.size() > SAVE_DELTA_MAX_MANIFEST) {
            manifestBytes.clear();
        }
    }
    if (g_disconnectRequested) return false;
    const uint32_t manifestLen = static_cast<uint32_t>(manifestBytes.size());
    if (!NetworkSendExact(sock, &manifestLen, sizeof(manifestLen)) ||
        (manifestLen > 0 && !NetworkSendExact(sock, manifestBytes.data(), manifestLen))) {
        if (setSessionErr) {
            SetSessionError(Tr("Соединение с хостом прервалось при передаче метаданных сохранения",
                               "the host dropped during save delta manifest exchange"));
        }
        return false;
    }
    Logf("republicmp  [SAVE_DELTA] client: sent manifest bytes=%u", static_cast<unsigned>(manifestLen));
    return true;
}

static bool ClientSendDeltaManifest(SOCKET sock)
{
    char backupDir[MAX_PATH] = {};
    const bool haveDir = GetGameSaveDir(backupDir, sizeof(backupDir), "coop_client_backup");
    return ClientSendDeltaManifestFromDir(sock, haveDir ? backupDir : "", true);
}

static bool ClientPerformHandshake(SOCKET sock, bool rejoin, bool fromHostLost,
                                   bool hotJoinBarrier, SessionWelcomeV74* outWelcome)
{
    if (!outWelcome) return false;

    uint8_t helloFlags = SESSION_HELLO_FLAG_NONE;
    if (hotJoinBarrier) helloFlags |= SESSION_HELLO_FLAG_HOTJOIN_BARRIER;
    if (rejoin || fromHostLost) helloFlags |= SESSION_HELLO_FLAG_RECONNECT;

    const int prevAssigned = g_clientCtx.assignedSlot.load(std::memory_order_acquire);
    const uint8_t reqSlot = ((rejoin || fromHostLost || hotJoinBarrier) &&
                             prevAssigned >= 2 && prevAssigned <= LOCKSTEP_MAX_PLAYERS)
        ? static_cast<uint8_t>(prevAssigned)
        : 0u;

    SessionHelloV74 mine = {};
    MakeHelloV74(&mine, reqSlot, helloFlags);
    if (!NetworkSendExact(sock, &mine, sizeof(mine)) ||
        !NetworkRecvExact(sock, outWelcome, sizeof(*outWelcome), &g_disconnectRequested)) {
        SetSessionError(Tr("Соединение с хостом прервалось при проверке версий",
                           "the host dropped during the version check"));
        return false;
    }
    outWelcome->hostPlayerName[sizeof(outWelcome->hostPlayerName) - 1] = '\0';
    outWelcome->rejectReason[sizeof(outWelcome->rejectReason) - 1] = '\0';

    char why[256] = {};
    if (!HelloHeaderMatches(outWelcome->magic, outWelcome->protocol,
                            outWelcome->version, outWelcome->dllCrc, why, sizeof(why))) {
        SetSessionError(Tr("Вход отклонён: %s", "join refused: %s"), why);
        SaveStatus("[CLIENT] join refused: %s", why);
        return false;
    }
    if (outWelcome->accepted == 0u) {
        const char* rej = outWelcome->rejectReason[0]
            ? outWelcome->rejectReason
            : Tr("сервер отклонил подключение", "server rejected connection");
        SetSessionError(Tr("Вход отклонён: %s", "join refused: %s"), rej);
        SaveStatus("[CLIENT] join refused: %s", rej);
        return false;
    }

    const int assignedSlot = (outWelcome->assignedPlayerSlot >= 2u &&
                              outWelcome->assignedPlayerSlot <= static_cast<uint8_t>(LOCKSTEP_MAX_PLAYERS))
        ? static_cast<int>(outWelcome->assignedPlayerSlot)
        : 2;
    g_clientCtx.assignedSlot.store(assignedSlot, std::memory_order_release);
    g_clientCtx.welcomeCurPlayers.store(outWelcome->curPlayers, std::memory_order_release);
    g_clientCtx.welcomeMaxPlayers.store(outWelcome->maxPlayers, std::memory_order_release);
    TwoStates_SetLocalPlayerSlotHint(assignedSlot);

    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    g_clientCtx.hostSteamId = outWelcome->hostSteamId;
    strncpy_s(g_clientCtx.hostPlayerName, sizeof(g_clientCtx.hostPlayerName),
              outWelcome->hostPlayerName, _TRUNCATE);
    LeaveCriticalSection(&g_peersLock);
    if (outWelcome->hostPlayerName[0]) {
        SetLastPartnerPeer(outWelcome->hostPlayerName);
    }

    g_lockstep = (outWelcome->lockstep != 0);
    LockstepNet_SetSpeedControlMode(static_cast<int>(outWelcome->speedControlMode));

    if (outWelcome->joinPhase == SESSION_JOIN_HOTJOIN_BARRIER) {
        if (outWelcome->dlcMaskLocked != 0u) {
            ModSync_LockSessionDlcMask(outWelcome->effectiveCommonDlcMask);
            InterlockedExchange(&g_sessionDlcsValid, 1);
        }
        return ClientSendDeltaManifest(sock);
    }

    SessionDlcs myDlcs = {}, theirDlcs = {};
    MakeDlcs(&myDlcs);
    g_clientCtx.localDlcMask.store(SaveSync_GetDlcMask(myDlcs.list), std::memory_order_release);
    if (!NetworkRecvExact(sock, &theirDlcs, sizeof(theirDlcs), &g_disconnectRequested) ||
        memcmp(theirDlcs.magic, "RPMPDLC", 8) != 0 ||
        !NetworkSendExact(sock, &myDlcs, sizeof(myDlcs))) {
        SetSessionError(Tr("Соединение с хостом прервалось при проверке DLC",
                           "the host dropped during the DLC check"));
        return false;
    }

    char hostPeerDlcs[sizeof(theirDlcs.list) + 1] = {};
    memcpy(hostPeerDlcs, theirDlcs.list, sizeof(theirDlcs.list));
    const uint32_t hostOwnedMask = SaveSync_GetDlcMask(hostPeerDlcs);
    ModSync_SetHostDlcMask(hostOwnedMask);

    char dlcWhy[512] = {};
    if (outWelcome->dlcMaskLocked != 0u) {
        const uint32_t myMask = g_clientCtx.localDlcMask.load(std::memory_order_acquire);
        if (!VerifyHotJoinLockedDlcs(myMask, outWelcome->effectiveCommonDlcMask, dlcWhy, sizeof(dlcWhy))) {
            SetSessionError(Tr("Вход отклонён: %s", "join refused: %s"), dlcWhy);
            SaveStatus("[CLIENT] join refused: %s", dlcWhy);
            return false;
        }
        ModSync_LockSessionDlcMasks(hostOwnedMask, outWelcome->effectiveCommonDlcMask);
        InterlockedExchange(&g_sessionDlcsValid, 1);
    } else if (!DlcsMatch(myDlcs, theirDlcs, false, dlcWhy, sizeof(dlcWhy))) {
        SetSessionError(Tr("Вход отклонён: %s", "join refused: %s"), dlcWhy);
        SaveStatus("[CLIENT] join refused: %s", dlcWhy);
        return false;
    }

    ClientStep(1, Tr("Синхронизация модов Мастерской Steam", "Synchronizing Steam Workshop mods"), 0);
    SessionMsg modMsg = {};
    if (!WaitForJoinControlMsgEx(sock, MSG_MOD_SYNC, MSG_MOD_SYNC, false,
                                 Tr("Соединение с хостом прервалось при проверке модов",
                                    "the host dropped during the mod check"),
                                 Tr("Вход отклонён: %s", "join refused: %s"),
                                 "%s", 0, &modMsg, true)) {
        return false;
    }
    char modWhy[256] = {};
    const ModSyncClientResult clientRes = ModSync_ClientHandshake(sock, modWhy, sizeof(modWhy));
    if (clientRes == MOD_SYNC_CLIENT_MISSING) {
        char missingMsg[256] = {};
        _snprintf_s(missingMsg, sizeof(missingMsg), _TRUNCATE,
                    Tr("Требуется загрузка %s модов из Steam Workshop (см. окно загрузки)",
                       "Need to download %s missing mods from Steam Workshop (see download modal)"),
                    modWhy[0] ? modWhy : "N");
        SetSessionError("%s", missingMsg);
        SaveStatus("[CLIENT] %s", missingMsg);
        return false;
    }
    if (clientRes != MOD_SYNC_CLIENT_OK) {
        SetSessionError(Tr("Ошибка синхронизации модов: %s", "mod sync failed: %s"), modWhy);
        SaveStatus("[CLIENT] mod sync failed: %s", modWhy);
        return false;
    }

    ClientStep(1, Tr("Анализ локального сохранения для дельта-передачи...",
                     "Scanning local save for delta transfer..."), -1);
    return ClientSendDeltaManifest(sock);
}

static constexpr size_t kToolcoMaxGroups = 64u;
static constexpr size_t kToolcoMaxOfficesPerGroup = 4096u;
static constexpr int32_t kToolcoMaxBldIndex = 1000000;
static constexpr uint64_t kFnv1aOffset64 = 14695981039346656037ULL;
static constexpr uint64_t kFnv1aPrime64 = 1099511628211ULL;

static void AppendInt32Le(std::vector<uint8_t>* dst, int32_t val)
{
    const uint32_t u = static_cast<uint32_t>(val);
    dst->push_back(static_cast<uint8_t>(u & 0xFFu));
    dst->push_back(static_cast<uint8_t>((u >> 8) & 0xFFu));
    dst->push_back(static_cast<uint8_t>((u >> 16) & 0xFFu));
    dst->push_back(static_cast<uint8_t>((u >> 24) & 0xFFu));
}

static bool ReadToolcoBuildingPtrs(uint64_t vecBegin, uint64_t vecEnd, std::vector<int32_t>* outIds)
{
    outIds->clear();
    if (vecBegin > vecEnd) return false;
    const uint64_t byteSpan = vecEnd - vecBegin;
    if ((byteSpan % sizeof(uint64_t)) != 0u) return false;
    const size_t count = static_cast<size_t>(byteSpan / sizeof(uint64_t));
    if (count == 0u) return true;
    if (count > kToolcoMaxOfficesPerGroup) return false;
    if (!IsPointerLikeX64(vecBegin) || !IsPointerLikeX64(vecEnd - sizeof(uint64_t))) return false;

    outIds->reserve(count);
    for (size_t i = 0; i < count; ++i) {
        uint64_t bldPtr = 0;
        const BYTE* slotAddr = reinterpret_cast<const BYTE*>(static_cast<uintptr_t>(vecBegin + i * sizeof(uint64_t)));
        if (!SafeReadPod(slotAddr, &bldPtr) || !IsPointerLikeX64(bldPtr)) return false;
        int32_t bldIdx = -1;
        if (!SafeReadPod(reinterpret_cast<const BYTE*>(static_cast<uintptr_t>(bldPtr)), &bldIdx)) return false;
        if (bldIdx < 0 || bldIdx >= kToolcoMaxBldIndex) return false;
        outIds->push_back(bldIdx);
    }
    return true;
}

bool SaveSync_SerializeLiveToolco(const BYTE* exeBase, std::vector<uint8_t>* outBytes, size_t* outTotalOffices)
{
    if (outTotalOffices) *outTotalOffices = 0;
    if (!outBytes) return false;
    outBytes->clear();
    if (!exeBase) return false;

    uint64_t toolcoPtr = 0;
    if (!SafeReadPod(exeBase + WORLD_RVA + WORLD_TOOLCO_OFFSET, &toolcoPtr) || !IsPointerLikeX64(toolcoPtr)) {
        return false;
    }

    const BYTE* toolcoBase = reinterpret_cast<const BYTE*>(static_cast<uintptr_t>(toolcoPtr));
    uint64_t activeGroupPtr = 0, groupsBegin = 0, groupsEnd = 0;
    uint64_t activeListBegin = 0, activeListEnd = 0;
    if (!SafeReadPod(toolcoBase + TOOLCO_ACTIVE_GROUP_PTR_OFF, &activeGroupPtr) ||
        !SafeReadPod(toolcoBase + TOOLCO_GROUPS_BEGIN_OFF, &groupsBegin) ||
        !SafeReadPod(toolcoBase + TOOLCO_GROUPS_END_OFF, &groupsEnd) ||
        !SafeReadPod(toolcoBase + TOOLCO_ACTIVE_LIST_BEGIN_OFF, &activeListBegin) ||
        !SafeReadPod(toolcoBase + TOOLCO_ACTIVE_LIST_END_OFF, &activeListEnd)) {
        return false;
    }

    if (groupsBegin > groupsEnd || !IsPointerLikeX64(groupsBegin) || !IsPointerLikeX64(groupsEnd)) {
        return false;
    }
    const uint64_t groupsSpan = groupsEnd - groupsBegin;
    if ((groupsSpan % TOOLCO_GROUP_STRIDE) != 0u) return false;
    const size_t numGroups = static_cast<size_t>(groupsSpan / TOOLCO_GROUP_STRIDE);
    if (numGroups == 0u || numGroups > kToolcoMaxGroups) return false;

    std::vector<uint8_t> buf;
    buf.reserve(1u + numGroups * 16u);
    buf.push_back(static_cast<uint8_t>(numGroups));

    size_t totalOffices = 0;
    std::vector<int32_t> groupIds;
    for (size_t g = 0; g < numGroups; ++g) {
        const uint64_t groupAddr = groupsBegin + static_cast<uint64_t>(g) * TOOLCO_GROUP_STRIDE;
        uint64_t bldsBegin = activeListBegin;
        uint64_t bldsEnd = activeListEnd;
        if (groupAddr != activeGroupPtr) {
            const BYTE* groupBase = reinterpret_cast<const BYTE*>(static_cast<uintptr_t>(groupAddr));
            if (!SafeReadPod(groupBase + TOOLCO_GROUP_BLDS_BEGIN_OFF, &bldsBegin) ||
                !SafeReadPod(groupBase + TOOLCO_GROUP_BLDS_END_OFF, &bldsEnd)) {
                return false;
            }
        }
        if (!ReadToolcoBuildingPtrs(bldsBegin, bldsEnd, &groupIds)) {
            return false;
        }
        AppendInt32Le(&buf, static_cast<int32_t>(groupIds.size()));
        for (int32_t idx : groupIds) {
            AppendInt32Le(&buf, idx);
        }
        totalOffices += groupIds.size();
    }

    *outBytes = std::move(buf);
    if (outTotalOffices) *outTotalOffices = totalOffices;
    return true;
}

static uint64_t Fnv1aMixBytes(uint64_t h, const void* data, size_t len)
{
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= kFnv1aPrime64;
    }
    return h;
}

uint64_t SaveSync_ComputeSaveWorldFingerprint(const char* saveDir)
{
    if (!saveDir || !saveDir[0]) return 0;
    static const char* const kMapFiles[4] = {
        "resourcemap.dds",
        "resourcemap2.dds",
        "quadtree.dta",
        "city_names.txt",
    };

    const std::filesystem::path dir(saveDir);
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec) || ec) return 0;

    uint64_t h = kFnv1aOffset64;
    bool anyFound = false;
    uint8_t headerBuf[4096] = {};

    for (const char* name : kMapFiles) {
        const std::filesystem::path filePath = dir / name;
        if (!std::filesystem::is_regular_file(filePath, ec) || ec) {
            ec.clear();
            continue;
        }
        FILE* fp = nullptr;
        if (_wfopen_s(&fp, filePath.wstring().c_str(), L"rb") != 0 || !fp) continue;
        const uint64_t sz = static_cast<uint64_t>(std::filesystem::file_size(filePath, ec));
        const size_t nRead = fread(headerBuf, 1, sizeof(headerBuf), fp);
        fclose(fp);
        if (ec) {
            ec.clear();
            continue;
        }
        h = Fnv1aMixBytes(h, name, strlen(name) + 1u);
        h = Fnv1aMixBytes(h, &sz, sizeof(sz));
        if (nRead > 0u) {
            h = Fnv1aMixBytes(h, headerBuf, nRead);
        }
        anyFound = true;
    }

    if (!anyFound) return 0;
    return (h != 0) ? h : 1ULL;
}

static bool WriteBytesAtomically(const std::filesystem::path& dstPath, const void* data, size_t size)
{
    if (!data || size == 0) return false;
    std::error_code ec;
    std::filesystem::create_directories(dstPath.parent_path(), ec);
    ec.clear();

    std::filesystem::path tmpPath = dstPath;
    tmpPath += L".tmp";
    FILE* fp = nullptr;
    if (_wfopen_s(&fp, tmpPath.wstring().c_str(), L"wb") != 0 || !fp) return false;
    const size_t written = fwrite(data, 1, size, fp);
    const int flushRc = fflush(fp);
    const int closeRc = fclose(fp);
    if (written != size || flushRc != 0 || closeRc != 0) {
        std::filesystem::remove(tmpPath, ec);
        return false;
    }
    if (!MoveFileExW(tmpPath.wstring().c_str(), dstPath.wstring().c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::filesystem::remove(dstPath, ec);
        ec.clear();
        std::filesystem::rename(tmpPath, dstPath, ec);
        if (ec) {
            std::filesystem::remove(tmpPath, ec);
            return false;
        }
    }
    return true;
}

static std::filesystem::path GetToolcoCacheFilePath(uint64_t fp)
{
    if (fp == 0) return std::filesystem::path();
    char cacheDir[MAX_PATH] = {};
    if (!GetGameSaveDir(cacheDir, sizeof(cacheDir), "coop_client_toolco_cache")) {
        return std::filesystem::path();
    }
    char nameBuf[32] = {};
    _snprintf_s(nameBuf, sizeof(nameBuf), _TRUNCATE, "%016llx.bin", static_cast<unsigned long long>(fp));
    return std::filesystem::path(cacheDir) / nameBuf;
}

static bool PersistToolcoBytesToBackupAndCache(const std::vector<uint8_t>& bytes, uint64_t fp, size_t totalOffices)
{
    if (bytes.empty()) return false;
    bool anyWritten = false;
    char backupDir[MAX_PATH] = {};
    if (GetGameSaveDir(backupDir, sizeof(backupDir), "coop_client_backup")) {
        if (WriteBytesAtomically(std::filesystem::path(backupDir) / "toolco.bin", bytes.data(), bytes.size())) {
            anyWritten = true;
        }
    }
    if (fp != 0) {
        const std::filesystem::path cacheFile = GetToolcoCacheFilePath(fp);
        if (!cacheFile.empty() && WriteBytesAtomically(cacheFile, bytes.data(), bytes.size())) {
            anyWritten = true;
        }
    }
    if (H && H->log && anyWritten) {
        Logf("republicmp  CLIENT_SETTINGS: captured live client toolco.bin (groups=%u offices=%zu bytes=%zu fp=%016llx)",
             static_cast<unsigned>(bytes[0]), totalOffices, bytes.size(), static_cast<unsigned long long>(fp));
    }
    return anyWritten;
}

bool SaveSync_PersistClientToolcoSnapshot(const BYTE* exeBase, const char* worldDirForFingerprint)
{
    std::vector<uint8_t> bytes;
    size_t totalOffices = 0;
    if (!SaveSync_SerializeLiveToolco(exeBase, &bytes, &totalOffices)) return false;

    uint64_t fp = 0;
    if (worldDirForFingerprint && worldDirForFingerprint[0]) {
        fp = SaveSync_ComputeSaveWorldFingerprint(worldDirForFingerprint);
        if (fp != 0) {
            g_activeClientWorldFingerprint.store(fp, std::memory_order_release);
        }
    } else {
        fp = g_activeClientWorldFingerprint.load(std::memory_order_acquire);
    }
    return PersistToolcoBytesToBackupAndCache(bytes, fp, totalOffices);
}

void SaveSync_SetActiveClientWorldFingerprintForTest(uint64_t fp)
{
    g_activeClientWorldFingerprint.store(fp, std::memory_order_release);
}

uint64_t SaveSync_GetActiveClientWorldFingerprintForTest()
{
    return g_activeClientWorldFingerprint.load(std::memory_order_acquire);
}

static bool CopyToolcoIfExists(const std::filesystem::path& src, const std::filesystem::path& dst)
{
    if (src.empty()) return false;
    std::error_code ec;
    if (!std::filesystem::exists(src, ec) || ec) return false;
    std::filesystem::copy_file(src, dst, std::filesystem::copy_options::overwrite_existing, ec);
    return !ec;
}

static void SaveSync_IsolateClientSettings(const char* destDir, bool rejoin,
                                           bool fromHostLostReconnect = false,
                                           const BYTE* exeBaseOverride = nullptr)
{
    if (!destDir || !destDir[0]) return;
    std::error_code ec;
    const std::filesystem::path dir(destDir);

    const std::filesystem::path winBin = dir / "windows.bin";
    if (std::filesystem::exists(winBin, ec)) {
        std::filesystem::remove(winBin, ec);
        if (H && H->log) {
            Logf("republicmp  CLIENT_SETTINGS: removed host windows.bin from incoming save (rejoin=%d reconnect=%d)",
                 rejoin ? 1 : 0, fromHostLostReconnect ? 1 : 0);
        }
    }

    const uint64_t incomingFp = SaveSync_ComputeSaveWorldFingerprint(destDir);
    if (incomingFp != 0) {
        g_activeClientWorldFingerprint.store(incomingFp, std::memory_order_release);
    }
    const uint64_t effectiveFp = (incomingFp != 0)
        ? incomingFp
        : g_activeClientWorldFingerprint.load(std::memory_order_acquire);

    const std::filesystem::path toolcoBin = dir / "toolco.bin";
    ec.clear();
    if (std::filesystem::exists(toolcoBin, ec)) {
        std::filesystem::remove(toolcoBin, ec);
    }

    const std::filesystem::path worldCacheFile = GetToolcoCacheFilePath(incomingFp);
    if (rejoin || fromHostLostReconnect) {
        const BYTE* liveExe = exeBaseOverride
            ? exeBaseOverride
            : ((g_exeBase && SaveSync_IsWorldLoaded()) ? g_exeBase : nullptr);
        std::vector<uint8_t> liveBytes;
        size_t totalOffices = 0;
        if (liveExe && SaveSync_SerializeLiveToolco(liveExe, &liveBytes, &totalOffices) &&
            WriteBytesAtomically(toolcoBin, liveBytes.data(), liveBytes.size())) {
            PersistToolcoBytesToBackupAndCache(liveBytes, effectiveFp, totalOffices);
            return;
        }
        char backupDir[MAX_PATH] = {};
        if (GetGameSaveDir(backupDir, sizeof(backupDir), "coop_client_backup") &&
            CopyToolcoIfExists(std::filesystem::path(backupDir) / "toolco.bin", toolcoBin)) {
            if (H && H->log) {
                Logf("republicmp  CLIENT_SETTINGS: restored client toolco.bin from backup on %s",
                     rejoin ? "resync" : "reconnect");
            }
            return;
        }
        if (CopyToolcoIfExists(worldCacheFile, toolcoBin) && H && H->log) {
            Logf("republicmp  CLIENT_SETTINGS: restored client toolco.bin from world cache on %s (fp=%016llx)",
                 rejoin ? "resync" : "reconnect", static_cast<unsigned long long>(incomingFp));
        }
        return;
    }

    if (CopyToolcoIfExists(worldCacheFile, toolcoBin)) {
        if (H && H->log) {
            Logf("republicmp  CLIENT_SETTINGS: restored client toolco.bin from world cache on join (fp=%016llx)",
                 static_cast<unsigned long long>(incomingFp));
        }
    } else if (H && H->log) {
        Logf("republicmp  CLIENT_SETTINGS: removed host toolco.bin from incoming initial save");
    }
}

static bool SaveSync_PreserveClientBackup(const char* destDir, bool moveDir = false)
{
    const ULONGLONG startTick = GetTickCount64();
    auto countBackupFiles = [](const std::filesystem::path& root, size_t* outFiles, uint64_t* outBytes) {
        size_t files = 0;
        uint64_t bytes = 0;
        std::error_code itEc;
        for (auto it = std::filesystem::recursive_directory_iterator(
                 root, std::filesystem::directory_options::skip_permission_denied, itEc);
             !itEc && it != std::filesystem::recursive_directory_iterator(); it.increment(itEc)) {
            std::error_code fEc;
            if (it->is_regular_file(fEc) && !fEc) {
                ++files;
                const uintmax_t sz = it->file_size(fEc);
                if (!fEc) bytes += static_cast<uint64_t>(sz);
            }
        }
        *outFiles = files;
        *outBytes = bytes;
    };

    auto logPreserved = [&](size_t files, uint64_t bytes, bool ok) {
        if (H && H->log) {
            Logf("republicmp  [SAVE_SYNC] backup_preserved files=%zu bytes=%llu ms=%llu ok=%d",
                 files, static_cast<unsigned long long>(bytes),
                 static_cast<unsigned long long>(GetTickCount64() - startTick),
                 ok ? 1 : 0);
        }
    };

    if (!destDir || !destDir[0]) {
        logPreserved(0u, 0ULL, false);
        return false;
    }
    char backupDir[MAX_PATH] = {};
    if (!GetGameSaveDir(backupDir, sizeof(backupDir), "coop_client_backup")) {
        logPreserved(0u, 0ULL, false);
        return false;
    }

    std::error_code ec;
    const std::filesystem::path src(destDir);
    const std::filesystem::path dst(backupDir);
    std::error_code eqEc;
    if (std::filesystem::exists(dst, eqEc) && std::filesystem::equivalent(src, dst, eqEc)) {
        size_t files = 0;
        uint64_t bytes = 0;
        countBackupFiles(dst, &files, &bytes);
        g_skipDeltaManifestOnce.store(false, std::memory_order_release);
        logPreserved(files, bytes, true);
        return true;
    }
    std::filesystem::remove_all(dst, ec);
    ec.clear();
    bool moved = false;
    if (moveDir) {
        std::filesystem::create_directories(dst.parent_path(), ec);
        ec.clear();
        std::filesystem::rename(src, dst, ec);
        moved = !ec;
        if (ec) ec.clear();
    }
    if (!moved) {
        std::filesystem::create_directories(dst, ec);
        std::filesystem::copy(src, dst,
                              std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing,
                              ec);
    }
    if (moved || !ec) {
        size_t files = 0;
        uint64_t bytes = 0;
        countBackupFiles(dst, &files, &bytes);
        g_skipDeltaManifestOnce.store(false, std::memory_order_release);
        if (H && H->log) {
            Logf("republicmp  SAVE_SYNC: client backup copy preserved at [%s] (mode=%s)",
                 backupDir, moved ? "rename" : "copy");
        }
        logPreserved(files, bytes, true);
        return true;
    }
    if (H && H->log) {
        Logf("republicmp  SAVE_SYNC: warning: failed to preserve client backup copy: %s", ec.message().c_str());
    }
    logPreserved(0u, 0ULL, false);
    return false;
}

void SaveSync_IsolateClientSettingsForTest(const char* destDir, bool rejoin)
{
    SaveSync_IsolateClientSettings(destDir, rejoin, false, nullptr);
}

void SaveSync_IsolateClientSettingsForTestEx(const char* destDir, bool rejoin, bool fromHostLostReconnect,
                                             const BYTE* exeBase)
{
    SaveSync_IsolateClientSettings(destDir, rejoin, fromHostLostReconnect, exeBase);
}

bool SaveSync_PreserveClientBackupForTest(const char* destDir, bool moveDir)
{
    return SaveSync_PreserveClientBackup(destDir, moveDir);
}

void SaveSync_FormatDisplayTarget(const char* rawTarget, unsigned short defaultPort,
                                  char* outDisplay, size_t outCap, bool* outIsSteam)
{
    if (outIsSteam) *outIsSteam = false;
    if (!outDisplay || outCap == 0) return;
    outDisplay[0] = '\0';

    char normHost[128] = {};
    uint16_t parsedPort = 0;
    if (NetworkNormalizeTargetAddress(rawTarget, normHost, sizeof(normHost), &parsedPort) && normHost[0]) {
        const uint64_t sid = SteamP2P_ParseTargetSteamId(normHost);
        if (sid != 0) {
            if (outIsSteam) *outIsSteam = true;
            _snprintf_s(outDisplay, outCap, _TRUNCATE, "steam:%llu", static_cast<unsigned long long>(sid));
            return;
        }
        const unsigned short effPort = (parsedPort != 0) ? parsedPort : defaultPort;
        _snprintf_s(outDisplay, outCap, _TRUNCATE, "%s:%u", normHost, static_cast<unsigned>(effPort));
        return;
    }

    strncpy_s(outDisplay, outCap, rawTarget ? rawTarget : "", _TRUNCATE);
}

static SOCKET ClientConnectJoinSocket(bool retryConnect)
{
    ClientStep(1, Tr("Подключение к серверу — проверка версий", "Connecting to the host - checking versions"));
    if (!NetworkInit()) {
        SetSessionError(Tr("Ошибка инициализации сети", "network init failed"));
        return INVALID_SOCKET;
    }
    char targetCopy[64] = {};
    ReadProtectedString(g_targetIp, targetCopy, sizeof(targetCopy));

    const uint16_t defaultPort = EffectiveSaveSyncPort();
    const ULONGLONG connectStart = GetTickCount64();
    SOCKET sock = INVALID_SOCKET;
    for (;;) {
        sock = NetworkConnect(targetCopy, defaultPort, 30000, 0, &g_disconnectRequested);
        if (sock != INVALID_SOCKET || !retryConnect || g_disconnectRequested) break;
        if (GetTickCount64() - connectStart > RESYNC_REJOIN_TIMEOUT_MS) break;
        Sleep(RESYNC_RETRY_MS);
    }
    if (sock == INVALID_SOCKET && !g_disconnectRequested) {
        char dispTarget[96] = {};
        bool isSteamTarget = false;
        SaveSync_FormatDisplayTarget(targetCopy, defaultPort, dispTarget, sizeof(dispTarget), &isSteamTarget);
        if (isSteamTarget && !SteamP2P_IsAvailable()) {
            SetSessionError(Tr("Steam не в сети — не удалось подключиться к %s. Используйте LAN IP хоста",
                               "Steam is offline — couldn't reach %s. Use the host's LAN IP instead"),
                            dispTarget);
        } else {
            SetSessionError(Tr("Не удалось подключиться к %s — проверьте, что хост уже открыл сервер",
                               "couldn't reach %s - is the host hosting (and not full)?"),
                            dispTarget);
        }
    }
    return sock;
}

static bool ClientApplyDeltaZipWithLogging(const char* zipPath, const char* backupDir,
                                           const char* destDir, SaveDeltaStats* outStats,
                                           ZipProgressFn onProgress, void* userData,
                                           volatile bool* cancelFlag)
{
    SaveDeltaStats deltaStats = {};
    const bool unzippedOk = SaveDelta_ApplyZip(zipPath, backupDir, destDir,
                                               &deltaStats, onProgress, userData, cancelFlag);
    if (outStats != nullptr) *outStats = deltaStats;
    const bool cancelled = (cancelFlag != nullptr && *cancelFlag);
    if (!unzippedOk) {
        const bool armSkip = !cancelled;
        if (armSkip) {
            g_skipDeltaManifestOnce.store(true, std::memory_order_release);
        }
        const char* errTok = !deltaStats.errorCode.empty()
            ? deltaStats.errorCode.c_str()
            : (cancelled ? "cancelled" : "reconstruct");
        SaveStatus("[SAVE_DELTA] client: used=%d verified=0 raw=%llu archive=%llu reused=%llu files=%u (skipped=%u patched=%u full=%u) applyMs=%llu err=%s failFile=[%s]",
                   deltaStats.usedDelta ? 1 : 0,
                   static_cast<unsigned long long>(deltaStats.rawBytes),
                   static_cast<unsigned long long>(deltaStats.archiveBytes),
                   static_cast<unsigned long long>(deltaStats.reusedBytes),
                   deltaStats.totalFiles, deltaStats.skippedFiles,
                   deltaStats.patchedFiles, deltaStats.fullFiles,
                   static_cast<unsigned long long>(deltaStats.elapsedMs),
                   errTok, deltaStats.failFile.c_str());
        if (armSkip) {
            Logf("republicmp  [SAVE_DELTA] client unpack failed (err=%s failFile=[%s]) -> skipManifestArmed=1",
                 errTok, deltaStats.failFile.c_str());
        }
        if (deltaStats.errorCode != "same_dir") {
            std::error_code rmEc;
            std::filesystem::remove_all(destDir, rmEc);
        }
        return false;
    }
    SaveStatus("[SAVE_DELTA] client: used=%d verified=1 raw=%llu archive=%llu reused=%llu files=%u (skipped=%u patched=%u full=%u) applyMs=%llu err=none failFile=[]",
               deltaStats.usedDelta ? 1 : 0,
               static_cast<unsigned long long>(deltaStats.rawBytes),
               static_cast<unsigned long long>(deltaStats.archiveBytes),
               static_cast<unsigned long long>(deltaStats.reusedBytes),
               deltaStats.totalFiles, deltaStats.skippedFiles,
               deltaStats.patchedFiles, deltaStats.fullFiles,
               static_cast<unsigned long long>(deltaStats.elapsedMs));
    return true;
}

static bool ClientReceiveAndUnpackWorld(SOCKET sock, const char* zipPath, const char* destDir, bool rejoin)
{
    const bool isSteam = SteamP2P_IsSteamSocket(sock);
    LARGE_INTEGER qpcFreq = {}, qpcStart = {}, qpcEnd = {};
    QueryPerformanceFrequency(&qpcFreq);
    bool recvOk = false;
    {
        SaveTransferGuard transferGuard;
        AckPacedTransferGuard ackGuard;
        ClientStep(4, Tr("Приём мира от хоста", "Receiving the world"), 0);
        ProgressCtx recvCtx = {};
        recvCtx.relaySock = INVALID_SOCKET;
        recvCtx.step = 4;
        recvCtx.text = Tr("приём мира", "receiving the world");
        recvCtx.meter = &g_clientCtx.transferMeter;
        recvCtx.updateSyncBlock = true;

        g_clientCtx.transferTotalBytes = 0;
        SaveSync_SpeedMeterReset(&g_clientCtx.transferMeter, GetTickCount64());
        QueryPerformanceCounter(&qpcStart);
        recvOk = NetworkReceiveFileAckPaced(sock, zipPath, NetworkProgressCb, &recvCtx, &g_disconnectRequested);
        QueryPerformanceCounter(&qpcEnd);
    }
    if (!recvOk) {
        LogSaveSyncTransferDone("CLIENT", rejoin, false, isSteam, 0ULL, qpcStart, qpcEnd, qpcFreq, false);
        SetSessionError(Tr("Ошибка приёма мира — соединение потеряно", "receiving the world failed - connection lost"));
        return false;
    }
    const uint64_t recvBytes = GetFileSize64(zipPath);

    ClientStep(5, Tr("Распаковка мира", "Unpacking"), 0);
    SendMsg(sock, MSG_STEP, 5, 0, Tr("распаковка мира", "unpacking"));
    {
        std::error_code rmEc;
        std::filesystem::remove_all(destDir, rmEc);
    }
    ProgressCtx unpackCtx = {};
    unpackCtx.relaySock = sock;
    unpackCtx.step = 5;
    unpackCtx.text = Tr("распаковка мира", "unpacking");
    unpackCtx.lastRelayed = -100;
    unpackCtx.meter = &g_clientCtx.transferMeter;
    unpackCtx.updateSyncBlock = true;

    char backupDir[MAX_PATH] = {};
    (void)GetGameSaveDir(backupDir, sizeof(backupDir), "coop_client_backup");
    SaveDeltaStats deltaStats = {};
    const bool unzippedOk = ClientApplyDeltaZipWithLogging(zipPath, backupDir, destDir, &deltaStats,
                                                           ZipProgressCb, &unpackCtx, &g_disconnectRequested);
    DeleteFileA(zipPath);
    LogSaveSyncTransferDone("CLIENT", rejoin, deltaStats.usedDelta, isSteam, recvBytes,
                            qpcStart, qpcEnd, qpcFreq, true);
    if (!unzippedOk) {
        if (!g_disconnectRequested) {
            SetSessionError(Tr("Ошибка распаковки мира", "unpacking the world failed"));
        }
        SendMsg(sock, MSG_ABORT, 0, -1, g_disconnectRequested ? "the player cancelled" : "unpacking failed");
        return false;
    }
    if (g_disconnectRequested) {
        std::error_code rmEc;
        std::filesystem::remove_all(destDir, rmEc);
        SendMsg(sock, MSG_ABORT, 0, -1, "the player cancelled");
        return false;
    }
    return true;
}

static void FinalizeClientStagingAfterLoad(const char* destDir, bool keepSidecarsForLiveWorld)
{
    const bool backupOk = SaveSync_PreserveClientBackup(destDir, true);
    if (!keepSidecarsForLiveWorld) {
        std::error_code rmEc;
        std::filesystem::remove_all(destDir, rmEc);
        return;
    }
    const bool includeModContext = (GetModuleHandleA("frontline.dll") != nullptr);
    if (backupOk) {
        std::error_code rmEc;
        std::filesystem::remove_all(destDir, rmEc);
        char backupDir[MAX_PATH] = {};
        if (GetGameSaveDir(backupDir, sizeof(backupDir), "coop_client_backup")) {
            const size_t restored = SaveSync_RestoreModSidecarsFromBackup(backupDir, destDir, includeModContext);
            if (restored > 0u) {
                Logf("republicmp  [SAVE_SYNC] client_staging_sidecars_restored dir=[%s] files=%zu context=%d",
                     destDir, restored, includeModContext ? 1 : 0);
            }
        }
    } else {
        (void)SaveSync_PruneStagingKeepModSidecars(destDir, includeModContext);
    }
}

static void ApplyPostLoadClientWorldSettings(BYTE* exeBase, int twoStatesMode, bool preserveClientUi,
                                             const BuildMode* preResyncBuildMode,
                                             BYTE preResyncAutoPopulate,
                                             BYTE preResyncAutoSearchOffices,
                                             bool rejoin)
{
    if (twoStatesMode != COOP_MODE_TWO_STATES) {
        Logf("republicmp  CLIENT_SETTINGS: preserved authoritative host BuildMode, autoPopulate & autoSearchOffices in One-State mode (%s)",
             preserveClientUi ? (rejoin ? "resync" : "reconnect") : "initial_join");
        return;
    }
    if (preserveClientUi) {
        if (preResyncBuildMode) {
            BuildMode_WriteToBase(exeBase, *preResyncBuildMode);
        }
        if (exeBase) {
            (void)SafeWritePod(exeBase + WORLD_RVA + 0xB30u, preResyncAutoPopulate);
            (void)SafeWritePod(exeBase + WORLD_RVA + WORLD_AUTO_SEARCH_OFFICES_OFFSET, preResyncAutoSearchOffices);
        }
        Logf("republicmp  CLIENT_SETTINGS: restored client BuildMode, autoPopulate=%u & autoSearchOffices=%u after %s",
             static_cast<unsigned>(preResyncAutoPopulate),
             static_cast<unsigned>(preResyncAutoSearchOffices),
             rejoin ? "resync" : "reconnect");
        return;
    }
    BuildMode defMode = { 0, 0, 0, 0 };
    BuildMode_WriteToBase(exeBase, defMode);
}

void SaveSync_ApplyPostLoadClientWorldSettingsForTest(unsigned char* exeBase, int twoStatesMode,
                                                      bool preserveClientUi, const int buildModeWords[4],
                                                      unsigned char preResyncAutoPopulate,
                                                      unsigned char preResyncAutoSearchOffices,
                                                      bool rejoin)
{
    BuildMode preMode = {};
    if (buildModeWords) {
        preMode.rub = buildModeWords[0];
        preMode.usd = buildModeWords[1];
        preMode.b00 = buildModeWords[2];
        preMode.b04 = buildModeWords[3];
    }
    ApplyPostLoadClientWorldSettings(exeBase, twoStatesMode, preserveClientUi, &preMode,
                                     preResyncAutoPopulate, preResyncAutoSearchOffices, rejoin);
}

static void CapturePreResyncClientWorldUiState(bool preserveClientUi, bool hotJoinBarrier,
                                               int twoStatesMode, BuildMode* outBuildMode,
                                               BYTE* outAutoPopulate, BYTE* outAutoSearchOffices)
{
    if (!preserveClientUi) return;
    if (!hotJoinBarrier) {
        TwoStates_CapturePreResyncCamera();
    }
    if (twoStatesMode != COOP_MODE_TWO_STATES) return;
    *outBuildMode = BuildMode_Read();
    if (g_exeBase) {
        (void)SafeReadPod(g_exeBase + WORLD_RVA + 0xB30u, outAutoPopulate);
        (void)SafeReadPod(g_exeBase + WORLD_RVA + WORLD_AUTO_SEARCH_OFFICES_OFFSET, outAutoSearchOffices);
    }
}

static void ReportAndCleanupFailedClientWorldLoad(SOCKET sock)
{
    if (g_disconnectRequested) {
        SendMsg(sock, MSG_ABORT, 0, -1, "the player cancelled while loading");
    } else if (JoinHostGone(&sock)) {
        SetSessionError(Tr("Хост отключился во время загрузки мира",
                           "the host dropped while the world was loading"));
    } else {
        SendMsg(sock, MSG_ABORT, 0, -1, "client world load failed");
        SetSessionError(Tr("Не удалось загрузить общий мир", "loading the shared world failed"));
    }
    if (g_lockstep) {
        Determinism_EndSession();
        TwoStates_OnSessionEnded();
    }
}

static bool ClientPrepareAndLoadWorld(SOCKET sock, const SessionWelcomeV74& welcome,
                                      uint64_t joinTick, const char* destDir,
                                      bool rejoin, bool fromHostLostReconnect, bool hotJoinBarrier)
{
    const bool reconnectWithWorld = fromHostLostReconnect && SaveSync_IsWorldLoaded();
    const bool preserveClientUi = rejoin || hotJoinBarrier || reconnectWithWorld;
    SaveSync_IsolateClientSettings(destDir, rejoin || hotJoinBarrier, reconnectWithWorld);
    RoadSync_ClearPlannedSegments();

    BuildMode preResyncBuildMode = {};
    BYTE preResyncAutoPopulate = 0;
    BYTE preResyncAutoSearchOffices = 0;
    CapturePreResyncClientWorldUiState(preserveClientUi, hotJoinBarrier, welcome.twoStatesMode,
                                       &preResyncBuildMode, &preResyncAutoPopulate, &preResyncAutoSearchOffices);

    if (!hotJoinBarrier) {
        const char* logReason = rejoin ? "RESYNC"
                              : (DiagLog_HasPrevCrashOrDesyncLog() ? "PREV_CRASH" : "CLIENT_JOIN");
        SendJoinDiagLogBundleIfEnabled(sock, logReason);
    }
    if (g_exeBase && ModSync_IsSessionDlcMaskLocked()) {
        const uint32_t localMask = g_clientCtx.localDlcMask.load(std::memory_order_acquire);
        const uint32_t lockedMask = ModSync_GetLockedCommonDlcMask();
        (void)ModSync_ApplyLockedCommonDlcMask(g_exeBase, localMask, lockedMask, true);
    }

    ClientStep(6, Tr("Загрузка мира...", "Loading the world"));
    SendMsg(sock, MSG_STEP, 6, -1, Tr("загрузка мира", "loading the world"));
    char receivedSaveName[MAX_PATH] = {};
    _snprintf_s(receivedSaveName, sizeof(receivedSaveName), _TRUNCATE, "%s%s",
                SAVE_SYNC_CLIENT_STAGING_NAME, SAVE_SYNC_RECEIVED_SUFFIX);
    if (g_lockstep) {
        if (!Determinism_BeginSession(false)) {
            SetSessionError(Tr("Слой детерминизма недоступен (см. лог)",
                               "lockstep is not available - see the log (determinism layer)"));
            SendMsg(sock, MSG_ABORT, 0, -1, "lockstep is not available on the player");
            return false;
        }
        Determinism_SetPendingHotJoinTick(joinTick);
        TwoStates_OnSessionJoined(false, welcome.twoStatesMode, welcome.borderHalfWidth,
                                  welcome.expandBorders != 0, welcome.stateRub,
                                  welcome.stateUsd, welcome.borderOrientation);
    }
    LockstepNet_SetSpeedControlMode(ClampCoopSpeedControlMode(static_cast<int>(welcome.speedControlMode)));
    TwoStates_ApplyClientSessionExpandBorders(welcome.expandBorders != 0);
    if (welcome.expandBorders != 0) {
        TwoStates_PatchSaveScriptIni(destDir, 0.0f);
    }

    WorldLoadHeartbeatCtx clientHbCtx = {};
    clientHbCtx.sock = sock;
    clientHbCtx.isHostLoader = false;
    clientHbCtx.checkPeerGone = true;
    clientHbCtx.startTick = GetTickCount64();
    clientHbCtx.lastHeartbeatTick = clientHbCtx.startTick;

    TriggerLoadSave(receivedSaveName);
    const bool loadFinished = WaitForLoadToFinish(
        0, &g_disconnectRequested, &WorldLoadPollAbortAndHeartbeatCb, &clientHbCtx);
    if (loadFinished) {
        WaitForWorldLoadToClear(30000u, &clientHbCtx);
        if (CoopPluginSync_HasSavedStateInDir(destDir)) {
            (void)CoopPluginSync_LoadFromDir(destDir);
        }
    } else if (g_lockstep) {
        Determinism_EndSession();
    }

    const bool ready = loadFinished && (!g_lockstep || Determinism_SessionRunning());
    if (ready) {
        ApplyPostLoadClientWorldSettings(g_exeBase, welcome.twoStatesMode, preserveClientUi,
                                         &preResyncBuildMode, preResyncAutoPopulate,
                                         preResyncAutoSearchOffices, rejoin || hotJoinBarrier);
    }
    FinalizeClientStagingAfterLoad(destDir, ready);
    if (!ready) {
        ReportAndCleanupFailedClientWorldLoad(sock);
        return false;
    }
    return true;
}

static bool ClientFallbackJoinLockstep(SOCKET controlSock)
{
    char targetCopy[64] = {};
    ReadProtectedString(g_targetIp, targetCopy, sizeof(targetCopy));
    char lockstepHost[64] = {};
    if (!NetworkNormalizeTargetAddress(targetCopy, lockstepHost, sizeof(lockstepHost), nullptr) || !lockstepHost[0]) {
        strncpy_s(lockstepHost, sizeof(lockstepHost), targetCopy, _TRUNCATE);
    }

    SyncBlock_SetStep(7, JOIN_STEPS,
                      Tr("Подключение канала Lockstep...", "Connecting Lockstep channel..."),
                      -1);
    const ULONGLONG joinStart = GetTickCount64();
    bool lockstepUp = false;
    bool hostGone = false;
    while (!g_disconnectRequested) {
        const ULONGLONG elapsed = GetTickCount64() - joinStart;
        const DWORD sliceMs = LockstepNet_ComputeJoinAttemptTimeoutMs(LOCKSTEP_CONNECT_TIMEOUT_MS, elapsed);
        if (sliceMs == 0u) break;
        if (LockstepNet_Join(lockstepHost, sliceMs, &g_disconnectRequested)) {
            lockstepUp = true;
            break;
        }
        if (JoinHostGone(&controlSock)) {
            hostGone = true;
            break;
        }
    }
    if (!lockstepUp) {
        if (hostGone) {
            SetSessionError(Tr("Хост отключился во время загрузки общего мира",
                               "the host dropped while loading the shared world"));
        } else if (!g_disconnectRequested) {
            SetSessionError(Tr("Не удалось открыть Lockstep-канал к %s:%d",
                               "couldn't open the lockstep connection to %s:%d"),
                            lockstepHost, LOCKSTEP_PORT);
        }
    }
    return lockstepUp;
}

static bool DetachAndAdoptClientSockIntoLockstep(SOCKET* ioSock, int assignedSlot, uint64_t joinTick)
{
    if (!ioSock || *ioSock == INVALID_SOCKET) return false;
    SOCKET toAdopt = INVALID_SOCKET;
    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    if (!g_disconnectRequested) {
        toAdopt = *ioSock;
        if (g_clientCtx.controlSock == toAdopt) {
            g_clientCtx.controlSock = INVALID_SOCKET;
        }
        *ioSock = INVALID_SOCKET;
    }
    LeaveCriticalSection(&g_peersLock);
    if (toAdopt == INVALID_SOCKET) return false;
    const int effSlot = (assignedSlot >= 2 && assignedSlot <= LOCKSTEP_MAX_PLAYERS) ? assignedSlot : 2;
    return LockstepNet_ClientAdoptHost(effSlot, static_cast<uintptr_t>(toAdopt), joinTick, &g_disconnectRequested);
}

static bool ClientConnectLockstep(SOCKET* ioSock, int assignedSlot, uint64_t joinTick)
{
    if (!ioSock || *ioSock == INVALID_SOCKET) return false;
    if (!Determinism_SessionRunning()) {
        SetSessionError(Tr("Ошибка загрузки общего мира", "loading the shared world failed"));
        SendMsg(*ioSock, MSG_ABORT, 0, -1, "client determinism session inactive");
        TwoStates_OnSessionEnded();
        return false;
    }

    ClientStep(7, Tr("Ожидание загрузки мира у хоста...", "Waiting for the host to load the shared world"));
    bool usePortFallback = false;
    bool lockstepUp = false;
    if (ClientUpgradeSocketForLockstep(*ioSock, LOCKSTEP_CONNECT_TIMEOUT_MS, true, &usePortFallback)) {
        lockstepUp = DetachAndAdoptClientSockIntoLockstep(ioSock, assignedSlot, joinTick);
        if (!lockstepUp && !g_disconnectRequested) {
            SetSessionError(Tr("Не удалось переключить соединение в режим Lockstep",
                               "couldn't activate the lockstep simulation channel"));
        }
    } else if (usePortFallback) {
        lockstepUp = ClientFallbackJoinLockstep(*ioSock);
    }
    if (!lockstepUp) {
        TwoStates_OnSessionEnded();
        return false;
    }
    return true;
}

static bool RunClientJoin(bool rejoin, bool holdPauseOnFailure,
                          bool fromHostLostReconnect, bool hotJoinBarrier)
{
    g_resyncAnnounced = false;
    SyncBlock_SetActive(true, hotJoinBarrier
        ? Tr("Подключение нового игрока — синхронизация мира...", "New player joining — synchronizing world...")
        : (rejoin ? Tr("Повторная синхронизация с хостом...", "Re-syncing with the host")
                  : Tr("Подключение к хосту...", "Connecting to the host")));
    EnsureGamePaused();

    SOCKET sock = INVALID_SOCKET;
    bool joined = false;

    do {
        char saveDir[MAX_PATH] = {};
        if (!GetGameSaveDir(saveDir, sizeof(saveDir), SAVE_SYNC_CLIENT_STAGING_NAME)) {
            SetSessionError(Tr("Не удалось сформировать путь сохранения", "couldn't build the save path"));
            break;
        }
        char zipPath[MAX_PATH] = {};
        _snprintf_s(zipPath, sizeof(zipPath), _TRUNCATE, "%s.republicmp.zip", saveDir);
        char destDir[MAX_PATH] = {};
        _snprintf_s(destDir, sizeof(destDir), _TRUNCATE, "%s%s", saveDir, SAVE_SYNC_RECEIVED_SUFFIX);
        std::error_code parentEc;
        std::filesystem::create_directories(std::filesystem::path(zipPath).parent_path(), parentEc);

        sock = ClientConnectJoinSocket(rejoin || hotJoinBarrier);
        if (sock == INVALID_SOCKET) break;
        SetClientActiveSock(sock);
        if (g_disconnectRequested) break;

        SessionWelcomeV74 welcome = {};
        if (!ClientPerformHandshake(sock, rejoin, fromHostLostReconnect, hotJoinBarrier, &welcome)) break;

        ClientStep(2, (welcome.joinPhase == SESSION_JOIN_LOBBY)
            ? Tr("В лобби ожидания — ждём запуска игры хостом...", "In waiting lobby — waiting for host to start...")
            : Tr("Ожидание хоста — сохранение мира", "Waiting for the host - saving the world"));

        SessionMsg fileFollowsMsg = {};
        if (!WaitForJoinControlMsgEx(
                sock, MSG_FILE_FOLLOWS, MSG_FILE_FOLLOWS, false,
                Tr("Хост отключился во время подготовки мира", "the host dropped while preparing the world"),
                Tr("Хост прервал подключение: %s", "the host gave up: %s"),
                Tr("Ожидание хоста — %s", "Waiting for the host - %s"),
                0, &fileFollowsMsg, true)) {
            break;
        }

        bool hasMetaDlc = false;
        uint32_t metaDlcMask = 0u;
        bool hasMetaTick = false;
        uint64_t metaJoinTick = 0ULL;
        bool hasMetaSpeedMode = false;
        int metaSpeedMode = static_cast<int>(welcome.speedControlMode);
        int assignedSlot = g_clientCtx.assignedSlot.load(std::memory_order_acquire);
        ParseFileFollowsMeta(fileFollowsMsg.text, &hasMetaDlc, &metaDlcMask,
                             &hasMetaTick, &metaJoinTick, &assignedSlot,
                             &hasMetaSpeedMode, &metaSpeedMode);
        if (hasMetaSpeedMode) {
            welcome.speedControlMode = static_cast<uint8_t>(ClampCoopSpeedControlMode(metaSpeedMode));
            LockstepNet_SetSpeedControlMode(static_cast<int>(welcome.speedControlMode));
        }
        if (hasMetaDlc) {
            ModSync_LockSessionDlcMask(metaDlcMask);
            InterlockedExchange(&g_sessionDlcsValid, 1);
        } else if (welcome.dlcMaskLocked != 0u) {
            ModSync_LockSessionDlcMask(welcome.effectiveCommonDlcMask);
            InterlockedExchange(&g_sessionDlcsValid, 1);
        }
        const uint64_t joinTick = hasMetaTick ? metaJoinTick : welcome.hotJoinTick;
        g_clientCtx.assignedSlot.store(assignedSlot, std::memory_order_release);
        TwoStates_SetLocalPlayerSlotHint(assignedSlot);

        if (!ClientReceiveAndUnpackWorld(sock, zipPath, destDir, rejoin || hotJoinBarrier)) break;
        if (!ClientPrepareAndLoadWorld(sock, welcome, joinTick, destDir,
                                       rejoin, fromHostLostReconnect, hotJoinBarrier)) break;
        if (!ClientConnectLockstep(&sock, assignedSlot, joinTick)) break;
        joined = true;
    } while (false);

    ClearAndCloseClientActiveSock(sock);
    g_clientCtx.inHotJoinBarrier.store(false, std::memory_order_release);
    SyncBlock_SetActive(false, nullptr);
    if (!joined && !holdPauseOnFailure) {
        EnsureGameUnpaused();
    }
    return joined;
}

static void RunClientSession()
{
    ClientHostLostInfo priorHostLost = {};
    bool fromHostLost = ConsumeHostLostReconnectSnapshot(&priorHostLost);
    char targetCopy[64] = {};
    ReadProtectedString(g_targetIp, targetCopy, sizeof(targetCopy));
    SetClientHostPeerAddr(targetCopy);

    bool rejoin = false;
    bool hotJoinBarrier = false;

    for (;;) {
        SetState(SESSION_CLIENT_JOINING);
        const bool holdPauseOnFail = SaveSync_ShouldRestoreClientHostLostOnJoinFailure(
            fromHostLost || hotJoinBarrier, SaveSync_IsWorldLoaded(), g_processShuttingDown.load());
        const bool joined = RunClientJoin(rejoin, holdPauseOnFail, fromHostLost, hotJoinBarrier);
        g_resyncing = false;
        if (!joined) {
            const int preservedSpeedMode = LockstepNet_GetSpeedControlMode();
            const bool restoreHostLost = SaveSync_ShouldRestoreClientHostLostOnJoinFailure(
                fromHostLost || hotJoinBarrier, SaveSync_IsWorldLoaded(), g_processShuttingDown.load());
            ModSync_EndSession();
            TwoStates_OnSessionEnded();
            ResetChannels();
            if (restoreHostLost) {
                LockstepNet_SetSpeedControlMode(preservedSpeedMode);
            }
            if (g_disconnectRequested) {
                SaveStatus("[CLIENT] cancelled");
            } else {
                SaveStatus("[CLIENT] couldn't join: %s", SaveSync_GetLastError());
            }
            if (restoreHostLost) {
                const char* overrideReason = g_disconnectRequested
                    ? Tr("Повторное подключение отменено — сервер ещё не готов",
                         "Reconnect cancelled — host server is not ready yet")
                    : nullptr;
                RestoreHostLostAfterFailedReconnect(priorHostLost, targetCopy, overrideReason);
                SaveStatus("[CLIENT] reconnect failed - keeping game paused & showing Host-Lost recovery prompt");
            }
            return;
        }
        fromHostLost = false;
        hotJoinBarrier = false;

        SetState(SESSION_CLIENT_IN_GAME);
        SaveStatus("[CLIENT] in the game at %s (slot #%d) - live sync running",
                   targetCopy, SaveSync_GetLocalPlayerSlot());

        const char* why = MonitorClientSession();
        if (why == kHotJoinBarrierReason) {
            hotJoinBarrier = true;
            rejoin = false;
            SaveStatus("[CLIENT] synchronizing at T_join=%llu for hot-joining player",
                       static_cast<unsigned long long>(g_clientCtx.pendingBarrierTick.load(std::memory_order_acquire)));
            continue;
        }

        char hostLabel[128] = {};
        ReadProtectedString(g_lastPartnerPeer, hostLabel, sizeof(hostLabel));
        if (!hostLabel[0]) {
            SaveSync_FormatDisplayTarget(targetCopy, EffectiveSaveSyncPort(), hostLabel, sizeof(hostLabel), nullptr);
        }
        ResetChannels();
        if (SaveSync_IsWorldLoaded()) {
            (void)SaveSync_PersistClientToolcoSnapshot(g_exeBase, nullptr);
        }
        if (why == kResyncReason) {
            rejoin = true;
            SaveStatus("[CLIENT] the host is re-syncing the world - reconnecting");
            continue;
        }

        const bool unexpectedHostLoss = (why != nullptr && !g_disconnectRequested && SaveSync_IsWorldLoaded());
        const int preservedSpeedMode = LockstepNet_GetSpeedControlMode();
        ModSync_EndSession();
        TwoStates_OnSessionEnded();
        if (unexpectedHostLoss) {
            LockstepNet_SetSpeedControlMode(preservedSpeedMode);
        }
        if (why) {
            SetSessionError(Tr("Отключено от хоста: %s", "disconnected from the host: %s"), why);
            SaveStatus("[CLIENT] disconnected from the host (%s)", why);
        } else {
            SaveStatus("[CLIENT] left the session");
        }
        if (unexpectedHostLoss) {
            RecordClientHostLost(targetCopy, hostLabel, why);
            SaveSync_EnforceWaitingLobbyHold();
            SaveStatus("[CLIENT] connection lost - paused game & showing recovery prompt");
        }
        return;
    }
}

// ---------------------------------------------------------------------------
// Entry Points, World Predicates & Per-Frame Tick
// ---------------------------------------------------------------------------

static DWORD WINAPI HostSessionThread(LPVOID)
{
    RunHostSession();
    WaitForWorldLoadToClear();
    ResetChannels();
    if (g_exeBase) ModSync_RestoreSessionDlcMask(g_exeBase);
    SetState(SESSION_IDLE);
    SelfCloseCompletedSessionThreadIfCurrent();
    return 0;
}

static DWORD WINAPI ClientSessionThread(LPVOID)
{
    RunClientSession();
    SetClientHostPeerAddr("");
    WaitForWorldLoadToClear();
    ResetChannels();
    if (g_exeBase) ModSync_RestoreSessionDlcMask(g_exeBase);
    SetState(SESSION_IDLE);
    SelfCloseCompletedSessionThreadIfCurrent();
    return 0;
}

#define WORLD_ROAD_NETWORK_RVA 0xA2E760
#define OUT_OF_WORLD_GRACE_MS 1500

bool SaveSync_IsWorldLoaded()
{
    if (Determinism_WorldLoading()) return false;
    bool loaded = false;
    DiagLog_BeginSafeSeh();
    __try {
        loaded = *reinterpret_cast<__int64*>(reinterpret_cast<uintptr_t>(g_exe) + WORLD_ROAD_NETWORK_RVA) != 0 &&
                 *reinterpret_cast<volatile char*>(reinterpret_cast<uintptr_t>(g_exe) + LOAD_TRIGGER_DAT_RVA) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        loaded = false;
    }
    DiagLog_EndSafeSeh();
    return loaded;
}

bool SaveSync_IsWorldLoadInProgress()
{
    if (g_testWorldLoadInProgress.load(std::memory_order_relaxed)) return true;
    char trigger = 0;
    bool triggerPending = false;
    if (g_exe && SafeReadPod(reinterpret_cast<const unsigned char*>(g_exe) + LOAD_TRIGGER_DAT_RVA, &trigger) && trigger != 0) {
        triggerPending = true;
    }
    return triggerPending || Determinism_WorldLoading() || g_inSaveTransfer.load(std::memory_order_relaxed);
}

void SaveSync_SetTestWorldLoadInProgress(bool inProgress)
{
    g_testWorldLoadInProgress.store(inProgress, std::memory_order_relaxed);
}

static bool SafeGetCurrentWorldSaveRel(char* outRel, size_t outSize)
{
    if (!g_exe || !outRel || outSize == 0) return false;
    outRel[0] = '\0';
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        const char* curRel = reinterpret_cast<const char*>(reinterpret_cast<uintptr_t>(g_exe) + WORLD_THIS_RVA + SAVE_NAME_FIELD_OFFSET);
        if (curRel && (_strnicmp(curRel, "save/", 5) == 0 || _strnicmp(curRel, "save\\", 5) == 0) && curRel[5]) {
            strncpy_s(outRel, outSize, curRel, _TRUNCATE);
            ok = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static void PrepareHostLobbyModAndDlcSnapshotOnMainThread()
{
    SessionDlcs hostDlcs = {};
    MakeDlcs(&hostDlcs);
    const uint32_t hostDlcMask = SaveSync_GetDlcMask(hostDlcs.list);
    ModSync_SetHostDlcMask(hostDlcMask);
    const uint32_t reqSaveDlcMask = ModSync_InspectLiveWorldRequiredDlcMask(g_exeBase);
    ModSync_SetRequiredSaveDlcMask(reqSaveDlcMask);

    EnterCriticalSection(&g_lock);
    strncpy_s(g_sessionHostDlcs, hostDlcs.list, _TRUNCATE);
    LeaveCriticalSection(&g_lock);

    char activeSaveDir[MAX_PATH] = {};
    ResolveCurrentActiveSaveDir(activeSaveDir, sizeof(activeSaveDir));
    (void)ModSync_RefreshHostManifestSnapshot(activeSaveDir[0] ? activeSaveDir : nullptr);
}

void SaveSync_StartHost()
{
    if (g_processShuttingDown.load() || g_state != SESSION_IDLE) return;
    if (ModSync_IsDownloadModalActive()) {
        const char* msg = Tr(
            "Сначала завершите загрузку недостающих модов Мастерской или закройте окно загрузки",
            "Finish downloading missing Steam Workshop mods or close the download dialog first");
        SetSessionError("%s", msg);
        SaveStatus("[HOST] %s", msg);
        TwoStates_AddToast(msg, 2);
        return;
    }
    if (ModSync_IsRestartRequiredAfterDownload()) {
        const char* msg = Tr(
            "Перезапустите игру перед созданием сервера, чтобы загрузить новые моды Мастерской",
            "Restart the game before hosting so newly downloaded Workshop mods load");
        SetSessionError("%s", msg);
        SaveStatus("[HOST] %s", msg);
        TwoStates_AddToast(msg, 2);
        return;
    }
    if (!SaveSync_IsWorldLoaded()) {
        SaveStatus("[HOST] no world loaded - load a city first, then host");
        SetSessionError(Tr("Сначала загрузите город или карту перед созданием сервера", "load a city before hosting"));
        return;
    }
    if (!TwoStates_IsCoopBankMounted()) {
        char curRel[128] = {};
        if (SafeGetCurrentWorldSaveRel(curRel, sizeof(curRel))) {
            char spDir[MAX_PATH] = {};
            if (GetGameSaveDir(spDir, sizeof(spDir), curRel + 5)) {
                std::error_code ec;
                const std::filesystem::path src(spDir);
                const std::filesystem::path dst = src.parent_path().parent_path() / "save_coop" / (curRel + 5);
                if (std::filesystem::exists(src, ec) && std::filesystem::is_directory(src, ec)) {
                    std::filesystem::create_directories(dst.parent_path(), ec);
                    std::filesystem::copy(src, dst,
                                          std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing,
                                          ec);
                }
            }
        }
        TwoStates_MountSaveBank(true);
    }
    if (TwoStates_GetMode() == COOP_MODE_TWO_STATES) {
        g_lockstepChosen = true;
    }

    ClearClientHostLost();
    ClearHostLostReconnectState();
    CancelAndCloseAllHostPeers(1000u);
    g_lobbyStartRequested.store(false, std::memory_order_release);
    g_inHotJoinBarrier.store(false, std::memory_order_release);
    g_activeBarrierTick.store(0ULL, std::memory_order_release);
    g_firstHotJoinReadyMs.store(0ULL, std::memory_order_release);
    g_hostManifestRefreshPending.store(false, std::memory_order_release);

    g_disconnectRequested = false;
    g_isHost = true;
    g_hadPartnerInSession = false;
    SetLastPartnerPeer("");
    g_resyncRequested = false;
    g_resyncing = false;
    g_sessionStartTick = GetTickCount64();
    SetSessionError("");
    Purchase_ResetDiagStats();
    LockstepNet_ResetTelemetry();
    Determinism_ResetSessionTelemetry();
    (void)TwoStates_ApplyAutoSpeedModeEnv();
    LockstepNet_SetSpeedControlMode(TwoStates_GetSpeedControlMode());
    TwoStates_SetLocalPlayerSlotHint(1);
    TwoStates_RequestSessionHooksInstall();
    ModSync_RequestCatalogRefresh();
    PrepareHostLobbyModAndDlcSnapshotOnMainThread();

    SetState(SESSION_HOST_LISTENING);
    SaveSync_EnforceWaitingLobbyHold();
    TwoStates_CaptureLobbyBaseMoney();
    double initRub[2] = {}, initUsd[2] = {};
    TwoStates_PrepareHostSave(false, initRub, initUsd);
    TwoStates_OnSessionJoined(true, TwoStates_GetMode(), TwoStates_GetBorderHalfWidth(), TwoStates_GetExpandBorders(),
                              initRub, initUsd, TwoStates_GetBorderOrientation());
    JoinAndCloseSessionThread(0);
    HANDLE hThread = CreateThread(nullptr, 0, HostSessionThread, nullptr, 0, nullptr);
    if (hThread) {
        TsmEnsureCriticalSection(&g_sessionThreadLockOnce, &g_sessionThreadLock);
        EnterCriticalSection(&g_sessionThreadLock);
        g_sessionThread = hThread;
        LeaveCriticalSection(&g_sessionThreadLock);
    } else {
        ModSync_EndSession();
        TwoStates_OnSessionEnded();
        SetState(SESSION_IDLE);
        SetSessionError(Tr("Не удалось запустить поток сервера", "failed to start host session thread"));
    }
}

static bool StartClientInternal(const char* hostIp, bool fromHostLost, const ClientHostLostInfo* priorHostLost)
{
    if (g_processShuttingDown.load() || g_state != SESSION_IDLE) return false;
    if (ModSync_IsRestartRequiredAfterDownload()) {
        const char* msg = Tr(
            "Перезапустите игру перед подключением, чтобы загрузить новые моды Мастерской",
            "Restart the game before joining so newly downloaded Workshop mods load");
        SetSessionError("%s", msg);
        SaveStatus("[CLIENT] %s", msg);
        TwoStates_AddToast(msg, 2);
        return false;
    }
    if (fromHostLost && priorHostLost) {
        SetHostLostReconnectPending(*priorHostLost);
    } else {
        ClearClientHostLost();
        ClearHostLostReconnectState();
        g_clientCtx.assignedSlot.store(0, std::memory_order_release);
    }
    g_clientCtx.inHotJoinBarrier.store(false, std::memory_order_release);
    g_clientCtx.pendingBarrierTick.store(0ULL, std::memory_order_release);

    TwoStates_MountSaveBank(true);
    g_disconnectRequested = false;
    if (hostIp && hostIp[0]) {
        WriteProtectedString(g_targetIp, sizeof(g_targetIp), hostIp);
        char targetCopy[64] = {};
        ReadProtectedString(g_targetIp, targetCopy, sizeof(targetCopy));
        TwoStates_SetSavedJoinAddress(targetCopy);
        TwoStates_SaveSettings();
    }
    g_isHost = false;
    g_hadPartnerInSession = false;
    if (!fromHostLost) {
        SetLastPartnerPeer("");
    }
    g_resyncing = false;
    g_sessionStartTick = GetTickCount64();
    SetSessionError("");
    if (!fromHostLost) {
        Purchase_ResetDiagStats();
        LockstepNet_ResetTelemetry();
        Determinism_ResetSessionTelemetry();
    }
    SetState(SESSION_CLIENT_JOINING);
    JoinAndCloseSessionThread(0);
    HANDLE hThread = CreateThread(nullptr, 0, ClientSessionThread, nullptr, 0, nullptr);
    if (hThread) {
        TsmEnsureCriticalSection(&g_sessionThreadLockOnce, &g_sessionThreadLock);
        EnterCriticalSection(&g_sessionThreadLock);
        g_sessionThread = hThread;
        LeaveCriticalSection(&g_sessionThreadLock);
        return true;
    }
    TwoStates_OnSessionEnded();
    SetSessionError(Tr("Не удалось запустить поток подключения", "failed to start client session thread"));
    if (SaveSync_ShouldRestoreClientHostLostOnJoinFailure(
            fromHostLost, SaveSync_IsWorldLoaded(), g_processShuttingDown.load()) && priorHostLost) {
        ClearHostLostReconnectState();
        RestoreHostLostAfterFailedReconnect(*priorHostLost, hostIp, nullptr);
    }
    SetState(SESSION_IDLE);
    return false;
}

void SaveSync_StartClient(const char* hostIp)
{
    (void)StartClientInternal(hostIp, false, nullptr);
}

void SaveSync_RequestDisconnect()
{
    ClearClientHostLost();
    if (g_state == SESSION_IDLE) {
        ModSync_EndSession();
        ResetChannels();
        return;
    }
    SaveStatus(g_isHost ? "[HOST] stopping..." : "[CLIENT] disconnecting...");
    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    g_disconnectRequested = true;
    if (g_clientCtx.controlSock != INVALID_SOCKET) {
        NetworkShutdownSocket(g_clientCtx.controlSock);
    }
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        g_peers[i].cancelPeer = true;
        if (g_peers[i].controlSock != INVALID_SOCKET) {
            NetworkShutdownSocket(g_peers[i].controlSock);
        }
    }
    LeaveCriticalSection(&g_peersLock);
    ResetChannels();
}

void SaveSync_Shutdown(DWORD waitMs)
{
    ClearClientHostLost();
    ClearHostLostReconnectState();
    g_processShuttingDown.store(true);
    SaveSync_RequestDisconnect();
    JoinAndCloseSessionThread(waitMs);
    CancelAndCloseAllHostPeers(waitMs);
    if (g_state == SESSION_IDLE && !SaveSync_IsWorldLoadInProgress()) {
        CleanupSyncSaveStagingDirsOnShutdown();
    }
}

bool SaveSync_IsShuttingDown()
{
    return g_processShuttingDown.load(std::memory_order_acquire);
}

void SaveSync_RequestResync()
{
    if (g_isHost && g_state == SESSION_HOST_IN_GAME) g_resyncRequested = true;
}

void SaveSync_SetDesyncResyncSeconds(int seconds) { g_desyncResyncSeconds = seconds < 0 ? -1 : seconds; }
int SaveSync_GetDesyncResyncSeconds() { return g_desyncResyncSeconds; }

ULONGLONG SaveSync_GetMsUntilDesyncResync()
{
    const int delay = g_desyncResyncSeconds;
    const ULONGLONG since = g_desyncSince;
    if (!g_isHost || !since || delay < 0 || !LockstepNet_Desync()[0]) return 0;
    const ULONGLONG elapsed = GetTickCount64() - since;
    const ULONGLONG wait = static_cast<ULONGLONG>(delay) * 1000ULL;
    return elapsed >= wait ? 1 : wait - elapsed;
}

void SaveSync_SetAutoResyncMinutes(int minutes)
{
    g_autoResyncMinutes = minutes > 0 ? minutes : 0;
}

int SaveSync_GetAutoResyncMinutes() { return g_autoResyncMinutes; }

ULONGLONG SaveSync_GetMsUntilAutoResync()
{
    const int minutes = g_autoResyncMinutes;
    if (!g_isHost || g_state != SESSION_HOST_IN_GAME || minutes <= 0) return 0;
    const ULONGLONG interval = static_cast<ULONGLONG>(minutes) * 60000ULL;
    const ULONGLONG elapsed = GetTickCount64() - g_lastWorldSentTick;
    return elapsed >= interval ? 1 : interval - elapsed;
}

ULONGLONG SaveSync_GetMsSinceWorldSent()
{
    if (!g_isHost || g_state != SESSION_HOST_IN_GAME) return 0;
    return GetTickCount64() - g_lastWorldSentTick;
}

bool SaveSync_IsResyncing() { return g_resyncing; }

void SaveSync_OnResyncAnnounced()
{
    g_resyncing = true;
    g_resyncAnnounced = true;
}

static void CheckStillInWorld()
{
    static ULONGLONG s_outSince = 0;
    const SessionState st = g_state;
    const bool watched = st == SESSION_HOST_LISTENING || st == SESSION_HOST_IN_GAME || st == SESSION_CLIENT_IN_GAME;
    if (!watched || g_disconnectRequested || SaveSync_IsWorldLoaded()) {
        s_outSince = 0;
        return;
    }
    const ULONGLONG now = GetTickCount64();
    if (!s_outSince) {
        s_outSince = now;
        return;
    }
    if (now - s_outSince < OUT_OF_WORLD_GRACE_MS) return;
    s_outSince = 0;
    const bool host = g_isHost;
    SaveStatus(host ? "[HOST] left the world - stopping hosting" : "[CLIENT] left the world - disconnecting");
    SaveSync_RequestDisconnect();
    SetSessionError(host ? Tr("Сервер остановлен: выход из мира", "hosting stopped: you left the world")
                         : Tr("Отключено: выход из мира", "disconnected: you left the world"));
}

bool SaveSync_IsClientHostLost()
{
    TsmEnsureCriticalSection(&g_saveSyncStrLockOnce, &g_saveSyncStrLock);
    EnterCriticalSection(&g_saveSyncStrLock);
    const bool active = g_clientHostLost.active;
    LeaveCriticalSection(&g_saveSyncStrLock);
    return active;
}

bool SaveSync_GetClientHostLostInfo(ClientHostLostInfo* out)
{
    if (!out) return false;
    TsmEnsureCriticalSection(&g_saveSyncStrLockOnce, &g_saveSyncStrLock);
    EnterCriticalSection(&g_saveSyncStrLock);
    *out = g_clientHostLost;
    const bool active = g_clientHostLost.active;
    LeaveCriticalSection(&g_saveSyncStrLock);
    return active;
}

void SaveSync_DismissClientHostLost()
{
    ClearClientHostLost();
    ClearHostLostReconnectState();
    if (g_state == SESSION_IDLE) {
        LockstepNet_SetSpeedControlMode(TwoStates_GetSpeedControlMode());
    }
}

bool SaveSync_ShouldRestoreClientHostLostOnJoinFailure(bool fromHostLost, bool worldLoaded, bool shuttingDown)
{
    return fromHostLost && worldLoaded && !shuttingDown;
}

bool SaveSync_ReconnectAfterHostLost()
{
    if (g_processShuttingDown.load() || g_state != SESSION_IDLE) return false;
    ClientHostLostInfo snap = {};
    if (!SaveSync_GetClientHostLostInfo(&snap) || !snap.active) return false;
    return StartClientInternal(snap.hostAddress[0] ? snap.hostAddress : nullptr, true, &snap);
}

bool SaveSync_ShouldShowClientHostLostModal(int sessionState, bool worldLoaded, bool hostLostFlag)
{
    return sessionState == static_cast<int>(SESSION_IDLE) && worldLoaded && hostLostFlag;
}

bool SaveSync_ExitToMainMenu(unsigned char* exeBase)
{
    ClearClientHostLost();
    ClearHostLostReconnectState();
    if (g_state != SESSION_IDLE) {
        SaveSync_RequestDisconnect();
    }
    BYTE* base = exeBase ? exeBase : reinterpret_cast<BYTE*>(g_exe);
    if (!base) return false;
    Determinism_ClearFillingWorkQueues(base);
    const uint8_t zero = 0;
    const uint8_t one = 1;
    (void)SafeWritePod(base + WORLD_RVA + WORLD_EXIT_DESKTOP_FLAG_OFF, zero);
    if (!SafeWritePod(base + EXIT_TO_MENU_FLAG_RVA, one)) {
        return false;
    }
    SaveStatus("[CLIENT] returning to main menu");
    return true;
}

void SaveSync_SetClientHostLostForTest(bool active, const char* hostAddr,
                                       const char* hostLabel, const char* reason)
{
    if (!active) {
        ClearClientHostLost();
        return;
    }
    RecordClientHostLost(hostAddr, hostLabel, reason);
}

void SaveSync_Tick()
{
    if (ModSync_ConsumeRestartRequest()) {
        ModSync_RestartGameNow();
        return;
    }
    if (g_processShuttingDown.load()) return;
    g_renderPresentThreadId.store(GetCurrentThreadId(), std::memory_order_release);
    SteamP2P_FrameTick();
    DiagLog_FrameTick();
    const bool worldLoaded = SaveSync_IsWorldLoaded();

    if (worldLoaded && g_isHost &&
        !SaveSync_IsWorldLoadInProgress() &&
        g_hostManifestRefreshPending.exchange(false, std::memory_order_acq_rel)) {
        char activeSaveDir[MAX_PATH] = {};
        ResolveCurrentActiveSaveDir(activeSaveDir, sizeof(activeSaveDir));
        (void)ModSync_RefreshHostManifestSnapshot(activeSaveDir[0] ? activeSaveDir : nullptr);
    }

    static unsigned long long s_lastObservedCompletedSaves = 0ULL;
    const unsigned long long completedSaves = TwoStates_GetCompletedSaveCount();
    if (completedSaves != s_lastObservedCompletedSaves) {
        s_lastObservedCompletedSaves = completedSaves;
        if (worldLoaded &&
            g_state != SESSION_HOST_JOINING &&
            g_state != SESSION_CLIENT_JOINING &&
            CoopPluginSync_GetActiveRegisteredCount() > 0u) {
            char curRel[128] = {};
            char curSaveDir[MAX_PATH] = {};
            if (SafeGetCurrentWorldSaveRel(curRel, sizeof(curRel)) &&
                GetGameSaveDir(curSaveDir, sizeof(curSaveDir), curRel + 5)) {
                (void)CoopPluginSync_SaveToDir(curSaveDir);
            }
        }
    }
    if (!worldLoaded && SaveSync_IsClientHostLost()) {
        ClearClientHostLost();
    }
    if (SaveSync_IsWaitingLobbyActive() ||
        (NativeMenu_IsHostOnNextLoad() && worldLoaded) ||
        SaveSync_ShouldShowClientHostLostModal(static_cast<int>(g_state), worldLoaded, SaveSync_IsClientHostLost())) {
        SaveSync_EnforceWaitingLobbyHold();
    }
    if (g_state == SESSION_IDLE && (NativeMenu_GetActiveScreenId() != 0 || SaveSync_IsWorldLoaded())) {
        char steamJoinTarget[64] = {};
        if (SteamP2P_ConsumePendingJoin(steamJoinTarget, sizeof(steamJoinTarget))) {
            SaveSync_StartClient(steamJoinTarget);
        }
    }
    CheckStillInWorld();
    if (!g_resyncSendNow || g_resyncSent) return;
    if (!BuildSync_IsConnected()) return;
    BuildSync_SendResync();
    if (BuildSync_IsConnected()) g_resyncSent = true;
}

SessionState SaveSync_GetState() { return g_state; }
void SaveSync_SetLockstep(bool on) { (void)on; g_lockstepChosen = true; g_lockstep = true; }
void SaveSync_SetDlcCheck(bool on) { g_dlcCheck = on; }
bool SaveSync_GetDlcCheck() { return g_dlcCheck; }
bool SaveSync_GetLockstep() { return true; }
bool SaveSync_IsLockstepSession() { return g_state != SESSION_IDLE; }
bool SaveSync_IsBusy() { return g_state != SESSION_IDLE; }
bool SaveSync_IsHostRole() { return g_isHost; }
ULONGLONG SaveSync_GetSessionAgeMs() { return g_state == SESSION_IDLE ? 0 : GetTickCount64() - g_sessionStartTick; }
bool SaveSync_IsHostAwaitingClient() { return g_state == SESSION_HOST_LISTENING; }

const char* SaveSync_GetTargetIp()
{
    static thread_local char tlsTargetIp[64] = {};
    ReadProtectedString(g_targetIp, tlsTargetIp, sizeof(tlsTargetIp));
    return tlsTargetIp;
}

bool SaveSync_ShouldBlockWorldEdits(int sessionState, bool inGameplay, bool syncBlockActive)
{
    if (!inGameplay) return false;
    if (syncBlockActive) return true;
    return sessionState == SESSION_HOST_LISTENING ||
           sessionState == SESSION_HOST_JOINING ||
           sessionState == SESSION_CLIENT_JOINING;
}

bool SaveSync_IsWaitingLobbyActive()
{
    if (g_preSaveCitizenScrubPending.load(std::memory_order_acquire)) {
        TryDrainPendingPreSaveCitizenScrubOnMainThread();
    }
    return SaveSync_ShouldBlockWorldEdits(static_cast<int>(g_state), SaveSync_IsWorldLoaded(), SyncBlock_IsActive());
}

bool SaveSync_IsWaitingForReconnect()
{
    return g_state == SESSION_HOST_LISTENING && g_hadPartnerInSession;
}

bool SaveSync_HadPartnerInSession()
{
    return g_hadPartnerInSession;
}

const char* SaveSync_GetLastPartnerPeer()
{
    static thread_local char tlsPartner[64] = {};
    ReadProtectedString(g_lastPartnerPeer, tlsPartner, sizeof(tlsPartner));
    return tlsPartner;
}

void SaveSync_EnforceWaitingLobbyHold(unsigned char* exeBase)
{
    if ((!exeBase || exeBase == reinterpret_cast<unsigned char*>(g_exe)) &&
        g_preSaveCitizenScrubPending.load(std::memory_order_acquire)) {
        TryDrainPendingPreSaveCitizenScrubOnMainThread();
    }
    unsigned char* base = exeBase ? exeBase : reinterpret_cast<unsigned char*>(g_exe);
    if (!base) return;

    int curSpeed = 0;
    if (SafeReadPod<int>(base + GAME_SPEED_DAT_RVA + GAME_SPEED_OFFSET, &curSpeed) && curSpeed != 0) {
        if (curSpeed > 0) {
            SafeWritePod<int>(base + GAME_SPEED_DAT_RVA + GAME_SPEED_SAVED_OFFSET, curSpeed);
        }
        SafeWritePod<int>(base + GAME_SPEED_DAT_RVA + GAME_SPEED_OFFSET, 0);
    }
    SafeWritePod<int>(base + GAME_SPEED_DAT_RVA + GAME_SPEED_TURBO_OFFSET, 0);
    SafeWritePod<unsigned char>(base + GAME_SPEED_DAT_RVA + GAME_SPEED_HOLD_OFFSET, 0);
    SafeWritePod<unsigned char>(base + 0xA1EEF0 + 12, 1);
    SafeWritePod<unsigned char>(base + 0xA9EF50, 0);
    SafeWritePod<unsigned char>(base + 0xA9EF51, 0);

    uintptr_t activeTool = 0;
    unsigned char dragActive = 0;
    SafeReadPod<uintptr_t>(base + WORLD_RVA + WORLD_SELECTED_TOOL_PTR_OFF, &activeTool);
    SafeReadPod<unsigned char>(base + WORLD_RVA + TOOL_DRAG_ACTIVE_OFFSET, &dragActive);
    if (activeTool != 0 || dragActive != 0) {
        SafeWritePod<uintptr_t>(base + WORLD_RVA + WORLD_SELECTED_TOOL_PTR_OFF, 0);
        SafeWritePod<unsigned char>(base + WORLD_RVA + TOOL_DRAG_ACTIVE_OFFSET, 0);
        if (base == reinterpret_cast<unsigned char*>(g_exe)) {
            RoadSync_CancelLocalDrag();
            for (int c = 0; c < ROAD_SYNC_CATEGORY_COUNT; ++c) {
                RoadSync_ClearCategoryPreview(c);
            }
        }
    }
}

void SaveSync_NotifyWaitingLobbyActionBlocked()
{
    static ULONGLONG s_lastNotifyMs = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - s_lastNotifyMs < 1800) return;
    s_lastNotifyMs = now;

    if (SaveSync_IsWaitingForReconnect()) {
        TwoStates_AddToast(Tr("⏸ Связь с партнёром потеряна — строительство и рытьё на паузе до переподключения",
                              "⏸ Partner disconnected — building and terrain tools are locked until reconnect"), 2);
    } else {
        TwoStates_AddToast(Tr("⏸ Ожидание игроков в лобби — строительство, снос и рытьё временно заблокированы",
                              "⏸ Waiting in lobby — building, demolition and terrain tools are locked"), 2);
    }
}

void SaveSync_SetTestSessionState(SessionState state, bool hadPartnerInSession, const char* lastPartnerPeer)
{
    SetState(state);
    g_hadPartnerInSession = hadPartnerInSession;
    SetLastPartnerPeer(lastPartnerPeer ? lastPartnerPeer : "");
}

const char* SaveSync_GetPeerIp()
{
    static thread_local char tlsPeerIp[64] = {};
    ReadProtectedString(g_cachedPeerIpDisplay, tlsPeerIp, sizeof(tlsPeerIp));
    return tlsPeerIp;
}

const char* SaveSync_GetLastError()
{
    static thread_local char tlsLastError[256] = {};
    ReadProtectedString(g_lastError, tlsLastError, sizeof(tlsLastError));
    return tlsLastError;
}

// ---------------------------------------------------------------------------
// Dual-Window Testbed Detection & Wire Unit-Test Hooks
// ---------------------------------------------------------------------------

static bool IsDualCmdBoundaryBefore(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '"';
}

static bool IsDualCmdBoundaryAfter(char c)
{
    return c == '\0' || IsDualCmdBoundaryBefore(c) || c == '=';
}

static bool HasCmdLineTokenIgnoreCase(const char* cmdLine, const char* token)
{
    if (!cmdLine || !token || !token[0]) return false;
    const size_t tLen = strlen(token);
    for (const char* p = cmdLine; *p; ++p) {
        if (p != cmdLine && !IsDualCmdBoundaryBefore(*(p - 1))) continue;
        if (_strnicmp(p, token, tLen) == 0 && IsDualCmdBoundaryAfter(p[tLen])) {
            return true;
        }
    }
    return false;
}

static bool IsPathSepChar(char c)
{
    return c == '\\' || c == '/';
}

static bool HasPathSegmentIgnoreCase(const char* path, const char* segment)
{
    if (!path || !segment || !segment[0]) return false;
    const size_t sLen = strlen(segment);
    for (const char* p = path; *p; ++p) {
        if (p != path && !IsPathSepChar(*(p - 1))) continue;
        if (_strnicmp(p, segment, sLen) == 0 && (p[sLen] == '\0' || IsPathSepChar(p[sLen]))) {
            return true;
        }
    }
    return false;
}

bool SaveSync_DetectDualTestbedInputs(const char* roleEnv, const char* cmdLine, const char* exePath)
{
    if (roleEnv && (_stricmp(roleEnv, "HOST") == 0 || _stricmp(roleEnv, "CLIENT") == 0)) {
        return true;
    }
    if (cmdLine && (HasCmdLineTokenIgnoreCase(cmdLine, "--mp-host") ||
                    HasCmdLineTokenIgnoreCase(cmdLine, "--mp-left") ||
                    HasCmdLineTokenIgnoreCase(cmdLine, "--mp-client") ||
                    HasCmdLineTokenIgnoreCase(cmdLine, "--mp-right"))) {
        return true;
    }
    if (exePath && (HasPathSegmentIgnoreCase(exePath, "test-host") ||
                    HasPathSegmentIgnoreCase(exePath, "test-client"))) {
        return true;
    }
    return false;
}

bool SaveSync_IsDualTestbed()
{
    static std::atomic<int> s_cached{-1};
    int cached = s_cached.load(std::memory_order_acquire);
    if (cached < 0) {
        char envBuf[32] = {};
        if (GetEnvironmentVariableA("REPUBLICMP_ROLE", envBuf, sizeof(envBuf)) == 0) {
            envBuf[0] = '\0';
        }
        const char* cmdLine = GetCommandLineA();
        char exePath[MAX_PATH] = {};
        if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) == 0) {
            exePath[0] = '\0';
        }
        cached = SaveSync_DetectDualTestbedInputs(envBuf, cmdLine, exePath) ? 1 : 0;
        s_cached.store(cached, std::memory_order_release);
    }
    return cached == 1;
}

bool SaveSync_VerifyPeerHelloForTest(const char* magic, int protocol, const char* version,
                                     unsigned int dllCrc, char* whyOut, size_t whyCap)
{
    char magicBuf[8] = {};
    char verBuf[16] = {};
    if (magic) memcpy(magicBuf, magic, std::min<size_t>(strlen(magic), sizeof(magicBuf)));
    if (version) strncpy_s(verBuf, sizeof(verBuf), version, _TRUNCATE);
    char localWhy[256] = {};
    const bool ok = HelloHeaderMatches(magicBuf, protocol, verBuf, dllCrc, localWhy, sizeof(localWhy));
    if (whyOut && whyCap > 0) strncpy_s(whyOut, whyCap, localWhy, _TRUNCATE);
    return ok;
}

bool SaveSync_VerifyDlcListsForTest(const char* mineList, bool mineCheck,
                                    const char* peerList, bool peerCheck,
                                    char* whyOut, size_t whyCap)
{
    SessionDlcs mine = {};
    memcpy(mine.magic, "RPMPDLC", 8);
    mine.check = mineCheck ? 1 : 0;
    strncpy_s(mine.list, sizeof(mine.list), mineList ? mineList : "", _TRUNCATE);

    SessionDlcs theirs = {};
    memcpy(theirs.magic, "RPMPDLC", 8);
    theirs.check = peerCheck ? 1 : 0;
    strncpy_s(theirs.list, sizeof(theirs.list), peerList ? peerList : "", _TRUNCATE);

    char localWhy[512] = {};
    const bool ok = DlcsMatch(mine, theirs, true, localWhy, sizeof(localWhy));
    if (whyOut && whyCap > 0) strncpy_s(whyOut, whyCap, localWhy, _TRUNCATE);
    return ok;
}

static void OverrideWireIdentityHeader(char magic[8], int32_t* protocol, char version[16], uint32_t* dllCrc,
                                       const char* customMagic, int customProtocol,
                                       const char* customVersion, unsigned int customDllCrc)
{
    if (customMagic) {
        memset(magic, 0, 8);
        memcpy(magic, customMagic, std::min<size_t>(strlen(customMagic), 8u));
    }
    *protocol = customProtocol;
    if (customVersion) {
        memset(version, 0, 16);
        strncpy_s(version, 16, customVersion, _TRUNCATE);
    }
    *dllCrc = customDllCrc;
}

static bool ExchangeHelloWelcomeV74OverSocket(SOCKET sock, bool isHost,
                                              const char* customMagic, int customProtocol,
                                              const char* customVersion, unsigned int customDllCrc,
                                              SessionWelcomeV74* outWelcome,
                                              char* whyOut, size_t whyCap)
{
    if (whyOut && whyCap > 0) whyOut[0] = '\0';
    char localWhy[256] = {};
    bool ok = false;

    if (isHost) {
        SessionHelloV74 theirs = {};
        if (!NetworkRecvExact(sock, &theirs, sizeof(theirs))) return false;
        ok = HelloHeaderMatches(theirs.magic, theirs.protocol, theirs.version, theirs.dllCrc,
                                localWhy, sizeof(localWhy));
        SessionWelcomeV74 mine = {};
        MakeWelcomeV74(&mine, false);
        OverrideWireIdentityHeader(mine.magic, &mine.protocol, mine.version, &mine.dllCrc,
                                   customMagic, customProtocol, customVersion, customDllCrc);
        mine.accepted = ok ? 1u : 0u;
        if (!ok) {
            strncpy_s(mine.rejectReason, sizeof(mine.rejectReason), localWhy, _TRUNCATE);
        }
        if (!NetworkSendExact(sock, &mine, sizeof(mine))) return false;
        if (outWelcome) *outWelcome = mine;
    } else {
        SessionHelloV74 mine = {};
        MakeHelloV74(&mine, 0, SESSION_HELLO_FLAG_NONE);
        OverrideWireIdentityHeader(mine.magic, &mine.protocol, mine.version, &mine.dllCrc,
                                   customMagic, customProtocol, customVersion, customDllCrc);
        SessionWelcomeV74 theirs = {};
        if (!NetworkSendExact(sock, &mine, sizeof(mine))) return false;
        if (!NetworkRecvExact(sock, &theirs, sizeof(theirs))) return false;
        ok = HelloHeaderMatches(theirs.magic, theirs.protocol, theirs.version, theirs.dllCrc,
                                localWhy, sizeof(localWhy));
        if (ok && theirs.accepted != 0u) {
            LockstepNet_SetSpeedControlMode(static_cast<int>(theirs.speedControlMode));
        }
        if (outWelcome) *outWelcome = theirs;
    }
    if (whyOut && whyCap > 0) strncpy_s(whyOut, whyCap, localWhy, _TRUNCATE);
    return ok;
}

bool SaveSync_ExchangeCustomHelloOverSocketForTest(uintptr_t sockHandle, bool isHost,
                                                   const char* customMagic, int customProtocol,
                                                   const char* customVersion, unsigned int customDllCrc,
                                                   char* whyOut, size_t whyCap)
{
    return ExchangeHelloWelcomeV74OverSocket(
        static_cast<SOCKET>(sockHandle), isHost, customMagic, customProtocol,
        customVersion, customDllCrc, nullptr, whyOut, whyCap);
}

bool SaveSync_ExchangeHelloOverSocketForTest(uintptr_t sockHandle, bool isHost, char* whyOut, size_t whyCap)
{
    return SaveSync_ExchangeCustomHelloOverSocketForTest(
        sockHandle, isHost, "RPMPSES", REPUBLICMP_PROTOCOL, REPUBLICMP_VERSION,
        SaveSync_GetLocalDllCrc(), whyOut, whyCap);
}

bool SaveSync_ExchangeHelloWithBorderOrientForTest(uintptr_t sockHandle, bool isHost,
                                                   int* outPeerBorderOrient, int* outPeerMode,
                                                   float* outPeerBorderHalfWidth,
                                                   char* whyOut, size_t whyCap)
{
    SessionWelcomeV74 welcome = {};
    if (!ExchangeHelloWelcomeV74OverSocket(
            static_cast<SOCKET>(sockHandle), isHost, "RPMPSES", REPUBLICMP_PROTOCOL,
            REPUBLICMP_VERSION, SaveSync_GetLocalDllCrc(), &welcome, whyOut, whyCap)) {
        return false;
    }
    if (outPeerBorderOrient) *outPeerBorderOrient = welcome.borderOrientation;
    if (outPeerMode) *outPeerMode = welcome.twoStatesMode;
    if (outPeerBorderHalfWidth) *outPeerBorderHalfWidth = welcome.borderHalfWidth;
    return true;
}

bool SaveSync_ExchangeHandshakeOverSocketForTest(uintptr_t sockHandle, bool isHost,
                                               const char* dlcList, bool dlcCheck,
                                               const char* activeSaveDir,
                                               char* whyOut, size_t whyCap)
{
    if (!SaveSync_ExchangeHelloOverSocketForTest(sockHandle, isHost, whyOut, whyCap)) {
        return false;
    }
    const SOCKET sock = static_cast<SOCKET>(sockHandle);
    SessionDlcs myDlcs = {};
    memcpy(myDlcs.magic, "RPMPDLC", 8);
    myDlcs.check = dlcCheck ? 1 : 0;
    strncpy_s(myDlcs.list, sizeof(myDlcs.list), dlcList ? dlcList : "", _TRUNCATE);

    SessionDlcs theirDlcs = {};
    if (!NetworkSendExact(sock, &myDlcs, sizeof(myDlcs)) ||
        !NetworkRecvExact(sock, &theirDlcs, sizeof(theirDlcs)) ||
        memcmp(theirDlcs.magic, "RPMPDLC", 8) != 0) {
        if (whyOut && whyCap > 0) strncpy_s(whyOut, whyCap, "dlc exchange failed", _TRUNCATE);
        return false;
    }
    char dlcWhy[512] = {};
    if (!DlcsMatch(myDlcs, theirDlcs, isHost, dlcWhy, sizeof(dlcWhy))) {
        if (whyOut && whyCap > 0) strncpy_s(whyOut, whyCap, dlcWhy, _TRUNCATE);
        return false;
    }
    char modWhy[256] = {};
    if (isHost) {
        if (!SendMsg(sock, MSG_MOD_SYNC, 1, 0, "checking mods")) {
            if (whyOut && whyCap > 0) strncpy_s(whyOut, whyCap, "mod sync header send failed", _TRUNCATE);
            return false;
        }
        const ModSyncHostResult hr = ModSync_HostHandshake(sock, activeSaveDir ? activeSaveDir : "", modWhy, sizeof(modWhy));
        if (hr != MOD_SYNC_HOST_OK) {
            if (whyOut && whyCap > 0) strncpy_s(whyOut, whyCap, modWhy[0] ? modWhy : "mod host failed", _TRUNCATE);
            return false;
        }
        SaveDeltaManifest hostManifest = {};
        if (!HostRecvDeltaManifest(sock, &hostManifest, false)) {
            if (whyOut && whyCap > 0) strncpy_s(whyOut, whyCap, "delta manifest recv failed", _TRUNCATE);
            return false;
        }
    } else {
        SessionMsg modMsg = {};
        if (!RecvMsg(sock, &modMsg) || modMsg.code != MSG_MOD_SYNC) {
            if (whyOut && whyCap > 0) strncpy_s(whyOut, whyCap, "mod sync header recv failed", _TRUNCATE);
            return false;
        }
        const ModSyncClientResult cr = ModSync_ClientHandshake(sock, modWhy, sizeof(modWhy));
        if (cr != MOD_SYNC_CLIENT_OK) {
            if (whyOut && whyCap > 0) strncpy_s(whyOut, whyCap, modWhy[0] ? modWhy : "mod client failed", _TRUNCATE);
            return false;
        }
        if (!ClientSendDeltaManifestFromDir(sock, "", false)) {
            if (whyOut && whyCap > 0) strncpy_s(whyOut, whyCap, "delta manifest send failed", _TRUNCATE);
            return false;
        }
    }
    return true;
}

bool SaveSync_ExchangeDeltaManifestForTest(uintptr_t sockHandle, bool isHost,
                                           const char* clientBackupDir,
                                           SaveDeltaManifest* outHostManifest)
{
    const SOCKET sock = static_cast<SOCKET>(sockHandle);
    if (isHost) {
        return HostRecvDeltaManifest(sock, outHostManifest, false);
    }
    return ClientSendDeltaManifestFromDir(sock, clientBackupDir ? clientBackupDir : "", false);
}

void SaveSync_ResetDisconnectForTest()
{
    g_disconnectRequested = false;
}

void SaveSync_SetSkipDeltaManifestOnceForTest(bool skip)
{
    g_skipDeltaManifestOnce.store(skip, std::memory_order_release);
}

bool SaveSync_GetSkipDeltaManifestOnceForTest()
{
    return g_skipDeltaManifestOnce.load(std::memory_order_acquire);
}

bool SaveSync_ClientApplyZipForTest(const char* zipPath, const char* backupDir,
                                    const char* destDir, SaveDeltaStats* outStats)
{
    return ClientApplyDeltaZipWithLogging(zipPath, backupDir, destDir, outStats, nullptr, nullptr, nullptr);
}

void SaveSync_LogHostDeltaStatsForTest(const SaveDeltaStats& stats)
{
    HostLogDeltaPackStats(stats);
}

bool SaveSync_HostSignalLockstepReadyOnListenForTest(uintptr_t controlSockHandle, unsigned short lockstepPort,
                                                    DWORD timeoutMs, uintptr_t* outAcceptedSock)
{
    if (outAcceptedSock) *outAcceptedSock = static_cast<uintptr_t>(INVALID_SOCKET);
    const SOCKET controlSock = static_cast<SOCKET>(controlSockHandle);
    if (controlSock == INVALID_SOCKET || lockstepPort == 0) return false;
    if (!WaitForJoinControlMsg(controlSock, MSG_READY, true, "client dropped", "client aborted: %s",
                               "waiting: %s", timeoutMs)) {
        return false;
    }
    Step7ListenReadyCtx readyCtx = { controlSock, lockstepPort };
    NetworkSetNextListenReadyCallback(lockstepPort, &NotifyClientLockstepListening, &readyCtx);
    const SOCKET accepted = NetworkHostAcceptOne(lockstepPort, timeoutMs, 5000u, &g_disconnectRequested);
    NetworkSetNextListenReadyCallback(lockstepPort, nullptr, nullptr);
    if (accepted == INVALID_SOCKET) return false;
    if (outAcceptedSock) *outAcceptedSock = static_cast<uintptr_t>(accepted);
    else NetworkCloseSocket(accepted);
    return true;
}

bool SaveSync_ClientWaitHostLockstepReadyForTest(uintptr_t controlSockHandle, DWORD timeoutMs)
{
    const SOCKET controlSock = static_cast<SOCKET>(controlSockHandle);
    if (controlSock == INVALID_SOCKET) return false;
    if (!SendMsg(controlSock, MSG_READY, 7, -1, "")) return false;
    return WaitForStep7HostReady(controlSock, "host dropped", "host aborted: %s",
                                 "waiting: %s", timeoutMs);
}

bool SaveSync_HostUpgradeControlSocketToLockstepForTest(uintptr_t controlSockHandle, DWORD readyTimeoutMs,
                                                        DWORD ackTimeoutMs, bool* outPeerRequestedFallback)
{
    return HostUpgradeSocketForLockstep(
        static_cast<SOCKET>(controlSockHandle), readyTimeoutMs, ackTimeoutMs, false, outPeerRequestedFallback);
}

bool SaveSync_ClientUpgradeControlSocketToLockstepForTest(uintptr_t controlSockHandle, DWORD readyTimeoutMs,
                                                          bool* outHostRequestedFallback)
{
    return ClientUpgradeSocketForLockstep(
        static_cast<SOCKET>(controlSockHandle), readyTimeoutMs, false, outHostRequestedFallback);
}

void SaveSync_SetHostRoleForTest(bool isHost)
{
    g_isHost = isHost;
}

void SaveSync_SetClientLocalDlcMaskForTest(uint32_t mask)
{
    g_clientCtx.localDlcMask.store(mask, std::memory_order_release);
}

void SaveSync_SetLobbyPeerForTest(int playerSlot, int phase, uint8_t colorIdx,
                                  const char* playerName, int transferPercent, float speedMbSec)
{
    if (playerSlot < 2 || playerSlot > LOCKSTEP_MAX_PLAYERS) return;
    const int idx = playerSlot - 2;
    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    HostPeerSlot& s = g_peers[idx];
    ResetHostPeerSlotLocked(idx, false);
    if (IsPeerPhaseOccupied(phase)) {
        s.phase.store(phase, std::memory_order_release);
        s.playerSlot = playerSlot;
        s.colorIdx = colorIdx;
        s.transferPercent.store(transferPercent, std::memory_order_release);
        s.transferMeter.speedEmaMbSec = speedMbSec;
        strncpy_s(s.playerName, sizeof(s.playerName), playerName ? playerName : "Player", _TRUNCATE);
        _snprintf_s(s.peerAddr, sizeof(s.peerAddr), _TRUNCATE, "127.0.0.1:%d", 5500 + playerSlot);
        _snprintf_s(s.statusText, sizeof(s.statusText), _TRUNCATE,
                    (phase == PEER_JOIN_LOBBY_READY) ? "Ready" : "Active");
    }
    LeaveCriticalSection(&g_peersLock);
}

void SaveSync_ClearLobbyPeersForTest()
{
    EnsurePeersLock();
    EnterCriticalSection(&g_peersLock);
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        ResetHostPeerSlotLocked(i, false);
    }
    LeaveCriticalSection(&g_peersLock);
    g_lobbyStartRequested.store(false, std::memory_order_release);
}

void SaveSync_SetHotJoinBarrierForTest(bool inBarrier, uint64_t barrierTick)
{
    g_inHotJoinBarrier.store(inBarrier, std::memory_order_release);
    g_activeBarrierTick.store(barrierTick, std::memory_order_release);
}

namespace {

void NoopBarrierTestLog(const char*, ...) {}

bool CreateLoopbackTcpPairForBarrierTest(SOCKET* outHostSock, SOCKET* outClientSock)
{
    *outHostSock = INVALID_SOCKET;
    *outClientSock = INVALID_SOCKET;
    if (!NetworkInit()) return false;

    SOCKET listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSock == INVALID_SOCKET) return false;

    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    int addrLen = static_cast<int>(sizeof(addr));
    if (bind(listenSock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(listenSock, 2) != 0 ||
        getsockname(listenSock, reinterpret_cast<sockaddr*>(&addr), &addrLen) != 0) {
        closesocket(listenSock);
        return false;
    }

    SOCKET clientSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (clientSock == INVALID_SOCKET) {
        closesocket(listenSock);
        return false;
    }
    if (connect(clientSock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        closesocket(clientSock);
        closesocket(listenSock);
        return false;
    }
    SOCKET hostSock = accept(listenSock, nullptr, nullptr);
    closesocket(listenSock);
    if (hostSock == INVALID_SOCKET) {
        closesocket(clientSock);
        return false;
    }
    *outHostSock = hostSock;
    *outClientSock = clientSock;
    return true;
}

struct BarrierTestHostWorkerCtx {
    HostStagingBatch* batch = nullptr;
    int peerIdx = 0;
    int playerSlot = 2;
    SOCKET sock = INVALID_SOCKET;
    volatile bool cancelFlag = false;
    bool ok = false;
    uint32_t heartbeatsSent = 0u;
    bool testDoubleSettleOnFail = false;
};

DWORD WINAPI BarrierTestHostWorkerThread(LPVOID raw)
{
    BarrierTestHostWorkerCtx* ctx = static_cast<BarrierTestHostWorkerCtx*>(raw);
    BatchWorkerBarrierGuard barrierGuard(ctx->batch);
    bool fallback = false;
    ctx->ok = HostRunBatchPeerStep7BarrierUpgrade(
        ctx->batch, &barrierGuard, ctx->peerIdx, ctx->playerSlot, ctx->sock,
        4000u, 4000u, false, &fallback, &ctx->cancelFlag, &ctx->heartbeatsSent);
    if (!ctx->ok && ctx->testDoubleSettleOnFail) {
        // Prove SettleOnce() is idempotent even if invoked multiple times across failure paths.
        barrierGuard.SettleOnce();
        barrierGuard.SettleOnce();
    }
    if (ctx->ok) {
        EnterCriticalSection(&ctx->batch->barrierLock);
        ctx->batch->readyUpgrades[ctx->peerIdx].ready = true;
        ctx->batch->readyUpgrades[ctx->peerIdx].peerIdx = ctx->peerIdx;
        ctx->batch->readyUpgrades[ctx->peerIdx].playerSlot = ctx->playerSlot;
        LeaveCriticalSection(&ctx->batch->barrierLock);
    }
    return 0;
}

struct BarrierTestClientWorkerCtx {
    HostStagingBatch* batch = nullptr;
    SOCKET sock = INVALID_SOCKET;
    DWORD preReadyDelayMs = 0u;
    bool crashInsteadOfReady = false;
    bool ok = false;
    uint32_t heartbeatsReceived = 0u;
    bool sawHostDoneBeforeUpgrade = false;
    int settledCountAtUpgrade = 0;
};

DWORD WINAPI BarrierTestClientWorkerThread(LPVOID raw)
{
    BarrierTestClientWorkerCtx* ctx = static_cast<BarrierTestClientWorkerCtx*>(raw);
    if (ctx->preReadyDelayMs > 0u) {
        Sleep(ctx->preReadyDelayMs);
    }
    if (ctx->crashInsteadOfReady) {
        (void)SendMsg(ctx->sock, MSG_ABORT, 0, -1, "simulated_slow_peer_crash");
        NetworkShutdownSocket(ctx->sock);
        return 0;
    }
    if (!SendMsg(ctx->sock, MSG_READY, 7, SAVE_SYNC_STEP7_UPGRADE_CAPABLE, "client ready")) {
        return 0;
    }
    for (;;) {
        SessionMsg m = {};
        if (!RecvMsg(ctx->sock, &m)) {
            return 0;
        }
        if (m.code == MSG_STEP) {
            ++ctx->heartbeatsReceived;
            continue;
        }
        if (m.code == MSG_LOCKSTEP_UPGRADE) {
            EnterCriticalSection(&ctx->batch->barrierLock);
            ctx->sawHostDoneBeforeUpgrade = ctx->batch->hostLoadDone && !ctx->batch->hostLoadFailed;
            ctx->settledCountAtUpgrade = ctx->batch->barrierSettledCount;
            LeaveCriticalSection(&ctx->batch->barrierLock);
            ctx->ok = SendMsg(ctx->sock, MSG_LOCKSTEP_ACK, 7, 100, "lockstep ack") &&
                      NetworkPrepareLockstepSocket(ctx->sock);
            return 0;
        }
        return 0;
    }
}

bool VerifySyncBlockCommandGuardForBarrierTest()
{
    const int prevSession = Commands_GetSession();
    const bool prevSyncBlock = SyncBlock_IsActive();

    SyncBlock_SetActive(true, "barrier_test_sync_block");
    Commands_SetSession(COMMANDS_HOST);

    LsMoneyDelta delta = { 100.0, 50.0 };
    const bool blockedLocalTake = !Commands_TakeLocal() && !Commands_TakeUi();
    Commands_Submit(LS_CMD_MONEY, &delta, sizeof(delta));
    Commands_SubmitRemote(LS_CMD_MONEY, 2, &delta, sizeof(delta));
    const bool zeroDueDuringSyncBlock = !Commands_Due(42ULL);

    Commands_SetSession(prevSession);
    SyncBlock_SetActive(prevSyncBlock, nullptr);
    return blockedLocalTake && zeroDueDuringSyncBlock;
}

bool ExecuteTwoPeerBarrierTestScenario(bool crashSlowPeer)
{
    SOCKET hostSock2 = INVALID_SOCKET, clientSock2 = INVALID_SOCKET;
    SOCKET hostSock3 = INVALID_SOCKET, clientSock3 = INVALID_SOCKET;
    if (!CreateLoopbackTcpPairForBarrierTest(&hostSock2, &clientSock2)) return false;
    if (!CreateLoopbackTcpPairForBarrierTest(&hostSock3, &clientSock3)) {
        NetworkCloseSocket(hostSock2);
        NetworkCloseSocket(clientSock2);
        return false;
    }

    HostStagingBatch* batch = new HostStagingBatch();
    batch->joinTick = crashSlowPeer ? 77ULL : 42ULL;
    batch->barrierHeartbeatIntervalMs = 35u;
    batch->barrierWaitTimeoutMs = 4000u;

    const DWORD slowPeerDelayMs = crashSlowPeer ? 60u : 95u;
    const DWORD hostDoneDelayMs = crashSlowPeer ? 25u : 140u;

    BarrierTestHostWorkerCtx h2 = { batch, 0, 2, hostSock2, false, false, 0u, false };
    BarrierTestHostWorkerCtx h3 = { batch, 1, 3, hostSock3, false, false, 0u, crashSlowPeer };
    BarrierTestClientWorkerCtx c2 = { batch, clientSock2, 0u, false, false, 0u, false, 0 };
    BarrierTestClientWorkerCtx c3 = { batch, clientSock3, slowPeerDelayMs, crashSlowPeer, false, 0u, false, 0 };

    EnterCriticalSection(&batch->barrierLock);
    HANDLE thH2 = CreateThread(nullptr, 0, &BarrierTestHostWorkerThread, &h2, 0, nullptr);
    HANDLE thH3 = CreateThread(nullptr, 0, &BarrierTestHostWorkerThread, &h3, 0, nullptr);
    if (thH2) ++batch->spawnedCount;
    if (thH3) ++batch->spawnedCount;
    LeaveCriticalSection(&batch->barrierLock);
    WakeAllConditionVariable(&batch->barrierCv);

    HANDLE thC2 = CreateThread(nullptr, 0, &BarrierTestClientWorkerThread, &c2, 0, nullptr);
    HANDLE thC3 = CreateThread(nullptr, 0, &BarrierTestClientWorkerThread, &c3, 0, nullptr);

    Sleep(hostDoneDelayMs);
    MarkBatchHostLoadComplete(batch, true);

    HANDLE all[4] = { thH2, thH3, thC2, thC3 };
    bool allJoined = true;
    for (HANDLE h : all) {
        if (!h) {
            allJoined = false;
            continue;
        }
        if (WaitForSingleObject(h, 4000u) != WAIT_OBJECT_0) allJoined = false;
        CloseHandle(h);
    }

    bool ok = allJoined &&
              batch->spawnedCount == 2 &&
              batch->barrierSettledCount == 2 &&
              h2.ok && c2.ok &&
              c2.sawHostDoneBeforeUpgrade &&
              c2.settledCountAtUpgrade == 2 &&
              batch->readyUpgrades[0].ready;
    if (crashSlowPeer) {
        ok = ok && !h3.ok && !c3.ok && !batch->readyUpgrades[1].ready;
    } else {
        ok = ok && h3.ok && c3.ok &&
             h2.heartbeatsSent >= 1u &&
             c2.heartbeatsReceived >= 1u &&
             c3.sawHostDoneBeforeUpgrade &&
             c3.settledCountAtUpgrade == 2 &&
             batch->readyUpgrades[1].ready;
    }

    NetworkCloseSocket(hostSock2);
    NetworkCloseSocket(clientSock2);
    NetworkCloseSocket(hostSock3);
    NetworkCloseSocket(clientSock3);
    ReleaseHostStagingBatch(batch);
    return ok;
}

} // namespace

bool SaveSync_TestMultiPeerBatchBarrier()
{
    const TsmHost* prevHost = H;
    TsmHost fallbackHost = {};
    if (!prevHost || !prevHost->log) {
        fallbackHost.structSize = sizeof(fallbackHost);
        fallbackHost.log = &NoopBarrierTestLog;
        H = &fallbackHost;
    }
    const bool prevDisconnect = g_disconnectRequested;
    g_disconnectRequested = false;
    const bool ok = VerifySyncBlockCommandGuardForBarrierTest() &&
                    ExecuteTwoPeerBarrierTestScenario(false) &&
                    ExecuteTwoPeerBarrierTestScenario(true);
    g_disconnectRequested = prevDisconnect;
    H = prevHost;
    return ok;
}
