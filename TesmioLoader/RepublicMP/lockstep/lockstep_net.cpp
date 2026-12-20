// SPDX-License-Identifier: GPL-3.0-only
// See lockstep_net.h.
#include "lockstep_net.h"
#include "commands.h"
#include "../core/diag_log.h"
#include "../session/coop_plugin_sync.h"
#include "../session/two_states.h"
#include "../determinism/determinism.h"
#include "../determinism/state_hash.h"
#include "../world_sync/vehicles/vehicle_soft_sync.h"
#include "../core/crash_upload.h"
#include "../transport/network.h"
#include "../transport/steam_p2p.h"
#include <algorithm>
#include <atomic>
#include <deque>
#include <vector>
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
static_assert(sizeof(LsHash) == 224u, "LsHash wire size must equal 8 + sizeof(StateSummary) == 224");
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

static constexpr size_t kLsMessageInlineCap = 64u;

struct LsMessage {
    unsigned type = 0;
    uint32_t size = 0;
    TsmSmallByteBuf<kLsMessageInlineCap, uint32_t> buf;

    LsMessage() = default;
    LsMessage(const LsMessage&) = default;
    LsMessage& operator=(const LsMessage&) = default;
    LsMessage(LsMessage&& other) noexcept
        : type(other.type), size(other.size), buf(std::move(other.buf))
    {
        other.type = 0;
        other.size = 0;
    }
    LsMessage& operator=(LsMessage&& other) noexcept
    {
        if (this != &other) {
            type = other.type;
            size = other.size;
            buf = std::move(other.buf);
            other.type = 0;
            other.size = 0;
        }
        return *this;
    }

    bool Resize(size_t n)
    {
        if (n > LS_MAX_PAYLOAD) return false;
        size = static_cast<uint32_t>(n);
        if (n <= kLsMessageInlineCap) {
            buf.size = size;
            buf.heap.clear();
            return true;
        }
        buf.size = size;
        buf.heap.resize(n);
        return true;
    }

    bool Assign(unsigned msgType, const void* a, size_t na, const void* b = nullptr, size_t nb = 0)
    {
        if (na > LS_MAX_PAYLOAD || nb > LS_MAX_PAYLOAD - na) return false;
        type = msgType;
        size = static_cast<uint32_t>(na + nb);
        return buf.AssignTwo(a, na, b, nb);
    }

    BYTE* Data() { return buf.MutableData(); }
    const BYTE* Data() const { return buf.Data(); }
    size_t Size() const { return buf.Size(); }
    bool Empty() const { return buf.Empty(); }
    bool IsInline() const { return buf.IsInline(); }
};

static SOCKET g_sock = INVALID_SOCKET;
static std::atomic<bool> g_isSteamP2P{false};
static std::atomic<bool> g_connected{false};
static bool g_isHost = false;
static HANDLE g_recvThread = nullptr;
static HANDLE g_sendThread = nullptr;
static CRITICAL_SECTION g_inLock, g_sendLock;
static CONDITION_VARIABLE g_sendCv = CONDITION_VARIABLE_INIT;
static std::vector<LsMessage> g_inbox;
static std::atomic<bool> g_inboxNonEmpty{false};
static std::vector<LsMessage> g_ctrlSendQueue;
static std::deque<LsMessage> g_bulkSendQueue;
static bool g_sendCloseRequested = false;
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
static unsigned long long g_lastVehPosOnlyImmediateTick = 0;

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
        InitializeConditionVariable(&g_sendCv);
        return TRUE;
    }, &g_sendLock, nullptr);
}

static bool SendExactChunkedOnSendThread(SOCKET sock, const LsMessage& m)
{
    if (!g_connected.load(std::memory_order_acquire)) return false;
    const LsHeader h = { m.type, m.size };
    if (!NetworkSendExact(sock, &h, sizeof(h))) return false;
    const BYTE* ptr = m.Data();
    size_t sent = 0;
    const size_t total = m.Size();
    static constexpr size_t kBulkChunkBytes = 32768u;
    while (sent < total) {
        const size_t chunk = std::min(total - sent, kBulkChunkBytes);
        if (!NetworkSendExact(sock, ptr + sent, chunk)) return false;
        sent += chunk;
    }
    return true;
}

