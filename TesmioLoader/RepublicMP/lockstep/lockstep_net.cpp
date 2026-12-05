// SPDX-License-Identifier: GPL-3.0-only
// See lockstep_net.h.
#include "lockstep_net.h"
#include "commands.h"
#include "../core/diag_log.h"
#include "../session/two_states.h"
#include "../determinism/determinism.h"
#include "../determinism/state_hash.h"
#include "../world_sync/vehicles/vehicle_soft_sync.h"
#include "../core/crash_upload.h"
#include "../transport/network.h"
#include "../transport/steam_p2p.h"
#include <deque>
#include <vector>
#include <atomic>
#include <string.h>
#include <stdio.h>

static std::atomic<uint16_t> g_testLockstepPortOverride{0};

static uint16_t EffectiveLockstepPort()
{
    const uint16_t p = g_testLockstepPortOverride.load(std::memory_order_acquire);
    return (p != 0) ? p : static_cast<uint16_t>(LOCKSTEP_PORT);
}

void LockstepNet_SetPortForTest(uint16_t port)
{
    g_testLockstepPortOverride.store(port, std::memory_order_release);
}

static void Locks();

void LockstepNet_Bind(const TsmHost* host)
{
    TsmBind(host);
    Locks();
}

enum LockstepMsgType {
    LS_GRANT = 1, // host -> player: LsGrant
    LS_CMD = 2,   // player -> host: LsCommandHead + payload
    LS_CMDS = 3,  // host -> player: LsCommandHead + payload
    LS_ACK = 4,   // player -> host: unsigned long long completed
    LS_HASH = 5,  // player -> host: LsHash
    LS_RESYNC = 6, // host -> player: the world is sent again (no payload)
    LS_PING = 11,  // either way: still here (LsPing; a request is answered with the same time)
    LS_DESYNC = 12, // host -> player: the first state difference (text)
    LS_CURSOR = 13, // either way: partner 3D cursor + optional map ping (LsCursor)
    LS_CLIENT_LOGS = 14, // player -> host: compressed client diagnostic log bundle
    LS_PAUSE = 7, // player -> host: a pause toggle
    LS_SPEED = 8, // player -> host: int speed
    LS_STATE = 9, // host -> player: LsState
    LS_BYE = 10,  // either way: leaving
};

#pragma pack(push, 1)
struct LsHeader { unsigned type; unsigned size; };
struct LsGrant { unsigned long long tick; int speed; };
struct LsCommandHead { unsigned long long afterTick; int kind; };
struct LsHash { unsigned long long tick; StateSummary s; };
static_assert(sizeof(LsHash) == 216u, "LsHash wire size must equal 8 + sizeof(StateSummary) == 216");
struct LsState { int paused; int speed; };
struct LsPing { ULONGLONG sentMs; unsigned char reply; };
struct LsCursorLegacy { float x, y, z; float camX, camZ; unsigned char isPing; };
struct LsCursor {
    float x, y, z;
    float camX, camZ;
    float camPos[3];
    float camLookAt[3];
    unsigned char isPing;
};
#pragma pack(pop)

#ifndef LS_MAX_PAYLOAD
#define LS_MAX_PAYLOAD (16u << 20)
#endif
#define LS_HASH_KEEP 32

struct LsMessage {
    unsigned type;
    std::vector<BYTE> data;
};

static SOCKET g_sock = INVALID_SOCKET;
static std::atomic<bool> g_isSteamP2P{false};
static volatile bool g_connected = false;
static bool g_isHost = false;
static HANDLE g_recvThread = nullptr;
static CRITICAL_SECTION g_inLock, g_sendLock;
static std::deque<LsMessage> g_inbox;
static PartnerCursorInfo g_partnerCursor = {};

// Host side.
static volatile unsigned long long g_playerCompleted = 0;
static int g_pauseToggles = 0;
static int g_speedRequest = 0;
struct OwnHash { unsigned long long tick; StateSummary s; bool valid; };
static OwnHash g_ownHashes[LS_HASH_KEEP];
static LsHash g_playerHashes[LS_HASH_KEEP];
static int g_playerHashCount = 0;
static char g_desync[256] = "";
static volatile unsigned long long g_lastMatched = 0; // the last tick both summaries matched
static int g_hardMismatchCount = 0;
static unsigned long long g_lastSoftDriftLogTick = 0;
static unsigned g_lastSoftDriftLogMask = 0;

// Player side.
static std::deque<LsGrant> g_grants;
static volatile bool g_resyncReceived = false; // set by the receive thread
static volatile ULONGLONG g_lastReceived = 0;    // GetTickCount64 of the last message
static bool g_hostStateKnown = false;
static LsState g_hostState = { 1, 1 };

// Both sides: the round trip of the last answered ping, the host's waits for the
// player (the admission window full) and the ticks granted so far.
static volatile ULONGLONG g_rttMs = 0;
static volatile bool g_rttKnown = false;
static volatile ULONGLONG g_lastStallMs = 0;
static volatile LONG g_stalls = 0;
static volatile unsigned long long g_lastGranted = 0;
static volatile LONG g_grantBacklog = 0; // the player's grants not run yet (for the interface)

static INIT_ONCE g_inLockOnce = INIT_ONCE_STATIC_INIT;
static INIT_ONCE g_sendLockOnce = INIT_ONCE_STATIC_INIT;

static void Locks()
{
    InitOnceExecuteOnce(&g_inLockOnce, [](PINIT_ONCE, PVOID p, PVOID*) -> BOOL {
        InitializeCriticalSection((CRITICAL_SECTION*)p);
        return TRUE;
    }, &g_inLock, nullptr);
    InitOnceExecuteOnce(&g_sendLockOnce, [](PINIT_ONCE, PVOID p, PVOID*) -> BOOL {
        InitializeCriticalSection((CRITICAL_SECTION*)p);
        return TRUE;
    }, &g_sendLock, nullptr);
}

static bool Send(unsigned type, const void* a, size_t na, const void* b = nullptr, size_t nb = 0)
{
    if (!g_connected) return false;
    LsHeader h = { type, (unsigned)(na + nb) };
    EnterCriticalSection(&g_sendLock);
    SOCKET s = g_sock;
    if (!g_connected || s == INVALID_SOCKET) {
        LeaveCriticalSection(&g_sendLock);
        return false;
    }
    static std::vector<unsigned char> s_sendBuf;
    s_sendBuf.resize(sizeof(h) + na + nb);
    memcpy(s_sendBuf.data(), &h, sizeof(h));
    if (na) memcpy(s_sendBuf.data() + sizeof(h), a, na);
    if (nb) memcpy(s_sendBuf.data() + sizeof(h) + na, b, nb);
    bool ok = NetworkSendExact(s, s_sendBuf.data(), s_sendBuf.size());
    LeaveCriticalSection(&g_sendLock);
    if (!ok && g_connected) {
        g_connected = false;
        Logf("republicmp  LOCKSTEP: send failed - the connection is lost");
    }
    return ok;
}

void LockstepNet_SendClientLogs(const char* reason)
{
    if (!g_connected || g_isHost || !TwoStates_GetSendClientLogs()) return;
    static ULONGLONG s_lastLogSendMs = 0;
    ULONGLONG now = GetTickCount64();
    bool isCrash = (reason && strcmp(reason, "CRASH") == 0);
    if (!isCrash && s_lastLogSendMs != 0 && (now - s_lastLogSendMs) < 5000ULL) return;
    s_lastLogSendMs = now;

    std::vector<unsigned char> bundle;
    if (DiagLog_BuildClientLogBundle(bundle, reason)) {
        Send(LS_CLIENT_LOGS, bundle.data(), bundle.size());
    }
}