static DWORD WINAPI SendThread(LPVOID lpParam)
{
    const SOCKET sock = static_cast<SOCKET>(reinterpret_cast<uintptr_t>(lpParam));
    std::vector<LsMessage> ctrlSendBatch;
    std::vector<unsigned char> wireBatch;
    wireBatch.reserve(4096u);
    for (;;) {
        ctrlSendBatch.clear();
        LsMessage bulkMsg;
        bool haveBulk = false;

        EnterCriticalSection(&g_sendLock);
        while (g_ctrlSendQueue.empty() && g_bulkSendQueue.empty() &&
               !g_sendCloseRequested && g_connected.load(std::memory_order_acquire)) {
            SleepConditionVariableCS(&g_sendCv, &g_sendLock, INFINITE);
        }
        if (!g_connected.load(std::memory_order_acquire)) {
            LeaveCriticalSection(&g_sendLock);
            return 0;
        }
        if (!g_ctrlSendQueue.empty()) {
            ctrlSendBatch.swap(g_ctrlSendQueue);
        } else if (!g_bulkSendQueue.empty()) {
            bulkMsg = std::move(g_bulkSendQueue.front());
            g_bulkSendQueue.pop_front();
            haveBulk = true;
        } else {
            const bool sendBye = g_sendCloseRequested && g_connected.load(std::memory_order_acquire);
            LeaveCriticalSection(&g_sendLock);
            if (sendBye) {
                const LsHeader byeHdr = { LS_BYE, 0u };
                (void)NetworkSendExact(sock, &byeHdr, sizeof(byeHdr));
            }
            return 0;
        }
        LeaveCriticalSection(&g_sendLock);

        bool ok = true;
        if (!ctrlSendBatch.empty()) {
            wireBatch.clear();
            for (const LsMessage& m : ctrlSendBatch) {
                const LsHeader h = { m.type, m.size };
                const size_t off = wireBatch.size();
                wireBatch.resize(off + sizeof(h) + m.Size());
                memcpy(wireBatch.data() + off, &h, sizeof(h));
                if (m.Size() > 0) {
                    memcpy(wireBatch.data() + off + sizeof(h), m.Data(), m.Size());
                }
            }
            ctrlSendBatch.clear();
            ok = NetworkSendExact(sock, wireBatch.data(), wireBatch.size());
        } else if (haveBulk) {
            ok = SendExactChunkedOnSendThread(sock, bulkMsg);
        }
        if (!ok) {
            if (g_connected.exchange(false, std::memory_order_acq_rel)) {
                Logf("republicmp  LOCKSTEP: send failed - the connection is lost");
            }
            return 0;
        }
    }
}