static DWORD WINAPI RecvThread(LPVOID lpParam)
{
    const SOCKET sock = static_cast<SOCKET>(reinterpret_cast<uintptr_t>(lpParam));
    while (g_connected && sock != INVALID_SOCKET) {
        int ready = NetworkPollReadable(sock, 20);
        if (ready < 0) break;
        if (ready == 0) continue;
        if (!g_connected) break;
        LsHeader h;
        if (!NetworkRecvExact(sock, &h, sizeof(h)) || h.size > LS_MAX_PAYLOAD) break;
        LsMessage m;
        m.type = h.type;
        m.data.resize(h.size);
        if (h.size && !NetworkRecvExact(sock, m.data.data(), h.size)) break;
        g_lastReceived = GetTickCount64();
        if (h.type == LS_PING) {
            if (m.data.size() == sizeof(LsPing)) {
                LsPing p = *(const LsPing*)m.data.data();
                if (p.reply) {
                    ULONGLONG now = GetTickCount64();
                    g_rttMs = now >= p.sentMs ? now - p.sentMs : 0;
                    g_rttKnown = true;
                } else {
                    p.reply = 1;
                    Send(LS_PING, &p, sizeof(p));
                }
            }
            continue;
        }
        if (h.type == LS_CURSOR) {
            if (m.data.size() == sizeof(LsCursor)) {
                LsCursor c = *(const LsCursor*)m.data.data();
                ULONGLONG now = GetTickCount64();
                EnterCriticalSection(&g_inLock);
                g_partnerCursor.valid = true;
                g_partnerCursor.x = c.x;
                g_partnerCursor.y = c.y;
                g_partnerCursor.z = c.z;
                g_partnerCursor.camX = c.camX;
                g_partnerCursor.camZ = c.camZ;
                g_partnerCursor.camPos[0] = c.camPos[0];
                g_partnerCursor.camPos[1] = c.camPos[1];
                g_partnerCursor.camPos[2] = c.camPos[2];
                g_partnerCursor.camLookAt[0] = c.camLookAt[0];
                g_partnerCursor.camLookAt[1] = c.camLookAt[1];
                g_partnerCursor.camLookAt[2] = c.camLookAt[2];
                g_partnerCursor.lastUpdateMs = now;
                if (c.isPing) {
                    g_partnerCursor.hasPing = true;
                    g_partnerCursor.pingX = c.x;
                    g_partnerCursor.pingY = c.y;
                    g_partnerCursor.pingZ = c.z;
                    g_partnerCursor.pingReceivedMs = now;
                    g_partnerCursor.pingSeq++;
                }
                LeaveCriticalSection(&g_inLock);
            } else if (m.data.size() == sizeof(LsCursorLegacy)) {
                LsCursorLegacy c = *(const LsCursorLegacy*)m.data.data();
                ULONGLONG now = GetTickCount64();
                EnterCriticalSection(&g_inLock);
                g_partnerCursor.valid = true;
                g_partnerCursor.x = c.x;
                g_partnerCursor.y = c.y;
                g_partnerCursor.z = c.z;
                g_partnerCursor.camX = c.camX;
                g_partnerCursor.camZ = c.camZ;
                g_partnerCursor.camPos[0] = c.camX;
                g_partnerCursor.camPos[1] = 160.0f;
                g_partnerCursor.camPos[2] = c.camZ;
                g_partnerCursor.camLookAt[0] = c.camX;
                g_partnerCursor.camLookAt[1] = 20.0f;
                g_partnerCursor.camLookAt[2] = c.camZ;
                g_partnerCursor.lastUpdateMs = now;
                if (c.isPing) {
                    g_partnerCursor.hasPing = true;
                    g_partnerCursor.pingX = c.x;
                    g_partnerCursor.pingY = c.y;
                    g_partnerCursor.pingZ = c.z;
                    g_partnerCursor.pingReceivedMs = now;
                    g_partnerCursor.pingSeq++;
                }
                LeaveCriticalSection(&g_inLock);
            }
            continue;
        }
        if (h.type == LS_CLIENT_LOGS) {
            if (g_isHost && !m.data.empty()) {
                DiagLog_SaveRemoteClientLogBundle(m.data.data(), m.data.size());
            }
            continue;
        }
        if (h.type == LS_DESYNC) {
            char desyncBuf[256] = "";
            const size_t n = m.data.size() < sizeof(g_desync) - 1 ? m.data.size() : sizeof(g_desync) - 1;
            Locks();
            EnterCriticalSection(&g_inLock);
            for (size_t i = 0; i < n; ++i) g_desync[i] = static_cast<char>(m.data[i]);
            g_desync[n] = '\0';
            strncpy_s(desyncBuf, sizeof(desyncBuf), g_desync, _TRUNCATE);
            LeaveCriticalSection(&g_inLock);
            Logf("republicmp  LOCKSTEP: the host reports - %s", desyncBuf);
            unsigned long long tick = 0;
            if (sscanf_s(desyncBuf, "the games differ after tick %llu", &tick) == 1) Determinism_DumpMoneyTrace(tick);
            // Fall through to g_inbox so the game thread logs per-object DESYNC breakdown and uploads Client logs safely.
        }
        if (h.type == LS_BYE) {
            Logf("republicmp  LOCKSTEP: the other player left");
            break;
        }
        // Noted here, not in the game thread's poll: the host closes the
        // connection right after it.
        if (h.type == LS_RESYNC) {
            g_resyncReceived = true;
            continue;
        }
        EnterCriticalSection(&g_inLock);
        g_inbox.push_back(std::move(m));
        LeaveCriticalSection(&g_inLock);
    }
    if (g_connected) Logf("republicmp  LOCKSTEP: the connection is closed");
    g_connected = false;
    return 0;
}

static void ResetState()
{
    EnterCriticalSection(&g_inLock);
    g_inbox.clear();
    g_grants.clear();
    memset(&g_partnerCursor, 0, sizeof(g_partnerCursor));
    g_playerCompleted = 0;
    g_pauseToggles = 0;
    g_speedRequest = 0;
    memset(g_ownHashes, 0, sizeof(g_ownHashes));
    g_playerHashCount = 0;
    g_desync[0] = 0;
    g_lastMatched = 0;
    g_hardMismatchCount = 0;
    g_lastSoftDriftLogTick = 0;
    g_lastSoftDriftLogMask = 0;
    g_hostStateKnown = false;
    g_hostState.paused = 1;
    g_hostState.speed = 1;
    g_resyncReceived = false;
    g_lastReceived = GetTickCount64();
    g_rttMs = 0;
    g_rttKnown = false;
    g_lastStallMs = 0;
    g_stalls = 0;
    g_lastGranted = 0;
    g_grantBacklog = 0;
    g_isSteamP2P.store(false, std::memory_order_release);
    LeaveCriticalSection(&g_inLock);
}

static bool Started(SOCKET s, bool host)
{
    if (s == INVALID_SOCKET) return false;
    ResetState();
    g_sock = s;
    g_isSteamP2P.store(SteamP2P_IsSteamSocket(s), std::memory_order_release);
    g_isHost = host;
    g_connected = true;
    g_recvThread = CreateThread(nullptr, 0, RecvThread,
                                reinterpret_cast<LPVOID>(static_cast<uintptr_t>(s)), 0, nullptr);
    Logf("republicmp  LOCKSTEP: connected as %s", host ? "host" : "player");
    return true;
}

bool LockstepNet_Host(DWORD timeoutMs, volatile bool* cancel)
{
    Locks();
    LockstepNet_Close();
    if (!NetworkInit()) return false;
    return Started(NetworkHostAcceptOne(EffectiveLockstepPort(), timeoutMs, 0, cancel), true);
}

bool LockstepNet_Join(const char* hostIp, DWORD timeoutMs, volatile bool* cancel)
{
    Locks();
    LockstepNet_Close();
    if (!NetworkInit()) return false;
    ULONGLONG start = GetTickCount64();
    const uint16_t port = EffectiveLockstepPort();
    for (;;) {
        SOCKET s = NetworkConnect(hostIp, port, 5000, 0, cancel);
        if (s != INVALID_SOCKET) return Started(s, false);
        if ((cancel && *cancel) || GetTickCount64() - start > timeoutMs) return false;
        Sleep(500); // the host listens once its own load is done
    }
}

void LockstepNet_Close()
{
    Locks();
    SOCKET curSock = (SOCKET)InterlockedCompareExchange64((volatile LONG64*)&g_sock, 0, 0);
    if (curSock != INVALID_SOCKET && g_connected) {
        if (!g_isHost) LockstepNet_SendClientLogs("DISCONNECT");
        Send(LS_BYE, nullptr, 0);
    }
    EnterCriticalSection(&g_sendLock);
    g_connected = false;
    SOCKET s = (SOCKET)InterlockedExchange64((volatile LONG64*)&g_sock, (LONG64)INVALID_SOCKET);
    if (s != INVALID_SOCKET) {
        NetworkShutdownSocket(s, SD_SEND);
    }
    LeaveCriticalSection(&g_sendLock);

    HANDLE h = InterlockedExchangePointer(&g_recvThread, nullptr);
    if (h) {
        if (GetThreadId(h) != GetCurrentThreadId()) {
            if (WaitForSingleObject(h, 500) == WAIT_TIMEOUT && s != INVALID_SOCKET) {
                NetworkCloseSocket(s);
                s = INVALID_SOCKET;
                WaitForSingleObject(h, 5000);
            }
        }
        CloseHandle(h);
    }
    if (s != INVALID_SOCKET) {
        NetworkDrainReadable(s);
        NetworkCloseSocket(s);
    }
    g_isHost = false;
    EnterCriticalSection(&g_inLock);
    memset(&g_partnerCursor, 0, sizeof(g_partnerCursor));
    LeaveCriticalSection(&g_inLock);
}

void LockstepNet_ResetTelemetry()
{
    Locks();
    if (g_connected) return;
    ResetState();
}

bool LockstepNet_IsConnected() { return g_connected; }
bool LockstepNet_IsHost() { return g_isHost; }
bool LockstepNet_IsSteamP2P() { return g_isSteamP2P.load(std::memory_order_acquire); }

bool LockstepNet_FormatTransportDiag(char* out, size_t outCap)
{
    if (!out || outCap == 0) return false;
    out[0] = '\0';
    Locks();
    EnterCriticalSection(&g_sendLock);
    const SOCKET s = g_sock;
    LeaveCriticalSection(&g_sendLock);
    return NetworkFormatSocketDiag(s, out, outCap);
}
static bool IsDesynced()
{
    Locks();
    EnterCriticalSection(&g_inLock);
    const bool d = (g_desync[0] != '\0');
    LeaveCriticalSection(&g_inLock);
    return d;
}
const char* LockstepNet_Desync()
{
    Locks();
    static thread_local char t_desyncCopy[256] = "";
    EnterCriticalSection(&g_inLock);
    strncpy_s(t_desyncCopy, sizeof(t_desyncCopy), g_desync, _TRUNCATE);
    LeaveCriticalSection(&g_inLock);
    return t_desyncCopy;
}
unsigned long long LockstepNet_LastMatchedTick() { return g_lastMatched; }

// ---------------------------------------------------------------------------
// State comparison (host)
// ---------------------------------------------------------------------------