static bool Send(unsigned type, const void* a, size_t na, const void* b = nullptr, size_t nb = 0)
{
    if (!g_connected.load(std::memory_order_acquire)) return false;
    LsMessage m;
    if (!m.Assign(type, a, na, b, nb)) return false;
    Locks();
    EnterCriticalSection(&g_sendLock);
    if (!g_connected.load(std::memory_order_acquire) || g_sendCloseRequested ||
        g_sock == INVALID_SOCKET || g_sendThread == nullptr) {
        LeaveCriticalSection(&g_sendLock);
        return false;
    }
    bool queued = true;
    if (type == LS_CLIENT_LOGS) {
        if (g_bulkSendQueue.size() < 4u) {
            g_bulkSendQueue.push_back(std::move(m));
        } else {
            queued = false;
        }
    } else {
        g_ctrlSendQueue.push_back(std::move(m));
    }
    if (queued) {
        WakeConditionVariable(&g_sendCv);
    }
    LeaveCriticalSection(&g_sendLock);
    return queued;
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
        if (!m.Resize(h.size)) break;
        if (h.size && !NetworkRecvExact(sock, m.Data(), h.size)) break;
        g_lastReceived = GetTickCount64();
        if (h.type == LS_PING) {
            if (m.Size() == sizeof(LsPing)) {
                LsPing p = *(const LsPing*)m.Data();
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
            if (m.Size() == sizeof(LsCursor)) {
                LsCursor c = *(const LsCursor*)m.Data();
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
            } else if (m.Size() == sizeof(LsCursorLegacy)) {
                LsCursorLegacy c = *(const LsCursorLegacy*)m.Data();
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
            if (g_isHost && !m.Empty()) {
                DiagLog_SaveRemoteClientLogBundle(m.Data(), m.Size());
            }
            continue;
        }
        if (h.type == LS_DESYNC) {
            char desyncBuf[256] = "";
            const size_t n = m.Size() < sizeof(g_desync) - 1 ? m.Size() : sizeof(g_desync) - 1;
            const BYTE* dp = m.Data();
            Locks();
            EnterCriticalSection(&g_inLock);
            size_t copyIdx = 0u;
            for (; copyIdx < n && dp[copyIdx] != 0u; ++copyIdx) {
                g_desync[copyIdx] = static_cast<char>(dp[copyIdx]);
            }
            g_desync[copyIdx] = '\0';
            strncpy_s(desyncBuf, sizeof(desyncBuf), g_desync, _TRUNCATE);
            LeaveCriticalSection(&g_inLock);
            Logf("republicmp  LOCKSTEP: the host reports - %s", desyncBuf);
            unsigned long long tick = 0;
            if (sscanf_s(desyncBuf, "the games differ after tick %llu", &tick) == 1) Determinism_DumpMoneyTrace(tick);
            DiagLog_Flush();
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
        g_inboxNonEmpty.store(true, std::memory_order_release);
        LeaveCriticalSection(&g_inLock);
    }
    if (g_connected) Logf("republicmp  LOCKSTEP: the connection is closed");
    EnterCriticalSection(&g_sendLock);
    g_connected = false;
    WakeAllConditionVariable(&g_sendCv);
    LeaveCriticalSection(&g_sendLock);
    DiagLog_Flush();
    return 0;
}

static void ResetState()
{
    EnterCriticalSection(&g_inLock);
    g_inbox.clear();
    g_inboxNonEmpty.store(false, std::memory_order_release);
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
    g_lastVehPosOnlyImmediateTick = 0;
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

    EnterCriticalSection(&g_sendLock);
    g_ctrlSendQueue.clear();
    g_bulkSendQueue.clear();
    g_sendCloseRequested = false;
    LeaveCriticalSection(&g_sendLock);
}

static bool Started(SOCKET s, bool host)
{
    if (s == INVALID_SOCKET) return false;
    ResetState();
    g_sock = s;
    g_isSteamP2P.store(SteamP2P_IsSteamSocket(s), std::memory_order_release);
    g_isHost = host;
    g_connected = true;
    g_sendThread = CreateThread(nullptr, 0, SendThread,
                                reinterpret_cast<LPVOID>(static_cast<uintptr_t>(s)), 0, nullptr);
    g_recvThread = CreateThread(nullptr, 0, RecvThread,
                                reinterpret_cast<LPVOID>(static_cast<uintptr_t>(s)), 0, nullptr);
    if (!g_sendThread || !g_recvThread) {
        LockstepNet_Close();
        return false;
    }
    Logf("republicmp  LOCKSTEP: connected as %s", host ? "host" : "player");
    return true;
}

DWORD LockstepNet_ComputeJoinAttemptTimeoutMs(DWORD totalTimeoutMs, unsigned long long elapsedMs)
{
    if (totalTimeoutMs == 0u) {
        return LOCKSTEP_JOIN_ATTEMPT_TIMEOUT_MS;
    }
    if (elapsedMs >= static_cast<unsigned long long>(totalTimeoutMs)) {
        return 0u;
    }
    const DWORD remainingMs = static_cast<DWORD>(static_cast<unsigned long long>(totalTimeoutMs) - elapsedMs);
    return std::min<DWORD>(remainingMs, LOCKSTEP_JOIN_ATTEMPT_TIMEOUT_MS);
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
    const ULONGLONG start = GetTickCount64();
    const uint16_t port = EffectiveLockstepPort();
    for (;;) {
        if (cancel != nullptr && *cancel) return false;
        const ULONGLONG elapsed = GetTickCount64() - start;
        const DWORD attemptMs = LockstepNet_ComputeJoinAttemptTimeoutMs(timeoutMs, elapsed);
        if (attemptMs == 0u) return false;
        const SOCKET s = NetworkConnect(hostIp, port, attemptMs, 0, cancel);
        if (s != INVALID_SOCKET) return Started(s, false);
        if (cancel != nullptr && *cancel) return false;
        const ULONGLONG afterElapsed = GetTickCount64() - start;
        if (timeoutMs == 0u || afterElapsed >= static_cast<ULONGLONG>(timeoutMs)) return false;
        const DWORD retryWaitMs = std::min<DWORD>(
            500u, static_cast<DWORD>(static_cast<ULONGLONG>(timeoutMs) - afterElapsed));
        if (!NetworkSleepCancelableMs(retryWaitMs, cancel)) return false;
    }
}

bool LockstepNet_AdoptSocket(uintptr_t sockHandle, bool host, volatile bool* cancel)
{
    const SOCKET s = static_cast<SOCKET>(sockHandle);
    if (s == INVALID_SOCKET) return false;
    Locks();
    const SOCKET prevSock = static_cast<SOCKET>(
        InterlockedCompareExchange64(reinterpret_cast<volatile LONG64*>(&g_sock), 0, 0));
    if (prevSock != s) {
        LockstepNet_Close();
    }
    if ((cancel != nullptr && *cancel) || !NetworkInit() || !NetworkPrepareLockstepSocket(s)) {
        if (prevSock != s) {
            NetworkCloseSocket(s);
        } else {
            LockstepNet_Close();
        }
        return false;
    }
    if (!Started(s, host)) {
        return false;
    }
    if (cancel != nullptr && *cancel) {
        LockstepNet_Close();
        return false;
    }
    return true;
}

void LockstepNet_Close()
{
    Locks();
    SOCKET curSock = (SOCKET)InterlockedCompareExchange64((volatile LONG64*)&g_sock, 0, 0);
    if (curSock != INVALID_SOCKET && g_connected) {
        if (!g_isHost) LockstepNet_SendClientLogs("DISCONNECT");
        DiagLog_Flush();
    }
    EnterCriticalSection(&g_sendLock);
    g_sendCloseRequested = true;
    WakeAllConditionVariable(&g_sendCv);
    LeaveCriticalSection(&g_sendLock);

    HANDLE hSend = InterlockedExchangePointer(&g_sendThread, nullptr);
    if (hSend) {
        if (GetThreadId(hSend) != GetCurrentThreadId()) {
            WaitForSingleObject(hSend, 500);
        }
    }

    EnterCriticalSection(&g_sendLock);
    g_connected = false;
    g_ctrlSendQueue.clear();
    g_bulkSendQueue.clear();
    WakeAllConditionVariable(&g_sendCv);
    SOCKET s = (SOCKET)InterlockedExchange64((volatile LONG64*)&g_sock, (LONG64)INVALID_SOCKET);
    if (s != INVALID_SOCKET) {
        NetworkShutdownSocket(s, SD_SEND);
    }
    LeaveCriticalSection(&g_sendLock);

    if (hSend) {
        if (GetThreadId(hSend) != GetCurrentThreadId()) {
            if (WaitForSingleObject(hSend, 500) == WAIT_TIMEOUT && s != INVALID_SOCKET) {
                NetworkCloseSocket(s);
                s = INVALID_SOCKET;
                WaitForSingleObject(hSend, 5000);
            }
        }
        CloseHandle(hSend);
    }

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
    DiagLog_Flush();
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
    bool pluginsDiff  = (a.hashPlugins != b.hashPlugins);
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
    if (pluginsDiff)                strcat_s(what, whatSize, "plugins ");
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
    Logf("republicmp  LOCKSTEP:   hashes host(clk=%016llX bld=%016llX con=%016llX veh=%016llX cit=%016llX net=%016llX line=%016llX loan=%016llX res=%016llX spc=%016llX plg=%016llX) vs player(clk=%016llX bld=%016llX con=%016llX veh=%016llX cit=%016llX net=%016llX line=%016llX loan=%016llX res=%016llX spc=%016llX plg=%016llX)",
         a.hashClock, a.hashBuildings, a.hashConstructions, a.hashVehicles, a.hashCitizens, a.hashNetworks, a.hashLines, a.hashLoans, a.hashResearch, a.hashSpace, a.hashPlugins,
         b.hashClock, b.hashBuildings, b.hashConstructions, b.hashVehicles, b.hashCitizens, b.hashNetworks, b.hashLines, b.hashLoans, b.hashResearch, b.hashSpace, b.hashPlugins);
}

static void CompareSummaryPair(unsigned long long tick, const StateSummary& a, const StateSummary& b)
{
    if (IsDesynced()) return;

    char what[256] = "";
    bool bldSoftDiff = false, conSoftDiff = false, vehLogicalDiff = false, vehPosDiff = false, citSoftDiff = false, moneyDiff = false;
    EvaluateStateSummaryDiff(a, b, bldSoftDiff, conSoftDiff, vehLogicalDiff, vehPosDiff, citSoftDiff, moneyDiff, what, sizeof(what));

    const bool nonPosSoftDiff = bldSoftDiff || conSoftDiff || vehLogicalDiff || citSoftDiff || moneyDiff;
    if (nonPosSoftDiff || vehPosDiff) {
        if (nonPosSoftDiff) {
            VehicleSoftSync_RequestImmediate();
        } else if (g_lastVehPosOnlyImmediateTick == 0 || tick >= g_lastVehPosOnlyImmediateTick + 180) {
            g_lastVehPosOnlyImmediateTick = tick;
            VehicleSoftSync_RequestImmediate();
        }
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
    if (CoopPluginSync_GetActiveRegisteredCount() > 0u) {
        const size_t msgLen = strlen(desyncBuf);
        std::vector<uint8_t> desyncWire(msgLen + 1u);
        memcpy(desyncWire.data(), desyncBuf, msgLen + 1u);
        CoopPluginSync_AppendDesyncPeerTail(desyncWire);
        Send(LS_DESYNC, desyncWire.data(), desyncWire.size());
    } else {
        Send(LS_DESYNC, desyncBuf, strlen(desyncBuf)); // the player shows it too
    }
    Determinism_DumpMoneyTrace(tick);
    DiagLog_Flush();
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
    g_lastVehPosOnlyImmediateTick = 0;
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
    if (!g_inboxNonEmpty.load(std::memory_order_acquire)) return;
    Locks();
    std::vector<LsMessage> pollScratch;
    EnterCriticalSection(&g_inLock);
    pollScratch.swap(g_inbox);
    g_inboxNonEmpty.store(false, std::memory_order_release);
    LeaveCriticalSection(&g_inLock);

    std::vector<LsGrant> batchGrants;
    for (const LsMessage& m : pollScratch) {
        const BYTE* p = m.Data();
        const size_t n = m.Size();
        switch (m.type) {
        case LS_GRANT:
            if (n == sizeof(LsGrant)) {
                LsGrant g = {};
                memcpy(&g, p, sizeof(g));
                batchGrants.push_back(g);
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
            size_t textLen = 0u;
            while (textLen < n && p[textLen] != 0u) ++textLen;
            const size_t copyLen = textLen < sizeof(desyncBuf) - 1u ? textLen : sizeof(desyncBuf) - 1u;
            if (copyLen > 0u) memcpy(desyncBuf, p, copyLen);
            desyncBuf[copyLen] = '\0';
            unsigned long long tick = 0;
            sscanf_s(desyncBuf, "the games differ after tick %llu", &tick);
            StateHash_LogDesyncBreakdown(desyncBuf, tick);
            if (textLen + 1u < n) {
                CoopPluginSync_LogPeerDesyncComparison(tick, p + textLen + 1u, n - (textLen + 1u));
            }
            DiagLog_Flush();
            LockstepNet_SendClientLogs("DESYNC");
            CrashUpload_NotifyDesyncAsync(desyncBuf, tick);
            break;
        }
        }
    }
    pollScratch.clear();
    if (!batchGrants.empty()) {
        EnterCriticalSection(&g_inLock);
        for (const LsGrant& g : batchGrants) {
            g_grants.push_back(g);
        }
        g_grantBacklog = (LONG)g_grants.size();
        LeaveCriticalSection(&g_inLock);
    }
}

bool LockstepNet_TestMessageSsoForTest(size_t payloadBytes, bool* outIsInline, uint8_t* outFirstByte, uint8_t* outLastByte)
{
    if (outIsInline) *outIsInline = false;
    if (outFirstByte) *outFirstByte = 0;
    if (outLastByte) *outLastByte = 0;
    std::vector<BYTE> src(payloadBytes);
    for (size_t i = 0; i < payloadBytes; ++i) {
        src[i] = static_cast<BYTE>((i * 29u + 7u) & 0xFFu);
    }
    LsMessage m;
    if (!m.Assign(LS_CMD, src.empty() ? nullptr : src.data(), src.size())) return false;
    const LsMessage* pM = &m;
    LsMessage moved(std::move(m));
    if (!pM->Empty() || pM->type != 0u) return false;
    if (moved.Size() != payloadBytes) return false;
    if (payloadBytes > 0 && memcmp(moved.Data(), src.data(), payloadBytes) != 0) return false;
    const LsMessage* pMoved = &moved;
    LsMessage moveAssigned;
    moveAssigned = std::move(moved);
    if (!pMoved->Empty() || pMoved->type != 0u) return false;
    if (moveAssigned.Size() != payloadBytes) return false;
    if (payloadBytes > 0 && memcmp(moveAssigned.Data(), src.data(), payloadBytes) != 0) return false;
    if (outIsInline) *outIsInline = moveAssigned.IsInline();
    if (outFirstByte && payloadBytes > 0) *outFirstByte = moveAssigned.Data()[0];
    if (outLastByte && payloadBytes > 0) *outLastByte = moveAssigned.Data()[payloadBytes - 1u];
    return true;
}

void LockstepNet_EnqueueInboxForTest(unsigned type, const void* data, size_t size)
{
    Locks();
    LsMessage m;
    if (!m.Assign(type, data, size)) return;
    EnterCriticalSection(&g_inLock);
    g_inbox.push_back(std::move(m));
    g_inboxNonEmpty.store(true, std::memory_order_release);
    LeaveCriticalSection(&g_inLock);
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