static void EvaluateStateSummaryDiff(const StateSummary& a, const StateSummary& b,
                                     bool& bldSoftDiff, bool& conSoftDiff,
                                     bool& vehLogicalDiff, bool& vehPosDiff,
                                     bool& citSoftDiff, bool& moneyDiff,
                                     char* what, size_t whatSize)
{
    bool bldCountDiff = (a.buildings != b.buildings);
    bldSoftDiff  = (!bldCountDiff && a.hashBuildings != b.hashBuildings);
    bool conCountDiff = (a.constructions != b.constructions);
    conSoftDiff  = (!conCountDiff && a.hashConstructions != b.hashConstructions);
    bool vehCountDiff = (a.vehicles != b.vehicles);
    vehLogicalDiff = (!vehCountDiff && a.hashVehicles != b.hashVehicles);
    vehPosDiff   = (!vehCountDiff && a.hashVehiclesPos != b.hashVehiclesPos);
    bool citCountDiff = (a.citizens != b.citizens);
    citSoftDiff  = (!citCountDiff && a.hashCitizens != b.hashCitizens);
    bool netDiff      = (a.hashNetworks != b.hashNetworks);
    bool lineDiff     = (a.lines != b.lines || a.hashLines != b.hashLines);
    bool loanDiff     = (a.loans != b.loans || a.hashLoans != b.hashLoans);
    bool researchDiff = (a.hashResearch != b.hashResearch);
    bool spaceDiff    = (a.hashSpace != b.hashSpace);
    moneyDiff    = (fabs(a.rub - b.rub) > 0.05 || fabs(a.usd - b.usd) > 0.05 ||
                    fabs(a.rubState[0] - b.rubState[0]) > 0.05 || fabs(a.rubState[1] - b.rubState[1]) > 0.05 ||
                    fabs(a.usdState[0] - b.usdState[0]) > 0.05 || fabs(a.usdState[1] - b.usdState[1]) > 0.05);

    what[0] = '\0';
    if (a.hashClock != b.hashClock) strcat_s(what, whatSize, "clock ");
    if (bldCountDiff)               strcat_s(what, whatSize, "buildings ");
    if (conCountDiff)               strcat_s(what, whatSize, "constructions ");
    if (vehCountDiff)               strcat_s(what, whatSize, "vehicles ");
    if (citCountDiff)               strcat_s(what, whatSize, "citizens ");
    if (netDiff)                    strcat_s(what, whatSize, "networks ");
    if (lineDiff)                   strcat_s(what, whatSize, "lines ");
    if (loanDiff)                   strcat_s(what, whatSize, "loans ");
    if (researchDiff)               strcat_s(what, whatSize, "research ");
    if (spaceDiff)                  strcat_s(what, whatSize, "space ");
    if (fabs(a.rub - b.rub) > 1.0 || fabs(a.usd - b.usd) > 1.0 ||
        fabs(a.rubState[0] - b.rubState[0]) > 1.0 || fabs(a.rubState[1] - b.rubState[1]) > 1.0 ||
        fabs(a.usdState[0] - b.usdState[0]) > 1.0 || fabs(a.usdState[1] - b.usdState[1]) > 1.0) {
        strcat_s(what, whatSize, "money ");
    }
    if (vehLogicalDiff)             strcat_s(what, whatSize, "veh-logical ");
    if (bldSoftDiff)               strcat_s(what, whatSize, "bld-storage ");
    if (conSoftDiff)               strcat_s(what, whatSize, "con-progress ");
    if (citSoftDiff)               strcat_s(what, whatSize, "citizens-state ");
}

bool LockstepNet_CompareSummaryForTest(const StateSummary& a, const StateSummary& b, char* outWhat, size_t whatSize)
{
    if (!outWhat || whatSize == 0) return false;
    bool bldSoft = false, conSoft = false, vehLog = false, vehPos = false, citSoft = false, mon = false;
    EvaluateStateSummaryDiff(a, b, bldSoft, conSoft, vehLog, vehPos, citSoft, mon, outWhat, whatSize);
    return outWhat[0] != '\0';
}

static void LogDesyncSummaryLines(const StateSummary& a, const StateSummary& b)
{
    if (!H || !H->log) return;
    Logf("republicmp  LOCKSTEP:   counts host(bld=%d con=%d veh=%d cit=%d line=%d loan=%d) vs player(bld=%d con=%d veh=%d cit=%d line=%d loan=%d)",
         a.buildings, a.constructions, a.vehicles, a.citizens, a.lines, a.loans,
         b.buildings, b.constructions, b.vehicles, b.citizens, b.lines, b.loans);
    Logf("republicmp  LOCKSTEP:   money host(rub=%.2f usd=%.2f W_rub=%.2f E_rub=%.2f) vs player(rub=%.2f usd=%.2f W_rub=%.2f E_rub=%.2f)",
         a.rub, a.usd, a.rubState[0], a.rubState[1],
         b.rub, b.usd, b.rubState[0], b.rubState[1]);
    Logf("republicmp  LOCKSTEP:   hashes host(clk=%016llX bld=%016llX con=%016llX veh=%016llX cit=%016llX net=%016llX line=%016llX loan=%016llX res=%016llX spc=%016llX) vs player(clk=%016llX bld=%016llX con=%016llX veh=%016llX cit=%016llX net=%016llX line=%016llX loan=%016llX res=%016llX spc=%016llX)",
         a.hashClock, a.hashBuildings, a.hashConstructions, a.hashVehicles, a.hashCitizens, a.hashNetworks, a.hashLines, a.hashLoans, a.hashResearch, a.hashSpace,
         b.hashClock, b.hashBuildings, b.hashConstructions, b.hashVehicles, b.hashCitizens, b.hashNetworks, b.hashLines, b.hashLoans, b.hashResearch, b.hashSpace);
}

static void CompareSummaryPair(unsigned long long tick, const StateSummary& a, const StateSummary& b)
{
    if (IsDesynced()) return;

    char what[256] = "";
    bool bldSoftDiff = false, conSoftDiff = false, vehLogicalDiff = false, vehPosDiff = false, citSoftDiff = false, moneyDiff = false;
    EvaluateStateSummaryDiff(a, b, bldSoftDiff, conSoftDiff, vehLogicalDiff, vehPosDiff, citSoftDiff, moneyDiff, what, sizeof(what));

    if (bldSoftDiff || conSoftDiff || vehLogicalDiff || vehPosDiff || citSoftDiff || moneyDiff) {
        VehicleSoftSync_RequestImmediate();
        const unsigned curMask =
            (bldSoftDiff ? 1u : 0u) |
            (conSoftDiff ? 2u : 0u) |
            (vehLogicalDiff ? 4u : 0u) |
            (vehPosDiff ? 8u : 0u) |
            (citSoftDiff ? 16u : 0u) |
            (moneyDiff ? 32u : 0u);
        const bool timerElapsed = (tick >= g_lastSoftDriftLogTick + 300);
        const bool newFlagActivated = ((curMask & ~g_lastSoftDriftLogMask) != 0u);
        if (timerElapsed || newFlagActivated) {
            if (timerElapsed) {
                g_lastSoftDriftLogTick = tick;
                g_lastSoftDriftLogMask = curMask;
            } else {
                g_lastSoftDriftLogMask |= curMask;
            }
            if (H && H->log) {
                Logf("republicmp  SOFT_SYNC: tick %llu in-transit drift (bldSoft=%d conSoft=%d vehLogic=%d vehPos=%d citSoft=%d money=%d, buildings %d/%d con %d/%d vehicles %d/%d cargo %.2f/%.2f citizens %d/%d age %.1f/%.1f rub %.2f/%.2f) - healing via LS_CMD_VEHICLE_SOFT_SYNC",
                     tick, (int)bldSoftDiff, (int)conSoftDiff, (int)vehLogicalDiff, (int)vehPosDiff, (int)citSoftDiff, (int)moneyDiff,
                     a.buildings, b.buildings, a.constructions, b.constructions, a.vehicles, b.vehicles, a.cargoTotal, b.cargoTotal,
                     a.citizens, b.citizens, a.ageTotal, b.ageTotal, a.rub, b.rub);
            }
        }
    }

    if (!what[0]) {
        g_hardMismatchCount = 0;
        g_lastMatched = tick;
        return;
    }

    VehicleSoftSync_RequestImmediate();
    if (++g_hardMismatchCount < 3) {
        if (H && H->log) {
            Logf("republicmp  LOCKSTEP: transient %sdifference after tick %llu (%d/3) - awaiting soft sync convergence (prod %.2f/%.2f storage %.2f/%.2f cargo %.2f/%.2f rub %.2f/%.2f usd %.2f/%.2f)",
                 what, tick, g_hardMismatchCount,
                 a.productionTotal, b.productionTotal, a.storageTotal, b.storageTotal,
                 a.cargoTotal, b.cargoTotal, a.rub, b.rub, a.usd, b.usd);
        }
        if (g_hardMismatchCount == 1) {
            LogDesyncSummaryLines(a, b);
        }
        return;
    }

    char desyncBuf[256] = "";
    _snprintf_s(desyncBuf, sizeof(desyncBuf), _TRUNCATE, "the games differ after tick %llu: %s", tick, what);
    Locks();
    EnterCriticalSection(&g_inLock);
    memcpy(g_desync, desyncBuf, sizeof(g_desync));
    LeaveCriticalSection(&g_inLock);
    if (H && H->log) {
        Logf("republicmp  LOCKSTEP: DESYNC - %s", desyncBuf);
    }
    LogDesyncSummaryLines(a, b);
    StateHash_LogDesyncBreakdown(what, tick);
    Send(LS_DESYNC, desyncBuf, strlen(desyncBuf)); // the player shows it too
    Determinism_DumpMoneyTrace(tick);
    CrashUpload_NotifyDesyncAsync(desyncBuf, tick);
}

static void Compare(const LsHash& theirs)
{
    if (IsDesynced()) return;
    const OwnHash* mine = nullptr;
    for (const OwnHash& h : g_ownHashes)
        if (h.valid && h.tick == theirs.tick) mine = &h;
    if (!mine) {
        if (g_playerHashCount < LS_HASH_KEEP) g_playerHashes[g_playerHashCount++] = theirs;
        return;
    }
    CompareSummaryPair(theirs.tick, mine->s, theirs.s);
}

void LockstepNet_ResetCompareForTest()
{
    Locks();
    EnterCriticalSection(&g_inLock);
    g_desync[0] = '\0';
    LeaveCriticalSection(&g_inLock);
    g_hardMismatchCount = 0;
    g_lastMatched = 0;
    g_lastSoftDriftLogTick = 0;
    g_lastSoftDriftLogMask = 0;
}

void LockstepNet_CompareSummariesForTest(unsigned long long tick, const StateSummary& hostSum, const StateSummary& playerSum)
{
    CompareSummaryPair(tick, hostSum, playerSum);
}

void LockstepNet_StateAfter(unsigned long long tick, const StateSummary& s)
{
    if (!g_connected) return;
    if (!g_isHost) {
        LsHash h = { tick, s };
        Send(LS_HASH, &h, sizeof(h));
        return;
    }
    OwnHash& slot = g_ownHashes[(tick / LOCKSTEP_HASH_TICKS) % LS_HASH_KEEP];
    slot.tick = tick;
    slot.s = s;
    slot.valid = true;
    // A player summary that came first (it should not, the player is behind).
    for (int i = 0; i < g_playerHashCount; i++) {
        if (g_playerHashes[i].tick != tick) continue;
        LsHash h = g_playerHashes[i];
        g_playerHashes[i] = g_playerHashes[--g_playerHashCount];
        Compare(h);
        break;
    }
}

// ---------------------------------------------------------------------------
// Game thread
// ---------------------------------------------------------------------------

void LockstepNet_Poll()
{
    Locks();
    std::deque<LsMessage> in;
    EnterCriticalSection(&g_inLock);
    in.swap(g_inbox);
    LeaveCriticalSection(&g_inLock);
    for (LsMessage& m : in) {
        const BYTE* p = m.data.data();
        size_t n = m.data.size();
        switch (m.type) {
        case LS_GRANT:
            if (n == sizeof(LsGrant)) {
                EnterCriticalSection(&g_inLock);
                g_grants.push_back(*(const LsGrant*)p);
                g_grantBacklog = (LONG)g_grants.size();
                LeaveCriticalSection(&g_inLock);
            }
            break;
        case LS_CMD:
            if (n >= sizeof(LsCommandHead))
                Commands_SubmitRemote(((const LsCommandHead*)p)->kind, p + sizeof(LsCommandHead), n - sizeof(LsCommandHead));
            break;
        case LS_CMDS:
            if (n >= sizeof(LsCommandHead))
                Commands_Receive(((const LsCommandHead*)p)->kind, ((const LsCommandHead*)p)->afterTick,
                                 p + sizeof(LsCommandHead), n - sizeof(LsCommandHead));
            break;
        case LS_ACK:
            if (n == sizeof(unsigned long long) && *(const unsigned long long*)p > g_playerCompleted)
                g_playerCompleted = *(const unsigned long long*)p;
            break;
        case LS_HASH:
            if (n == sizeof(LsHash)) Compare(*(const LsHash*)p);
            break;
        case LS_PAUSE:
            g_pauseToggles++;
            break;
        case LS_SPEED:
            if (n == sizeof(int)) g_speedRequest = *(const int*)p;
            break;
        case LS_STATE:
            if (n == sizeof(LsState)) {
                g_hostState = *(const LsState*)p;
                g_hostStateKnown = true;
            }
            break;
        case LS_DESYNC: {
            char desyncBuf[256] = "";
            size_t copyLen = n < sizeof(desyncBuf) - 1 ? n : sizeof(desyncBuf) - 1;
            if (copyLen > 0) memcpy(desyncBuf, p, copyLen);
            desyncBuf[copyLen] = '\0';
            unsigned long long tick = 0;
            sscanf_s(desyncBuf, "the games differ after tick %llu", &tick);
            StateHash_LogDesyncBreakdown(desyncBuf, tick);
            LockstepNet_SendClientLogs("DESYNC");
            CrashUpload_NotifyDesyncAsync(desyncBuf, tick);
            break;
        }
        }
    }
}

int LockstepNet_ComputeEffectiveWindow(bool haveRtt, unsigned long long rttMs)
{
    if (!haveRtt) return 8;
    if (rttMs >= 300ULL) return 16;
    const int win = 4 + static_cast<int>((rttMs + 24ULL) / 25ULL);
    if (win < 6) return 6;
    if (win > 16) return 16;
    return win;
}

int LockstepNet_EffectiveWindow()
{
    unsigned long long rttMs = 0;
    const bool haveRtt = LockstepNet_RoundTrip(&rttMs);
    return LockstepNet_ComputeEffectiveWindow(haveRtt, rttMs);
}

bool LockstepNet_MayRun(unsigned long long tick)
{
    const unsigned long long effWindow = static_cast<unsigned long long>(LockstepNet_EffectiveWindow());
    bool may = g_connected && g_playerCompleted + effWindow >= tick;
    if (!may && g_connected) {
        ULONGLONG now = GetTickCount64();
        if (now - g_lastStallMs > 1000) {
            InterlockedIncrement(&g_stalls); // one per second of waiting
            g_lastStallMs = now;
        }
    }
    return may;
}

void LockstepNet_Grant(unsigned long long tick, int speed)
{
    g_lastGranted = tick;
    LsGrant g = { tick, speed };
    Send(LS_GRANT, &g, sizeof(g));
}

int LockstepNet_TakePauseToggles()
{
    int n = g_pauseToggles;
    g_pauseToggles = 0;
    return n;
}

int LockstepNet_TakeSpeedRequest()
{
    int s = g_speedRequest;
    g_speedRequest = 0;
    return s;
}

void LockstepNet_SendState(bool paused, int speed)
{
    LsState s = { paused ? 1 : 0, speed };
    Send(LS_STATE, &s, sizeof(s));
}

int LockstepNet_GrantBacklog(unsigned long long nextTick)
{
    Locks();
    EnterCriticalSection(&g_inLock);
    while (!g_grants.empty() && g_grants.front().tick < nextTick) g_grants.pop_front();
    g_grantBacklog = (LONG)g_grants.size();
    int count = (g_grants.empty() || g_grants.front().tick != nextTick) ? 0 : (int)g_grants.size();
    LeaveCriticalSection(&g_inLock);
    return count;
}

bool LockstepNet_TakeGrant(unsigned long long tick, int* speed)
{
    Locks();
    EnterCriticalSection(&g_inLock);
    while (!g_grants.empty() && g_grants.front().tick < tick) g_grants.pop_front();
    if (g_grants.empty() || g_grants.front().tick != tick) {
        LeaveCriticalSection(&g_inLock);
        return false;
    }
    *speed = g_grants.front().speed;
    g_grants.pop_front();
    g_grantBacklog = (LONG)g_grants.size();
    LeaveCriticalSection(&g_inLock);
    return true;
}

void LockstepNet_Ping()
{
    LsPing p = { GetTickCount64(), 0 };
    Send(LS_PING, &p, sizeof(p));
}

bool LockstepNet_RoundTrip(unsigned long long* ms)
{
    *ms = g_rttMs;
    return g_rttKnown;
}

LockstepFlow LockstepNet_Flow()
{
    LockstepFlow f = {};
    f.stalls = (int)g_stalls;
    ULONGLONG stallMs = g_lastStallMs;
    ULONGLONG now = GetTickCount64();
    f.msSinceStall = stallMs ? (now >= stallMs ? now - stallMs : 0) : ~0ull;
    if (g_isHost) {
        unsigned long long granted = g_lastGranted;
        unsigned long long completed = g_playerCompleted;
        f.behind = granted > completed ? granted - completed : 0;
    } else {
        f.behind = (unsigned long long)g_grantBacklog;
    }
    return f;
}

ULONGLONG LockstepNet_MsSinceReceived()
{
    ULONGLONG last = g_lastReceived;
    ULONGLONG now = GetTickCount64();
    return now >= last ? now - last : 0;
}

void LockstepNet_SendResync()
{
    Send(LS_RESYNC, nullptr, 0);
}

bool LockstepNet_TakeResync()
{
    if (!g_resyncReceived) return false;
    g_resyncReceived = false;
    return true;
}

void LockstepNet_Ack(unsigned long long completed)
{
    Send(LS_ACK, &completed, sizeof(completed));
}

void LockstepNet_SendPauseToggle()
{
    Send(LS_PAUSE, nullptr, 0);
}

void LockstepNet_SendSpeed(int speed)
{
    Send(LS_SPEED, &speed, sizeof(speed));
}

bool LockstepNet_HostState(bool* paused, int* speed)
{
    if (!g_hostStateKnown) return false;
    *paused = g_hostState.paused != 0;
    *speed = g_hostState.speed;
    return true;
}

void LockstepNet_SendCommand(int kind, unsigned long long afterTick, const void* data, size_t size)
{
    LsCommandHead h = { afterTick, kind };
    Send(g_isHost ? LS_CMDS : LS_CMD, &h, sizeof(h), data, size);
}

void LockstepNet_SendCursor(float x, float y, float z,
                            const float camPos[3], const float camLookAt[3],
                            bool isPing)
{
    if (!g_connected) return;
    LsCursor c = {};
    c.x = x;
    c.y = y;
    c.z = z;
    if (camLookAt) {
        c.camX = camLookAt[0];
        c.camZ = camLookAt[2];
        c.camLookAt[0] = camLookAt[0];
        c.camLookAt[1] = camLookAt[1];
        c.camLookAt[2] = camLookAt[2];
    }
    if (camPos) {
        c.camPos[0] = camPos[0];
        c.camPos[1] = camPos[1];
        c.camPos[2] = camPos[2];
    }
    c.isPing = (unsigned char)(isPing ? 1 : 0);
    Send(LS_CURSOR, &c, sizeof(c));
}

void LockstepNet_SendCursor(float x, float y, float z, float camX, float camZ, bool isPing)
{
    float p[3] = { camX, 160.0f, camZ };
    float l[3] = { camX, 20.0f, camZ };
    LockstepNet_SendCursor(x, y, z, p, l, isPing);
}

PartnerCursorInfo LockstepNet_GetPartnerCursor()
{
    PartnerCursorInfo out = {};
    if (!g_connected) return out;
    Locks();
    EnterCriticalSection(&g_inLock);
    out = g_partnerCursor;
    LeaveCriticalSection(&g_inLock);
    return out;
}
