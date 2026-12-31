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
#include "../ui/lang.h"
#include <algorithm>
#include <atomic>
#include <deque>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <vector>

static std::atomic<uint16_t> g_testLockstepPortOverride{ 0 };
static std::atomic<int> g_speedControlMode{ COOP_SPEED_HOST_ONLY };
static std::atomic<uint32_t> g_peerAdmissionGen{ 0u };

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

#pragma pack(push, 1)
struct LsHeader { unsigned type; unsigned size; };
struct LsGrant { unsigned long long tick; int speed; };
struct LsCommandHead { unsigned long long afterTick; int kind; };
struct LsHash { unsigned long long tick; StateSummary s; };
static_assert(sizeof(LsHash) == 224u, "LsHash wire size must equal 8 + sizeof(StateSummary) == 224");
struct LsState { int paused; int speed; uint8_t speedControlMode; };
static_assert(sizeof(LsState) == 9u, "LsState wire size must be 9 bytes");
struct LsPing { ULONGLONG sentMs; unsigned char reply; };
struct LsPause { uint8_t wantPaused; };
struct LsCursorLegacy { float x, y, z; float camX, camZ; unsigned char isPing; };
struct LsCursor {
    float x, y, z;
    float camX, camZ;
    float camPos[3];
    float camLookAt[3];
    unsigned char isPing;
};
struct LsCursorV2 {
    LsCursor base;
    uint8_t playerSlot;
};
static_assert(sizeof(LsCursorLegacy) == 21u, "LsCursorLegacy wire size must be 21 bytes");
static_assert(sizeof(LsCursor) == 45u, "LsCursor wire size must be 45 bytes");
static_assert(sizeof(LsCursorV2) == 46u, "LsCursorV2 wire size must be 46 bytes");
#pragma pack(pop)

#ifndef LS_MAX_PAYLOAD
#define LS_MAX_PAYLOAD (16u << 20)
#endif
#define LS_HASH_KEEP 32

static constexpr size_t kLsMessageInlineCap = 64u;
static constexpr size_t kMaxPeerCtrlQueueBytes = (4u << 20); // 4 MB per-peer control send cap
static constexpr size_t kMaxBulkQueueMsgs = 4u;
static constexpr int kClientEndpointIdx = -1;

struct LsMessage {
    unsigned type = 0;
    uint32_t size = 0;
    uint32_t connGen = 0;
    uint8_t fromPlayerId = 0;
    TsmSmallByteBuf<kLsMessageInlineCap, uint32_t> buf;

    LsMessage() = default;
    LsMessage(const LsMessage&) = default;
    LsMessage& operator=(const LsMessage&) = default;
    LsMessage(LsMessage&& other) noexcept
        : type(other.type),
          size(other.size),
          connGen(other.connGen),
          fromPlayerId(other.fromPlayerId),
          buf(std::move(other.buf))
    {
        other.type = 0;
        other.size = 0;
        other.connGen = 0;
        other.fromPlayerId = 0;
    }
    LsMessage& operator=(LsMessage&& other) noexcept
    {
        if (this != &other) {
            type = other.type;
            size = other.size;
            connGen = other.connGen;
            fromPlayerId = other.fromPlayerId;
            buf = std::move(other.buf);
            other.type = 0;
            other.size = 0;
            other.connGen = 0;
            other.fromPlayerId = 0;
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

static constexpr unsigned kNumHardDiffBits = 10u;
static constexpr unsigned kNumSoftDiffBits = 6u;

enum PeerConnState : int {
    PEER_EMPTY = 0,
    PEER_ACTIVE = 1,
    PEER_CLOSING = 2,
};

struct PeerSlot {
    int playerSlot = 0; // 2..10 on Host g_peers[0..8]; 1 on Client g_clientConn (representing Host)
    std::atomic<uint32_t> connGen{ 0u };
    std::atomic<int> state{ PEER_EMPTY };
    SOCKET sock = INVALID_SOCKET;
    std::atomic<bool> isSteamP2P{ false };
    uint64_t steamIdHint = 0ULL;
    HANDLE sendThread = nullptr;
    HANDLE recvThread = nullptr;

    INIT_ONCE sendLockOnce = INIT_ONCE_STATIC_INIT;
    CRITICAL_SECTION sendLock;
    CONDITION_VARIABLE sendCv = CONDITION_VARIABLE_INIT;
    std::vector<LsMessage> ctrlSendQueue;
    size_t ctrlSendBytes = 0;
    std::deque<LsMessage> bulkSendQueue;
    bool sendCloseRequested = false;
    bool sendByeOnClose = false;
    std::atomic<bool> byeSent{ false };

    std::atomic<unsigned long long> joinTick{ 0ULL };
    std::atomic<unsigned long long> completedTick{ 0ULL };
    std::atomic<ULONGLONG> lastReceivedMs{ 0ULL };
    std::atomic<ULONGLONG> rttMs{ 0ULL };
    std::atomic<bool> rttKnown{ false };
    std::atomic<bool> eofSeen{ false };
    std::atomic<bool> clientLogsReceived{ false };
    bool silenceWarned = false;
    std::atomic<int> remoteBoost{ 0 };
    std::atomic<ULONGLONG> lastAckProgressMs{ 0ULL };
    uint32_t lastEventGen = 0u;

    LsHash earlyHashes[LS_HASH_KEEP] = {};
    int earlyHashCount = 0;
    uint8_t hardBitStreaks[kNumHardDiffBits] = {};
    uint8_t softBitStreaks[kNumSoftDiffBits] = {};
    std::atomic<unsigned long long> lastMatchedTick{ 0ULL };
    std::atomic<bool> desynced{ false };
    char desyncText[256] = "";
    PartnerCursorInfo cursor = {};
    char peerName[48] = "";
    uint8_t colorIdx = 0;
};

struct DetachedReapJob {
    SOCKET sock = INVALID_SOCKET;
    HANDLE sendThread = nullptr;
    HANDLE recvThread = nullptr;
    bool sendBye = false;
};

struct DelayedDesyncReap {
    int peerIdx = -1;
    uint32_t connGen = 0u;
    ULONGLONG deadlineMs = 0ULL;
};

struct EndpointThreadStart {
    int endpointIdx; // 0..8 for g_peers[idx], kClientEndpointIdx (-1) for g_clientConn
    uint32_t connGen;
    SOCKET sock;
};

// Host peer table (slots 2..10 -> indices 0..8) and Client single host connection.
static PeerSlot g_peers[LOCKSTEP_MAX_PEERS];
static PeerSlot g_clientConn;

static std::atomic<bool> g_isHost{ false };
static std::atomic<bool> g_hostSessionInitialized{ false };
static std::atomic<int> g_localPlayerId{ 0 };

// Leaf lock 1: g_inLock (inbox, grants, cursors, roster, barrier, health events, desync text).
static INIT_ONCE g_inLockOnce = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_inLock;
static std::vector<LsMessage> g_inbox;
static std::atomic<bool> g_inboxNonEmpty{ false };

// Leaf lock 2: g_reapLock (background non-blocking socket & thread reaper).
static INIT_ONCE g_reapLockOnce = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_reapLock;
static CONDITION_VARIABLE g_reapCv = CONDITION_VARIABLE_INIT;
static std::deque<DetachedReapJob> g_reapQueue;
static std::vector<DelayedDesyncReap> g_delayedDesyncReaps;
static HANDLE g_reapThread = nullptr;
static bool g_reapThreadStop = false;

// Host simulation & comparison state.
struct OwnHash { unsigned long long tick; StateSummary s; bool valid; };
static OwnHash g_ownHashes[LS_HASH_KEEP];
static int g_pauseToggles = 0;
static bool g_hasPauseTarget = false;
static bool g_pauseTarget = false;
static int g_speedRequest = 0;
static int g_fallbackRemoteBoost = 0;
static char g_desync[256] = "";
static unsigned long long g_lastSoftDriftLogTick = 0;
static unsigned g_lastSoftDriftLogMask = 0;
static unsigned long long g_lastVehPosOnlyImmediateTick = 0;
static ULONGLONG g_lastHostDesyncBreakdownMs = 0ULL;
static std::deque<LockstepPeerHealthEvent> g_healthEvents;

// Client state.
static std::deque<LsGrant> g_grants;
static std::atomic<bool> g_resyncReceived{ false };
static bool g_hostStateKnown = false;
static LsState g_hostState = { 1, 1, 0u };
static bool g_clientSpeedPolicyChanged = false;
static int  g_clientSpeedPolicyValue = COOP_SPEED_HOST_ONLY;
static PartnerCursorInfo g_clientPeerCursors[LOCKSTEP_MAX_PLAYERS + 1];

// Shared roster, mute & barrier state (guarded by g_inLock).
static LockstepRosterEntry g_roster[LOCKSTEP_MAX_PLAYERS] = {};
static int g_rosterCount = 0;
static bool g_peerMuted[LOCKSTEP_MAX_PLAYERS + 1] = {};
static bool g_hotJoinBarrierPending = false;
static uint64_t g_hotJoinBarrierTick = 0ULL;

// Flow telemetry.
static volatile ULONGLONG g_lastStallMs = 0;
static volatile LONG g_stalls = 0;
static std::atomic<unsigned long long> g_lastGranted{ 0ULL };
static volatile LONG g_grantBacklog = 0;
static std::atomic<ULONGLONG> g_lastHostPollMs{ 0ULL };

static void EnsureEndpointLock(PeerSlot* ep)
{
    InitOnceExecuteOnce(&ep->sendLockOnce, [](PINIT_ONCE, PVOID p, PVOID*) -> BOOL {
        PeerSlot* slot = static_cast<PeerSlot*>(p);
        InitializeCriticalSection(&slot->sendLock);
        InitializeConditionVariable(&slot->sendCv);
        return TRUE;
    }, ep, nullptr);
}

static void Locks()
{
    InitOnceExecuteOnce(&g_inLockOnce, [](PINIT_ONCE, PVOID p, PVOID*) -> BOOL {
        InitializeCriticalSection(static_cast<CRITICAL_SECTION*>(p));
        return TRUE;
    }, &g_inLock, nullptr);
    InitOnceExecuteOnce(&g_reapLockOnce, [](PINIT_ONCE, PVOID p, PVOID*) -> BOOL {
        InitializeCriticalSection(static_cast<CRITICAL_SECTION*>(p));
        InitializeConditionVariable(&g_reapCv);
        return TRUE;
    }, &g_reapLock, nullptr);
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        EnsureEndpointLock(&g_peers[i]);
    }
    EnsureEndpointLock(&g_clientConn);
}

static PeerSlot* ResolveEndpoint(int endpointIdx)
{
    if (endpointIdx == kClientEndpointIdx) return &g_clientConn;
    if (endpointIdx >= 0 && endpointIdx < LOCKSTEP_MAX_PEERS) return &g_peers[endpointIdx];
    return nullptr;
}

static bool IsPeerAdmitted(const PeerSlot& peer)
{
    return peer.state.load(std::memory_order_acquire) == PEER_ACTIVE &&
           !peer.desynced.load(std::memory_order_acquire);
}

// ---------------------------------------------------------------------------
// Background Reaper Thread (never blocks Host game thread on disconnect/kick/desync)
// ---------------------------------------------------------------------------

static bool DetachEndpointIfMatchingGen(PeerSlot* ep, uint32_t expectedGen, bool sendBye,
                                        DWORD gracefulDrainWaitMs, DetachedReapJob* outJob)
{
    if (outJob) *outJob = {};
    if (!ep) return false;
    EnsureEndpointLock(ep);

    HANDLE drainSendThread = nullptr;
    EnterCriticalSection(&ep->sendLock);
    if (expectedGen != 0u && ep->connGen.load(std::memory_order_acquire) != expectedGen) {
        LeaveCriticalSection(&ep->sendLock);
        return false;
    }
    if (ep->sock == INVALID_SOCKET && ep->sendThread == nullptr && ep->recvThread == nullptr) {
        ep->state.store(PEER_EMPTY, std::memory_order_release);
        LeaveCriticalSection(&ep->sendLock);
        return false;
    }
    ep->sendCloseRequested = true;
    ep->sendByeOnClose = sendBye;
    if (gracefulDrainWaitMs == 0u) {
        ep->ctrlSendQueue.clear();
        ep->ctrlSendBytes = 0;
        ep->bulkSendQueue.clear();
    } else if (ep->sendThread != nullptr) {
        DuplicateHandle(GetCurrentProcess(), ep->sendThread, GetCurrentProcess(),
                        &drainSendThread, SYNCHRONIZE | THREAD_QUERY_LIMITED_INFORMATION, FALSE, 0);
    }
    WakeAllConditionVariable(&ep->sendCv);
    LeaveCriticalSection(&ep->sendLock);

    if (drainSendThread) {
        if (GetThreadId(drainSendThread) != GetCurrentThreadId()) {
            WaitForSingleObject(drainSendThread, gracefulDrainWaitMs);
        }
        CloseHandle(drainSendThread);
        drainSendThread = nullptr;
    }

    EnterCriticalSection(&ep->sendLock);
    if (expectedGen != 0u && ep->connGen.load(std::memory_order_acquire) != expectedGen) {
        LeaveCriticalSection(&ep->sendLock);
        return false;
    }
    ep->state.store(PEER_CLOSING, std::memory_order_release);
    ep->ctrlSendQueue.clear();
    ep->ctrlSendBytes = 0;
    ep->bulkSendQueue.clear();
    const bool alreadySentBye = ep->byeSent.load(std::memory_order_acquire);
    DetachedReapJob job;
    job.sock = ep->sock;
    job.sendThread = ep->sendThread;
    job.recvThread = ep->recvThread;
    job.sendBye = sendBye && !alreadySentBye;
    ep->sock = INVALID_SOCKET;
    ep->sendThread = nullptr;
    ep->recvThread = nullptr;
    ep->state.store(PEER_EMPTY, std::memory_order_release);
    WakeAllConditionVariable(&ep->sendCv);
    LeaveCriticalSection(&ep->sendLock);

    if (outJob) *outJob = job;
    return job.sock != INVALID_SOCKET || job.sendThread != nullptr || job.recvThread != nullptr;
}

static void ExecuteDetachedReapJob(DetachedReapJob& job)
{
    if (job.sendThread) {
        if (GetThreadId(job.sendThread) != GetCurrentThreadId()) {
            if (WaitForSingleObject(job.sendThread, 350) == WAIT_TIMEOUT && job.sock != INVALID_SOCKET) {
                NetworkCloseSocket(job.sock);
                job.sock = INVALID_SOCKET;
                job.sendBye = false;
                WaitForSingleObject(job.sendThread, 4000);
            }
        }
        CloseHandle(job.sendThread);
        job.sendThread = nullptr;
    }
    if (job.sendBye && job.sock != INVALID_SOCKET) {
        const LsHeader byeHdr = { LS_BYE, 0u };
        (void)NetworkSendExact(job.sock, &byeHdr, sizeof(byeHdr));
    }
    if (job.sock != INVALID_SOCKET) {
        NetworkShutdownSocket(job.sock, SD_BOTH);
    }
    if (job.recvThread) {
        if (GetThreadId(job.recvThread) != GetCurrentThreadId()) {
            if (WaitForSingleObject(job.recvThread, 350) == WAIT_TIMEOUT && job.sock != INVALID_SOCKET) {
                NetworkCloseSocket(job.sock);
                job.sock = INVALID_SOCKET;
                WaitForSingleObject(job.recvThread, 4000);
            }
        }
        CloseHandle(job.recvThread);
        job.recvThread = nullptr;
    }
    if (job.sock != INVALID_SOCKET) {
        NetworkDrainReadable(job.sock);
        NetworkCloseSocket(job.sock);
        job.sock = INVALID_SOCKET;
    }
}

static DWORD WINAPI ReaperThreadProc(LPVOID)
{
    for (;;) {
        DetachedReapJob immediateJob;
        bool haveImmediate = false;
        std::vector<DelayedDesyncReap> readyDelayed;
        bool shouldExit = false;

        EnterCriticalSection(&g_reapLock);
        if (g_reapQueue.empty()) {
            const ULONGLONG nowMs = GetTickCount64();
            for (size_t i = 0; i < g_delayedDesyncReaps.size();) {
                const DelayedDesyncReap& d = g_delayedDesyncReaps[i];
                PeerSlot* ep = ResolveEndpoint(d.peerIdx);
                const bool genChanged = !ep || (ep->connGen.load(std::memory_order_acquire) != d.connGen);
                const bool logsDone = ep && (ep->clientLogsReceived.load(std::memory_order_acquire) ||
                                             ep->eofSeen.load(std::memory_order_acquire));
                if (g_reapThreadStop || genChanged || logsDone || nowMs >= d.deadlineMs) {
                    if (!genChanged) readyDelayed.push_back(d);
                    g_delayedDesyncReaps.erase(g_delayedDesyncReaps.begin() + static_cast<ptrdiff_t>(i));
                } else {
                    ++i;
                }
            }
            if (readyDelayed.empty() && g_reapQueue.empty()) {
                if (g_reapThreadStop && g_delayedDesyncReaps.empty()) {
                    shouldExit = true;
                } else {
                    const DWORD waitMs = g_delayedDesyncReaps.empty() ? INFINITE : 25u;
                    SleepConditionVariableCS(&g_reapCv, &g_reapLock, waitMs);
                }
            }
        }
        if (!g_reapQueue.empty()) {
            immediateJob = g_reapQueue.front();
            g_reapQueue.pop_front();
            haveImmediate = true;
        }
        LeaveCriticalSection(&g_reapLock);

        if (shouldExit) return 0;
        if (haveImmediate) {
            ExecuteDetachedReapJob(immediateJob);
        }
        for (const DelayedDesyncReap& d : readyDelayed) {
            PeerSlot* ep = ResolveEndpoint(d.peerIdx);
            DetachedReapJob dJob;
            if (DetachEndpointIfMatchingGen(ep, d.connGen, false, 0u, &dJob)) {
                ExecuteDetachedReapJob(dJob);
            }
        }
    }
}

static void EnsureReaperThreadStartedLocked()
{
    if (!g_reapThread) {
        g_reapThreadStop = false;
        g_reapThread = CreateThread(nullptr, 0, ReaperThreadProc, nullptr, 0, nullptr);
    }
}

static void EnqueueDetachedReapJob(const DetachedReapJob& job)
{
    if (job.sock == INVALID_SOCKET && job.sendThread == nullptr && job.recvThread == nullptr) return;
    Locks();
    HANDLE spawned = nullptr;
    EnterCriticalSection(&g_reapLock);
    EnsureReaperThreadStartedLocked();
    spawned = g_reapThread;
    if (spawned) {
        g_reapQueue.push_back(job);
        WakeConditionVariable(&g_reapCv);
    }
    LeaveCriticalSection(&g_reapLock);

    if (!spawned) {
        DetachedReapJob fallback = job;
        ExecuteDetachedReapJob(fallback);
    }
}

static void ScheduleDelayedDesyncReap(int peerIdx, uint32_t connGen, ULONGLONG delayMs)
{
    Locks();
    EnterCriticalSection(&g_reapLock);
    EnsureReaperThreadStartedLocked();
    if (g_reapThread) {
        DelayedDesyncReap item = { peerIdx, connGen, GetTickCount64() + delayMs };
        g_delayedDesyncReaps.push_back(item);
        WakeConditionVariable(&g_reapCv);
    }
    LeaveCriticalSection(&g_reapLock);
}

static void StopAndJoinReaperThread()
{
    Locks();
    EnterCriticalSection(&g_reapLock);
    g_reapThreadStop = true;
    WakeAllConditionVariable(&g_reapCv);
    HANDLE hReap = g_reapThread;
    g_reapThread = nullptr;
    LeaveCriticalSection(&g_reapLock);

    if (hReap) {
        if (GetThreadId(hReap) != GetCurrentThreadId()) {
            WaitForSingleObject(hReap, 10000);
        }
        CloseHandle(hReap);
    }

    // Drain any residual jobs synchronously if thread was absent or exited early.
    for (;;) {
        DetachedReapJob rem;
        EnterCriticalSection(&g_reapLock);
        if (g_reapQueue.empty()) {
            g_delayedDesyncReaps.clear();
            g_reapThreadStop = false;
            LeaveCriticalSection(&g_reapLock);
            break;
        }
        rem = g_reapQueue.front();
        g_reapQueue.pop_front();
        LeaveCriticalSection(&g_reapLock);
        ExecuteDetachedReapJob(rem);
    }
}

static void PushPeerHealthEventOnceLocked(PeerSlot& peer, uint32_t gen, const char* reason)
{
    if (peer.playerSlot < 2 || peer.playerSlot > LOCKSTEP_MAX_PLAYERS) return;
    if (gen != 0u && peer.lastEventGen == gen) return;
    peer.lastEventGen = gen;
    LockstepPeerHealthEvent ev = {};
    ev.playerSlot = peer.playerSlot;
    ev.steamIdHint = peer.steamIdHint;
    strncpy_s(ev.reason, sizeof(ev.reason), (reason && reason[0]) ? reason : "disconnect", _TRUNCATE);
    strncpy_s(ev.peerName, sizeof(ev.peerName), peer.peerName, _TRUNCATE);
    if (g_healthEvents.size() < 64u) {
        g_healthEvents.push_back(ev);
    }
}

// ---------------------------------------------------------------------------
// Per-Endpoint Send & Recv Threads (Zero Head-of-Line Blocking)
// ---------------------------------------------------------------------------

static bool SendExactChunkedOnEndpoint(PeerSlot* ep, uint32_t myGen, SOCKET sock, const LsMessage& m)
{
    if (ep->state.load(std::memory_order_acquire) != PEER_ACTIVE ||
        ep->connGen.load(std::memory_order_acquire) != myGen) {
        return false;
    }
    const LsHeader h = { m.type, m.size };
    if (!NetworkSendExact(sock, &h, sizeof(h))) return false;
    const BYTE* ptr = m.Data();
    size_t sent = 0;
    const size_t total = m.Size();
    static constexpr size_t kBulkChunkBytes = 32768u;
    while (sent < total) {
        if (ep->state.load(std::memory_order_acquire) != PEER_ACTIVE ||
            ep->connGen.load(std::memory_order_acquire) != myGen) {
            return false;
        }
        const size_t chunk = std::min(total - sent, kBulkChunkBytes);
        if (!NetworkSendExact(sock, ptr + sent, chunk)) return false;
        sent += chunk;
    }
    return true;
}

static bool TryCoalesceQueuedCursorLocked(PeerSlot* ep, const LsMessage& m)
{
    if (m.type != LS_CURSOR || m.Size() != sizeof(LsCursorV2)) return false;
    const LsCursorV2* incoming = reinterpret_cast<const LsCursorV2*>(m.Data());
    if (incoming->base.isPing != 0u) return false;
    const size_t qSize = ep->ctrlSendQueue.size();
    const size_t scanBack = std::min<size_t>(qSize, 16u);
    for (size_t k = 0; k < scanBack; ++k) {
        LsMessage& existing = ep->ctrlSendQueue[qSize - 1u - k];
        if (existing.type == LS_CURSOR && existing.Size() == sizeof(LsCursorV2)) {
            LsCursorV2* prev = reinterpret_cast<LsCursorV2*>(existing.Data());
            if (prev->playerSlot == incoming->playerSlot && prev->base.isPing == 0u) {
                memcpy(prev, incoming, sizeof(LsCursorV2));
                return true;
            }
        }
    }
    return false;
}

static bool EnqueueToEndpoint(PeerSlot* ep, unsigned type, const void* a, size_t na,
                              const void* b = nullptr, size_t nb = 0, bool allowWhenDesynced = false)
{
    if (!ep) return false;
    if (ep->state.load(std::memory_order_acquire) != PEER_ACTIVE) return false;
    if (!allowWhenDesynced && ep->desynced.load(std::memory_order_acquire)) return false;

    LsMessage m;
    if (!m.Assign(type, a, na, b, nb)) return false;
    EnsureEndpointLock(ep);
    EnterCriticalSection(&ep->sendLock);
    if (ep->state.load(std::memory_order_acquire) != PEER_ACTIVE ||
        ep->sendCloseRequested || ep->sock == INVALID_SOCKET || ep->sendThread == nullptr) {
        LeaveCriticalSection(&ep->sendLock);
        return false;
    }
    bool queued = true;
    if (type == LS_CLIENT_LOGS) {
        if (ep->bulkSendQueue.size() < kMaxBulkQueueMsgs) {
            ep->bulkSendQueue.push_back(std::move(m));
        } else {
            queued = false;
        }
    } else if (TryCoalesceQueuedCursorLocked(ep, m)) {
        queued = true;
    } else {
        const size_t wireBytes = sizeof(LsHeader) + m.Size();
        if (ep->ctrlSendBytes + wireBytes > kMaxPeerCtrlQueueBytes) {
            queued = false;
            ep->eofSeen.store(true, std::memory_order_release);
        } else {
            ep->ctrlSendBytes += wireBytes;
            ep->ctrlSendQueue.push_back(std::move(m));
        }
    }
    if (queued) {
        WakeConditionVariable(&ep->sendCv);
    }
    LeaveCriticalSection(&ep->sendLock);
    return queued;
}

static void BroadcastToActivePeers(unsigned type, const void* a, size_t na,
                                   const void* b = nullptr, size_t nb = 0, int excludePeerIdx = -1)
{
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        if (i == excludePeerIdx) continue;
        if (!IsPeerAdmitted(g_peers[i])) continue;
        (void)EnqueueToEndpoint(&g_peers[i], type, a, na, b, nb, false);
    }
}

static bool SendFromLocalRole(unsigned type, const void* a, size_t na,
                              const void* b = nullptr, size_t nb = 0)
{
    if (g_isHost.load(std::memory_order_acquire)) {
        bool any = false;
        for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
            if (!IsPeerAdmitted(g_peers[i])) continue;
            if (EnqueueToEndpoint(&g_peers[i], type, a, na, b, nb, false)) any = true;
        }
        return any;
    }
    return EnqueueToEndpoint(&g_clientConn, type, a, na, b, nb, true);
}

static DWORD WINAPI EndpointSendThread(LPVOID lpParam)
{
    EndpointThreadStart start = *static_cast<EndpointThreadStart*>(lpParam);
    delete static_cast<EndpointThreadStart*>(lpParam);

    PeerSlot* ep = ResolveEndpoint(start.endpointIdx);
    if (!ep) return 0;
    const SOCKET sock = start.sock;
    const uint32_t myGen = start.connGen;

    std::vector<LsMessage> ctrlSendBatch;
    std::vector<unsigned char> wireBatch;
    wireBatch.reserve(4096u);
    for (;;) {
        ctrlSendBatch.clear();
        LsMessage bulkMsg;
        bool haveBulk = false;

        EnterCriticalSection(&ep->sendLock);
        while (ep->ctrlSendQueue.empty() && ep->bulkSendQueue.empty() &&
               !ep->sendCloseRequested &&
               ep->state.load(std::memory_order_acquire) == PEER_ACTIVE &&
               ep->connGen.load(std::memory_order_acquire) == myGen) {
            SleepConditionVariableCS(&ep->sendCv, &ep->sendLock, INFINITE);
        }
        if (ep->state.load(std::memory_order_acquire) != PEER_ACTIVE ||
            ep->connGen.load(std::memory_order_acquire) != myGen) {
            LeaveCriticalSection(&ep->sendLock);
            return 0;
        }
        if (!ep->ctrlSendQueue.empty()) {
            ctrlSendBatch.swap(ep->ctrlSendQueue);
            ep->ctrlSendBytes = 0;
        } else if (!ep->bulkSendQueue.empty()) {
            bulkMsg = std::move(ep->bulkSendQueue.front());
            ep->bulkSendQueue.pop_front();
            haveBulk = true;
        } else {
            const bool sendBye = ep->sendCloseRequested && ep->sendByeOnClose;
            if (sendBye) {
                ep->byeSent.store(true, std::memory_order_release);
            }
            LeaveCriticalSection(&ep->sendLock);
            if (sendBye) {
                const LsHeader byeHdr = { LS_BYE, 0u };
                (void)NetworkSendExact(sock, &byeHdr, sizeof(byeHdr));
            }
            return 0;
        }
        LeaveCriticalSection(&ep->sendLock);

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
            ok = SendExactChunkedOnEndpoint(ep, myGen, sock, bulkMsg);
        }
        if (!ok) {
            if (ep->connGen.load(std::memory_order_acquire) == myGen) {
                const bool wasEof = ep->eofSeen.exchange(true, std::memory_order_acq_rel);
                if (!wasEof) {
                    Logf("republicmp  LOCKSTEP: send failed - the connection is lost");
                }
            }
            return 0;
        }
    }
}

static bool UnpackWireCursorFrame(const BYTE* data, size_t size, uint8_t defaultSlot,
                                  LsCursor& outCur, uint8_t& outSlot)
{
    memset(&outCur, 0, sizeof(outCur));
    outSlot = defaultSlot;
    if (!data) return false;
    if (size == sizeof(LsCursorV2)) {
        LsCursorV2 v2 = {};
        memcpy(&v2, data, sizeof(v2));
        outCur = v2.base;
        if (v2.playerSlot >= 1u && v2.playerSlot <= static_cast<uint8_t>(LOCKSTEP_MAX_PLAYERS)) {
            outSlot = v2.playerSlot;
        }
        return true;
    }
    if (size == sizeof(LsCursor)) {
        memcpy(&outCur, data, sizeof(outCur));
        return true;
    }
    if (size == sizeof(LsCursorLegacy)) {
        LsCursorLegacy leg = {};
        memcpy(&leg, data, sizeof(leg));
        outCur.x = leg.x;
        outCur.y = leg.y;
        outCur.z = leg.z;
        outCur.camX = leg.camX;
        outCur.camZ = leg.camZ;
        outCur.camPos[0] = leg.camX;
        outCur.camPos[1] = 160.0f;
        outCur.camPos[2] = leg.camZ;
        outCur.camLookAt[0] = leg.camX;
        outCur.camLookAt[1] = 20.0f;
        outCur.camLookAt[2] = leg.camZ;
        outCur.isPing = leg.isPing;
        return true;
    }
    return false;
}

static void ApplyUnpackedCursorToInfoLocked(PartnerCursorInfo& dst, const LsCursor& c,
                                            uint8_t slot, uint8_t colorIdx,
                                            const char* name, bool muted, ULONGLONG nowMs)
{
    dst.valid = true;
    dst.x = c.x;
    dst.y = c.y;
    dst.z = c.z;
    dst.camX = c.camX;
    dst.camZ = c.camZ;
    dst.camPos[0] = c.camPos[0];
    dst.camPos[1] = c.camPos[1];
    dst.camPos[2] = c.camPos[2];
    dst.camLookAt[0] = c.camLookAt[0];
    dst.camLookAt[1] = c.camLookAt[1];
    dst.camLookAt[2] = c.camLookAt[2];
    dst.lastUpdateMs = nowMs;
    dst.playerSlot = slot;
    dst.colorIdx = colorIdx;
    dst.muted = muted;
    if (name && name[0]) {
        strncpy_s(dst.playerName, sizeof(dst.playerName), name, _TRUNCATE);
    }
    if (c.isPing) {
        dst.hasPing = true;
        dst.pingX = c.x;
        dst.pingY = c.y;
        dst.pingZ = c.z;
        dst.pingReceivedMs = nowMs;
        dst.pingSeq++;
    }
}

static void HandleIncomingCursor(int endpointIdx, PeerSlot* ep, const BYTE* data, size_t size)
{
    const bool isHostEp = (endpointIdx >= 0);
    const uint8_t defaultSlot = static_cast<uint8_t>(ep->playerSlot > 0 ? ep->playerSlot : 1);
    LsCursor cur = {};
    uint8_t parsedSlot = defaultSlot;
    if (!UnpackWireCursorFrame(data, size, defaultSlot, cur, parsedSlot)) return;

    const ULONGLONG nowMs = GetTickCount64();
    if (isHostEp) {
        const uint8_t authSlot = static_cast<uint8_t>(ep->playerSlot);
        EnterCriticalSection(&g_inLock);
        const bool muted = (authSlot <= LOCKSTEP_MAX_PLAYERS) ? g_peerMuted[authSlot] : false;
        ApplyUnpackedCursorToInfoLocked(ep->cursor, cur, authSlot, ep->colorIdx, ep->peerName, muted, nowMs);
        LeaveCriticalSection(&g_inLock);

        LsCursorV2 relay = { cur, authSlot };
        BroadcastToActivePeers(LS_CURSOR, &relay, sizeof(relay), nullptr, 0, endpointIdx);
        return;
    }

    if (parsedSlot < 1u || parsedSlot > static_cast<uint8_t>(LOCKSTEP_MAX_PLAYERS)) {
        parsedSlot = 1u;
    }
    if (static_cast<int>(parsedSlot) == g_localPlayerId.load(std::memory_order_acquire)) {
        return;
    }
    EnterCriticalSection(&g_inLock);
    uint8_t colorIdx = (parsedSlot > 0u) ? static_cast<uint8_t>(parsedSlot - 1u) : 0u;
    const char* name = (parsedSlot == 1u) ? "Host" : "";
    for (int i = 0; i < g_rosterCount; ++i) {
        if (g_roster[i].playerSlot == parsedSlot) {
            colorIdx = g_roster[i].colorIdx;
            name = g_roster[i].playerName;
            break;
        }
    }
    ApplyUnpackedCursorToInfoLocked(g_clientPeerCursors[parsedSlot], cur, parsedSlot,
                                    colorIdx, name, g_peerMuted[parsedSlot], nowMs);
    LeaveCriticalSection(&g_inLock);
}

static void ParseAndStoreRosterPayload(const BYTE* data, size_t size)
{
    const LockstepRosterEntry* src = nullptr;
    size_t count = 0;
    bool validFormat = false;
    if (size % sizeof(LockstepRosterEntry) == 0u) {
        count = size / sizeof(LockstepRosterEntry);
        if (count == 0u || data != nullptr) {
            src = reinterpret_cast<const LockstepRosterEntry*>(data);
            validFormat = true;
        }
    } else if (size >= 1u && ((size - 1u) % sizeof(LockstepRosterEntry)) == 0u) {
        const size_t n = (size - 1u) / sizeof(LockstepRosterEntry);
        if (data && data[0] == n) {
            count = n;
            src = reinterpret_cast<const LockstepRosterEntry*>(data + 1u);
            validFormat = true;
        }
    }
    if (!validFormat || count > static_cast<size_t>(LOCKSTEP_MAX_PLAYERS)) return;

    EnterCriticalSection(&g_inLock);
    int validOutCount = 0;
    for (size_t i = 0; i < count; ++i) {
        const uint8_t slot = src[i].playerSlot;
        if (slot < 1u || slot > static_cast<uint8_t>(LOCKSTEP_MAX_PLAYERS)) {
            continue;
        }
        g_roster[validOutCount] = src[i];
        g_roster[validOutCount].playerName[sizeof(g_roster[validOutCount].playerName) - 1u] = '\0';
        g_clientPeerCursors[slot].colorIdx = g_roster[validOutCount].colorIdx;
        strncpy_s(g_clientPeerCursors[slot].playerName,
                  sizeof(g_clientPeerCursors[slot].playerName),
                  g_roster[validOutCount].playerName, _TRUNCATE);
        if (g_roster[validOutCount].active == 0u && slot != 1u) {
            g_clientPeerCursors[slot].valid = false;
        }
        ++validOutCount;
    }
    g_rosterCount = validOutCount;
    LeaveCriticalSection(&g_inLock);
}

static void StoreHotJoinBarrierPayload(const BYTE* data, size_t size)
{
    if (!data || size != sizeof(uint64_t)) return;
    uint64_t target = 0ULL;
    memcpy(&target, data, sizeof(target));
    EnterCriticalSection(&g_inLock);
    g_hotJoinBarrierTick = target;
    g_hotJoinBarrierPending = true;
    LeaveCriticalSection(&g_inLock);
}

static void HandleClientIncomingDesyncHeader(const LsMessage& m)
{
    char desyncBuf[256] = "";
    const size_t n = m.Size() < sizeof(g_desync) - 1u ? m.Size() : sizeof(g_desync) - 1u;
    const BYTE* dp = m.Data();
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
    if (sscanf_s(desyncBuf, "the games differ after tick %llu", &tick) == 1) {
        Determinism_DumpMoneyTrace(tick);
    }
    DiagLog_Flush();
}

static DWORD WINAPI EndpointRecvThread(LPVOID lpParam)
{
    EndpointThreadStart start = *static_cast<EndpointThreadStart*>(lpParam);
    delete static_cast<EndpointThreadStart*>(lpParam);

    const int endpointIdx = start.endpointIdx;
    const bool isHostEp = (endpointIdx >= 0);
    PeerSlot* ep = ResolveEndpoint(endpointIdx);
    if (!ep) return 0;
    const SOCKET sock = start.sock;
    const uint32_t myGen = start.connGen;
    bool sawBye = false;

    while (sock != INVALID_SOCKET &&
           ep->state.load(std::memory_order_acquire) == PEER_ACTIVE &&
           ep->connGen.load(std::memory_order_acquire) == myGen) {
        const int ready = NetworkPollReadable(sock, 20);
        if (ready < 0) break;
        if (ready == 0) continue;
        if (ep->state.load(std::memory_order_acquire) != PEER_ACTIVE ||
            ep->connGen.load(std::memory_order_acquire) != myGen) {
            break;
        }
        LsHeader h = {};
        if (!NetworkRecvExact(sock, &h, sizeof(h)) || h.size > LS_MAX_PAYLOAD) break;
        LsMessage m;
        m.type = h.type;
        m.connGen = myGen;
        m.fromPlayerId = static_cast<uint8_t>(ep->playerSlot);
        if (!m.Resize(h.size)) break;
        if (h.size > 0u && !NetworkRecvExact(sock, m.Data(), h.size)) break;
        if (ep->state.load(std::memory_order_acquire) != PEER_ACTIVE ||
            ep->connGen.load(std::memory_order_acquire) != myGen) {
            break;
        }
        ep->lastReceivedMs.store(GetTickCount64(), std::memory_order_release);

        if (h.type == LS_PING) {
            if (m.Size() == sizeof(LsPing)) {
                LsPing p = {};
                memcpy(&p, m.Data(), sizeof(p));
                if (p.reply) {
                    const ULONGLONG now = GetTickCount64();
                    ep->rttMs.store(now >= p.sentMs ? (now - p.sentMs) : 0ULL, std::memory_order_release);
                    ep->rttKnown.store(true, std::memory_order_release);
                } else {
                    p.reply = 1;
                    (void)EnqueueToEndpoint(ep, LS_PING, &p, sizeof(p), nullptr, 0, true);
                }
            }
            continue;
        }
        if (h.type == LS_CURSOR) {
            if (!ep->desynced.load(std::memory_order_acquire)) {
                HandleIncomingCursor(endpointIdx, ep, m.Data(), m.Size());
            }
            continue;
        }
        if (h.type == LS_CLIENT_LOGS) {
            if (isHostEp && !m.Empty()) {
                DiagLog_SaveRemoteClientLogBundleEx(m.Data(), m.Size(), ep->playerSlot);
                ep->clientLogsReceived.store(true, std::memory_order_release);
            }
            continue;
        }
        if (h.type == LS_BYE) {
            sawBye = true;
            Logf("republicmp  LOCKSTEP: the other player left");
            break;
        }
        if (!isHostEp) {
            if (h.type == LS_RESYNC) {
                g_resyncReceived.store(true, std::memory_order_release);
                continue;
            }
            if (h.type == LS_ROSTER) {
                ParseAndStoreRosterPayload(m.Data(), m.Size());
                continue;
            }
            if (h.type == LS_HOTJOIN_BARRIER) {
                StoreHotJoinBarrierPayload(m.Data(), m.Size());
                continue;
            }
            if (h.type == LS_DESYNC) {
                HandleClientIncomingDesyncHeader(m);
                // Fall through to g_inbox so Poll logs per-object breakdown and uploads Client logs.
            } else if (h.type != LS_GRANT && h.type != LS_CMDS && h.type != LS_STATE) {
                continue;
            }
        } else {
            // Host-side filtering: drop evicted peer simulation frames & reject Host->Client-only frame types.
            if (ep->desynced.load(std::memory_order_acquire)) {
                continue;
            }
            if (h.type != LS_CMD && h.type != LS_ACK && h.type != LS_HASH &&
                h.type != LS_PAUSE && h.type != LS_SPEED) {
                continue;
            }
        }

        EnterCriticalSection(&g_inLock);
        g_inbox.push_back(std::move(m));
        g_inboxNonEmpty.store(true, std::memory_order_release);
        LeaveCriticalSection(&g_inLock);
    }

    if (ep->connGen.load(std::memory_order_acquire) == myGen) {
        ep->eofSeen.store(true, std::memory_order_release);
        if (ep->state.load(std::memory_order_acquire) == PEER_ACTIVE) {
            Logf("republicmp  LOCKSTEP: the connection is closed");
            if (isHostEp) {
                EnterCriticalSection(&g_inLock);
                ep->remoteBoost.store(0, std::memory_order_release);
                if (!ep->desynced.load(std::memory_order_acquire)) {
                    PushPeerHealthEventOnceLocked(*ep, myGen, sawBye ? "bye" : "eof");
                }
                LeaveCriticalSection(&g_inLock);

                if (!ep->desynced.load(std::memory_order_acquire)) {
                    DetachedReapJob job;
                    if (DetachEndpointIfMatchingGen(ep, myGen, false, 0u, &job)) {
                        EnqueueDetachedReapJob(job);
                    }
                }
            } else {
                EnterCriticalSection(&ep->sendLock);
                if (ep->connGen.load(std::memory_order_acquire) == myGen) {
                    ep->state.store(PEER_CLOSING, std::memory_order_release);
                    WakeAllConditionVariable(&ep->sendCv);
                }
                LeaveCriticalSection(&ep->sendLock);
            }
        }
    }
    DiagLog_Flush();
    return 0;
}

// ---------------------------------------------------------------------------
// Lifecycle, Session Setup & Dynamic Peer Management
// ---------------------------------------------------------------------------

static void ResetPeerSummaryMismatchStreaks(PeerSlot& peer)
{
    memset(peer.hardBitStreaks, 0, sizeof(peer.hardBitStreaks));
    memset(peer.softBitStreaks, 0, sizeof(peer.softBitStreaks));
}

static void ResetPeerSlotComparisonAndTelemetry(PeerSlot& peer)
{
    const ULONGLONG now = GetTickCount64();
    peer.joinTick.store(0ULL, std::memory_order_release);
    peer.completedTick.store(0ULL, std::memory_order_release);
    peer.lastReceivedMs.store(now, std::memory_order_release);
    peer.lastAckProgressMs.store(now, std::memory_order_release);
    peer.rttMs.store(0ULL, std::memory_order_release);
    peer.rttKnown.store(false, std::memory_order_release);
    peer.eofSeen.store(false, std::memory_order_release);
    peer.clientLogsReceived.store(false, std::memory_order_release);
    peer.silenceWarned = false;
    peer.remoteBoost.store(0, std::memory_order_release);
    peer.earlyHashCount = 0;
    ResetPeerSummaryMismatchStreaks(peer);
    peer.lastMatchedTick.store(0ULL, std::memory_order_release);
    peer.desynced.store(false, std::memory_order_release);
    peer.desyncText[0] = '\0';
    peer.cursor = {};
    peer.peerName[0] = '\0';
    peer.colorIdx = 0;
}

static bool AnyHostPeerActive()
{
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        if (g_peers[i].state.load(std::memory_order_acquire) == PEER_ACTIVE) return true;
    }
    return false;
}

static void ResetClientSideStateLocked()
{
    g_grants.clear();
    g_grantBacklog = 0;
    for (int i = 0; i <= LOCKSTEP_MAX_PLAYERS; ++i) {
        g_clientPeerCursors[i] = {};
    }
    g_hostStateKnown = false;
    g_hostState.paused = 1;
    g_hostState.speed = 1;
    g_hostState.speedControlMode = 0u;
    g_clientSpeedPolicyChanged = false;
    g_clientSpeedPolicyValue = COOP_SPEED_HOST_ONLY;
    g_resyncReceived.store(false, std::memory_order_release);
    ResetPeerSlotComparisonAndTelemetry(g_clientConn);
}

static void ResetState()
{
    EnterCriticalSection(&g_inLock);
    g_inbox.clear();
    g_inboxNonEmpty.store(false, std::memory_order_release);
    for (int i = 0; i <= LOCKSTEP_MAX_PLAYERS; ++i) {
        g_peerMuted[i] = false;
    }
    g_rosterCount = 0;
    memset(g_roster, 0, sizeof(g_roster));
    g_hotJoinBarrierPending = false;
    g_hotJoinBarrierTick = 0ULL;
    g_healthEvents.clear();
    g_pauseToggles = 0;
    g_hasPauseTarget = false;
    g_pauseTarget = false;
    g_speedRequest = 0;
    g_fallbackRemoteBoost = 0;
    memset(g_ownHashes, 0, sizeof(g_ownHashes));
    g_desync[0] = '\0';
    g_lastSoftDriftLogTick = 0;
    g_lastSoftDriftLogMask = 0;
    g_lastVehPosOnlyImmediateTick = 0;
    g_lastHostDesyncBreakdownMs = 0ULL;
    g_lastStallMs = 0;
    g_stalls = 0;
    g_lastGranted.store(0ULL, std::memory_order_release);
    g_lastHostPollMs.store(0ULL, std::memory_order_release);
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        ResetPeerSlotComparisonAndTelemetry(g_peers[i]);
    }
    ResetClientSideStateLocked();
    LeaveCriticalSection(&g_inLock);
}

static bool ActivateEndpointAndStartThreads(int endpointIdx, PeerSlot* ep, SOCKET s, uint32_t gen)
{
    EndpointThreadStart* sendArg = new EndpointThreadStart{ endpointIdx, gen, s };
    HANDLE hSend = CreateThread(nullptr, 0, EndpointSendThread, sendArg, CREATE_SUSPENDED, nullptr);
    if (!hSend) {
        delete sendArg;
        return false;
    }
    EndpointThreadStart* recvArg = new EndpointThreadStart{ endpointIdx, gen, s };
    HANDLE hRecv = CreateThread(nullptr, 0, EndpointRecvThread, recvArg, CREATE_SUSPENDED, nullptr);
    if (!hRecv) {
        delete recvArg;
        // state is still != PEER_ACTIVE, so resumed send thread exits immediately.
        ResumeThread(hSend);
        WaitForSingleObject(hSend, INFINITE);
        CloseHandle(hSend);
        return false;
    }

    EnterCriticalSection(&ep->sendLock);
    ep->sock = s;
    ep->sendThread = hSend;
    ep->recvThread = hRecv;
    ep->ctrlSendQueue.clear();
    ep->ctrlSendBytes = 0;
    ep->bulkSendQueue.clear();
    ep->sendCloseRequested = false;
    ep->sendByeOnClose = false;
    ep->byeSent.store(false, std::memory_order_release);
    ep->state.store(PEER_ACTIVE, std::memory_order_release);
    LeaveCriticalSection(&ep->sendLock);

    ResumeThread(hSend);
    ResumeThread(hRecv);
    return true;
}

void LockstepNet_HostInitSession()
{
    Locks();
    LockstepNet_Close();
    ResetState();
    g_isHost.store(true, std::memory_order_release);
    g_localPlayerId.store(1, std::memory_order_release);
    g_hostSessionInitialized.store(true, std::memory_order_release);
}

bool LockstepNet_HostAddPeer(int playerSlot, uintptr_t sockHandle, uint64_t joinTick,
                             const char* peerName, uint8_t colorIdx, volatile bool* cancel)
{
    const SOCKET s = static_cast<SOCKET>(sockHandle);
    if (s == INVALID_SOCKET) return false;
    Locks();
    if (playerSlot < 2 || playerSlot > LOCKSTEP_MAX_PLAYERS ||
        (TwoStates_IsActive() && playerSlot != 2)) {
        NetworkCloseSocket(s);
        return false;
    }
    if (!g_isHost.load(std::memory_order_acquire) ||
        !g_hostSessionInitialized.load(std::memory_order_acquire)) {
        if (g_clientConn.state.load(std::memory_order_acquire) == PEER_ACTIVE) {
            g_isHost.store(true, std::memory_order_release);
            g_localPlayerId.store(1, std::memory_order_release);
            g_hostSessionInitialized.store(true, std::memory_order_release);
        } else {
            LockstepNet_HostInitSession();
        }
    }

    const int peerIdx = playerSlot - 2;
    PeerSlot& peer = g_peers[peerIdx];
    DetachedReapJob oldJob;
    if (DetachEndpointIfMatchingGen(&peer, 0u, false, 0u, &oldJob)) {
        EnqueueDetachedReapJob(oldJob);
    }

    if ((cancel != nullptr && *cancel) || !NetworkInit() || !NetworkPrepareLockstepSocket(s)) {
        NetworkCloseSocket(s);
        return false;
    }

    const bool isSteam = SteamP2P_IsSteamSocket(s);
    uint64_t steamId = 0ULL;
    if (isSteam) {
        char peerAddr[64] = {};
        NetworkGetPeerName(s, peerAddr, sizeof(peerAddr));
        steamId = SteamP2P_ParseTargetSteamId(peerAddr);
    }

    const uint32_t gen = peer.connGen.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    const ULONGLONG nowMs = GetTickCount64();
    EnterCriticalSection(&g_inLock);
    ResetPeerSlotComparisonAndTelemetry(peer);
    peer.playerSlot = playerSlot;
    peer.steamIdHint = steamId;
    peer.isSteamP2P.store(isSteam, std::memory_order_release);
    peer.joinTick.store(joinTick, std::memory_order_release);
    peer.completedTick.store(joinTick, std::memory_order_release);
    peer.lastReceivedMs.store(nowMs, std::memory_order_release);
    peer.lastAckProgressMs.store(nowMs, std::memory_order_release);
    peer.colorIdx = colorIdx;
    strncpy_s(peer.peerName, sizeof(peer.peerName),
              (peerName && peerName[0]) ? peerName : "Client", _TRUNCATE);
    peer.cursor.playerSlot = static_cast<uint8_t>(playerSlot);
    peer.cursor.colorIdx = colorIdx;
    peer.cursor.muted = g_peerMuted[playerSlot];
    strncpy_s(peer.cursor.playerName, sizeof(peer.cursor.playerName), peer.peerName, _TRUNCATE);
    LeaveCriticalSection(&g_inLock);

    if (!ActivateEndpointAndStartThreads(peerIdx, &peer, s, gen)) {
        NetworkCloseSocket(s);
        return false;
    }
    if (cancel != nullptr && *cancel) {
        DetachedReapJob failJob;
        if (DetachEndpointIfMatchingGen(&peer, gen, false, 0u, &failJob)) {
            ExecuteDetachedReapJob(failJob);
        }
        return false;
    }

    g_peerAdmissionGen.fetch_add(1u, std::memory_order_acq_rel);
    Logf("republicmp  LOCKSTEP: connected as host (slot #%d '%s', joinTick=%llu)",
         playerSlot, peer.peerName, static_cast<unsigned long long>(joinTick));
    return true;
}

void LockstepNet_HostRemovePeer(int playerSlot, const char* reason, bool sendBye)
{
    if (playerSlot < 2 || playerSlot > LOCKSTEP_MAX_PLAYERS) return;
    Locks();
    const int peerIdx = playerSlot - 2;
    PeerSlot& peer = g_peers[peerIdx];
    if (peer.state.load(std::memory_order_acquire) == PEER_EMPTY &&
        peer.sock == INVALID_SOCKET) {
        return;
    }
    if (peer.desynced.load(std::memory_order_acquire) && !sendBye &&
        reason && strcmp(reason, "desync") == 0) {
        return;
    }

    const uint32_t prevGen = peer.connGen.load(std::memory_order_acquire);
    EnterCriticalSection(&g_inLock);
    peer.remoteBoost.store(0, std::memory_order_release);
    peer.desynced.store(false, std::memory_order_release);
    ResetPeerSummaryMismatchStreaks(peer);
    peer.cursor.valid = false;
    LeaveCriticalSection(&g_inLock);

    DetachedReapJob job;
    if (DetachEndpointIfMatchingGen(&peer, prevGen, sendBye, 0u, &job)) {
        EnqueueDetachedReapJob(job);
        Logf("republicmp  LOCKSTEP: removed peer slot #%d (reason=%s, sendBye=%d)",
             playerSlot, reason ? reason : "remove", sendBye ? 1 : 0);
    }
}

bool LockstepNet_ClientAdoptHost(int assignedPlayerSlot, uintptr_t sockHandle,
                                 uint64_t joinTick, volatile bool* cancel)
{
    const SOCKET s = static_cast<SOCKET>(sockHandle);
    if (s == INVALID_SOCKET) return false;
    Locks();
    if (assignedPlayerSlot < 2 || assignedPlayerSlot > LOCKSTEP_MAX_PLAYERS) {
        NetworkCloseSocket(s);
        return false;
    }

    EnterCriticalSection(&g_clientConn.sendLock);
    const SOCKET prevSock = g_clientConn.sock;
    LeaveCriticalSection(&g_clientConn.sendLock);
    const bool keepInProcessHost =
        AnyHostPeerActive() || g_hostSessionInitialized.load(std::memory_order_acquire);
    if (prevSock != s) {
        if (keepInProcessHost) {
            DetachedReapJob oldCli;
            if (DetachEndpointIfMatchingGen(&g_clientConn, 0u, false, 0u, &oldCli)) {
                ExecuteDetachedReapJob(oldCli);
            }
        } else {
            LockstepNet_Close();
        }
    }

    if ((cancel != nullptr && *cancel) || !NetworkInit() || !NetworkPrepareLockstepSocket(s)) {
        if (prevSock != s) {
            NetworkCloseSocket(s);
        } else if (!keepInProcessHost) {
            LockstepNet_Close();
        }
        return false;
    }

    if (keepInProcessHost) {
        EnterCriticalSection(&g_inLock);
        ResetClientSideStateLocked();
        LeaveCriticalSection(&g_inLock);
    } else {
        ResetState();
        g_isHost.store(false, std::memory_order_release);
        g_hostSessionInitialized.store(false, std::memory_order_release);
        g_localPlayerId.store(assignedPlayerSlot, std::memory_order_release);
    }

    const uint32_t gen = g_clientConn.connGen.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    const ULONGLONG nowMs = GetTickCount64();
    g_clientConn.playerSlot = 1; // Host is playerSlot 1
    g_clientConn.isSteamP2P.store(SteamP2P_IsSteamSocket(s), std::memory_order_release);
    g_clientConn.joinTick.store(joinTick, std::memory_order_release);
    g_clientConn.completedTick.store(joinTick, std::memory_order_release);
    g_clientConn.lastReceivedMs.store(nowMs, std::memory_order_release);
    g_clientConn.lastAckProgressMs.store(nowMs, std::memory_order_release);

    if (!ActivateEndpointAndStartThreads(kClientEndpointIdx, &g_clientConn, s, gen)) {
        NetworkCloseSocket(s);
        return false;
    }
    if (cancel != nullptr && *cancel) {
        LockstepNet_Close();
        return false;
    }
    Logf("republicmp  LOCKSTEP: connected as player (slot #%d, joinTick=%llu)",
         assignedPlayerSlot, static_cast<unsigned long long>(joinTick));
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
    const SOCKET s = NetworkHostAcceptOne(EffectiveLockstepPort(), timeoutMs, 0, cancel);
    if (s == INVALID_SOCKET) return false;
    const bool keepInProcessClient = (g_clientConn.state.load(std::memory_order_acquire) == PEER_ACTIVE);
    if (keepInProcessClient) {
        EnterCriticalSection(&g_inLock);
        memset(g_ownHashes, 0, sizeof(g_ownHashes));
        g_desync[0] = '\0';
        LeaveCriticalSection(&g_inLock);
        g_isHost.store(true, std::memory_order_release);
        g_localPlayerId.store(1, std::memory_order_release);
        g_hostSessionInitialized.store(true, std::memory_order_release);
    } else {
        LockstepNet_HostInitSession();
    }
    if (!LockstepNet_HostAddPeer(2, static_cast<uintptr_t>(s), 0ULL, "Player 2", 1u, cancel)) {
        if (!keepInProcessClient) LockstepNet_Close();
        return false;
    }
    return true;
}

bool LockstepNet_Join(const char* hostIp, DWORD timeoutMs, volatile bool* cancel)
{
    Locks();
    if (AnyHostPeerActive() || g_hostSessionInitialized.load(std::memory_order_acquire)) {
        DetachedReapJob oldCli;
        if (DetachEndpointIfMatchingGen(&g_clientConn, 0u, false, 0u, &oldCli)) {
            ExecuteDetachedReapJob(oldCli);
        }
    } else {
        LockstepNet_Close();
    }
    if (!NetworkInit()) return false;
    const ULONGLONG start = GetTickCount64();
    const uint16_t port = EffectiveLockstepPort();
    for (;;) {
        if (cancel != nullptr && *cancel) return false;
        const ULONGLONG elapsed = GetTickCount64() - start;
        const DWORD attemptMs = LockstepNet_ComputeJoinAttemptTimeoutMs(timeoutMs, elapsed);
        if (attemptMs == 0u) return false;
        const SOCKET s = NetworkConnect(hostIp, port, attemptMs, 0, cancel);
        if (s != INVALID_SOCKET) {
            return LockstepNet_ClientAdoptHost(2, static_cast<uintptr_t>(s), 0ULL, cancel);
        }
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
    if (host) {
        EnterCriticalSection(&g_peers[0].sendLock);
        const SOCKET prevSock = g_peers[0].sock;
        LeaveCriticalSection(&g_peers[0].sendLock);
        if (prevSock != s) {
            LockstepNet_HostInitSession();
        }
        if (!LockstepNet_HostAddPeer(2, sockHandle, 0ULL, "Player 2", 1u, cancel)) {
            LockstepNet_Close();
            return false;
        }
        return true;
    }
    return LockstepNet_ClientAdoptHost(2, sockHandle, 0ULL, cancel);
}

void LockstepNet_SendClientLogs(const char* reason)
{
    if (g_clientConn.state.load(std::memory_order_acquire) != PEER_ACTIVE ||
        g_clientConn.eofSeen.load(std::memory_order_acquire) ||
        !TwoStates_GetSendClientLogs()) {
        return;
    }
    static ULONGLONG s_lastLogSendMs = 0;
    const ULONGLONG now = GetTickCount64();
    const bool isCrash = (reason && strcmp(reason, "CRASH") == 0);
    if (!isCrash && s_lastLogSendMs != 0 && (now - s_lastLogSendMs) < 5000ULL) return;
    s_lastLogSendMs = now;

    std::vector<unsigned char> bundle;
    if (DiagLog_BuildClientLogBundle(bundle, reason)) {
        (void)EnqueueToEndpoint(&g_clientConn, LS_CLIENT_LOGS, bundle.data(), bundle.size(), nullptr, 0, true);
    }
}

void LockstepNet_Close()
{
    Locks();
    if (!g_isHost.load(std::memory_order_acquire) && LockstepNet_IsConnected()) {
        LockstepNet_SendClientLogs("DISCONNECT");
        DiagLog_Flush();
    }

    // Detach client connection (allowing up to 500ms graceful drain for LS_CLIENT_LOGS + LS_BYE).
    DetachedReapJob cliJob;
    const bool hadClient = DetachEndpointIfMatchingGen(&g_clientConn, 0u, true, 500u, &cliJob);
    if (hadClient) {
        ExecuteDetachedReapJob(cliJob);
    }

    // Signal all Host peers simultaneously and wait up to 500ms in parallel so queued LS_CMDS/LS_BYE flush cleanly.
    HANDLE drainHandles[LOCKSTEP_MAX_PEERS] = {};
    DWORD drainCount = 0u;
    const DWORD curTid = GetCurrentThreadId();
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        PeerSlot& ep = g_peers[i];
        EnterCriticalSection(&ep.sendLock);
        if (ep.sock != INVALID_SOCKET || ep.sendThread != nullptr) {
            ep.sendCloseRequested = true;
            ep.sendByeOnClose = true;
            WakeAllConditionVariable(&ep.sendCv);
            if (ep.sendThread != nullptr && GetThreadId(ep.sendThread) != curTid) {
                HANDLE dup = nullptr;
                if (DuplicateHandle(GetCurrentProcess(), ep.sendThread, GetCurrentProcess(),
                                    &dup, SYNCHRONIZE | THREAD_QUERY_LIMITED_INFORMATION, FALSE, 0)) {
                    drainHandles[drainCount++] = dup;
                }
            }
        }
        LeaveCriticalSection(&ep.sendLock);
    }
    if (drainCount > 0u) {
        WaitForMultipleObjects(drainCount, drainHandles, TRUE, 500u);
        for (DWORD i = 0u; i < drainCount; ++i) {
            CloseHandle(drainHandles[i]);
        }
    }
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        DetachedReapJob peerJob;
        if (DetachEndpointIfMatchingGen(&g_peers[i], 0u, true, 0u, &peerJob)) {
            EnqueueDetachedReapJob(peerJob);
        }
    }
    StopAndJoinReaperThread();

    g_isHost.store(false, std::memory_order_release);
    g_hostSessionInitialized.store(false, std::memory_order_release);
    g_localPlayerId.store(0, std::memory_order_release);
    g_lastHostPollMs.store(0ULL, std::memory_order_release);

    EnterCriticalSection(&g_inLock);
    g_inbox.clear();
    g_inboxNonEmpty.store(false, std::memory_order_release);
    g_grants.clear();
    g_grantBacklog = 0;
    g_rosterCount = 0;
    memset(g_roster, 0, sizeof(g_roster));
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        g_peers[i].cursor = {};
        g_peers[i].remoteBoost.store(0, std::memory_order_release);
        g_peers[i].desynced.store(false, std::memory_order_release);
        ResetPeerSummaryMismatchStreaks(g_peers[i]);
    }
    ResetPeerSummaryMismatchStreaks(g_clientConn);
    for (int i = 0; i <= LOCKSTEP_MAX_PLAYERS; ++i) {
        g_clientPeerCursors[i] = {};
        g_peerMuted[i] = false;
    }
    g_resyncReceived.store(false, std::memory_order_release);
    g_hotJoinBarrierPending = false;
    g_hotJoinBarrierTick = 0ULL;
    g_pauseToggles = 0;
    g_hasPauseTarget = false;
    g_pauseTarget = false;
    g_speedRequest = 0;
    g_fallbackRemoteBoost = 0;
    g_hostStateKnown = false;
    g_clientSpeedPolicyChanged = false;
    g_clientSpeedPolicyValue = COOP_SPEED_HOST_ONLY;
    g_healthEvents.clear();
    LeaveCriticalSection(&g_inLock);
    DiagLog_Flush();
}

void LockstepNet_ResetTelemetry()
{
    Locks();
    if (LockstepNet_IsConnected()) return;
    ResetState();
    EnterCriticalSection(&g_inLock);
    g_speedControlMode.store(COOP_SPEED_HOST_ONLY, std::memory_order_release);
    LeaveCriticalSection(&g_inLock);
}

uint32_t LockstepNet_GetPeerAdmissionGen()
{
    return g_peerAdmissionGen.load(std::memory_order_acquire);
}

int LockstepNet_ActivePeerCount()
{
    if (g_isHost.load(std::memory_order_acquire)) {
        int active = 0;
        for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
            if (IsPeerAdmitted(g_peers[i])) ++active;
        }
        return active;
    }
    return (g_clientConn.state.load(std::memory_order_acquire) == PEER_ACTIVE &&
            !g_clientConn.eofSeen.load(std::memory_order_acquire))
               ? 1
               : 0;
}

bool LockstepNet_HasAnyConnectedOrReapingHostPeer()
{
    if (!g_isHost.load(std::memory_order_acquire)) return false;
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        if (g_peers[i].state.load(std::memory_order_acquire) == PEER_ACTIVE) {
            return true;
        }
    }
    return false;
}

void LockstepNet_SetPeerDesyncedForTest(int playerSlot, bool desynced)
{
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        if (g_peers[i].playerSlot == playerSlot &&
            g_peers[i].state.load(std::memory_order_acquire) == PEER_ACTIVE) {
            g_peers[i].desynced.store(desynced, std::memory_order_release);
            return;
        }
    }
}

bool LockstepNet_IsConnected()
{
    return LockstepNet_ActivePeerCount() > 0;
}

bool LockstepNet_IsHost()
{
    return g_isHost.load(std::memory_order_acquire);
}

bool LockstepNet_IsSteamP2P()
{
    if (g_isHost.load(std::memory_order_acquire)) {
        for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
            if (IsPeerAdmitted(g_peers[i]) && g_peers[i].isSteamP2P.load(std::memory_order_acquire)) {
                return true;
            }
        }
        return false;
    }
    return g_clientConn.state.load(std::memory_order_acquire) == PEER_ACTIVE &&
           g_clientConn.isSteamP2P.load(std::memory_order_acquire);
}

int LockstepNet_LocalPlayerId()
{
    if (g_isHost.load(std::memory_order_acquire)) {
        return (g_hostSessionInitialized.load(std::memory_order_acquire) || LockstepNet_ActivePeerCount() > 0)
                   ? 1
                   : 0;
    }
    return LockstepNet_IsConnected() ? g_localPlayerId.load(std::memory_order_acquire) : 0;
}

int LockstepNet_SlowestPeerSlot(char* outName, size_t cap)
{
    if (outName && cap > 0) outName[0] = '\0';
    if (!g_isHost.load(std::memory_order_acquire)) return 0;

    int bestIdx = -1;
    unsigned long long minCompleted = ~0ULL;
    ULONGLONG worstRtt = 0ULL;
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        if (!IsPeerAdmitted(g_peers[i])) continue;
        const unsigned long long eff = std::max(
            g_peers[i].completedTick.load(std::memory_order_acquire),
            g_peers[i].joinTick.load(std::memory_order_acquire));
        const ULONGLONG rtt = g_peers[i].rttMs.load(std::memory_order_acquire);
        if (bestIdx < 0 || eff < minCompleted || (eff == minCompleted && rtt > worstRtt)) {
            bestIdx = i;
            minCompleted = eff;
            worstRtt = rtt;
        }
    }
    if (bestIdx < 0) return 0;
    if (outName && cap > 0) {
        Locks();
        EnterCriticalSection(&g_inLock);
        strncpy_s(outName, cap, g_peers[bestIdx].peerName, _TRUNCATE);
        LeaveCriticalSection(&g_inLock);
    }
    return g_peers[bestIdx].playerSlot;
}

bool LockstepNet_FormatTransportDiag(char* out, size_t outCap)
{
    if (!out || outCap == 0) return false;
    out[0] = '\0';
    Locks();
    if (g_isHost.load(std::memory_order_acquire)) {
        for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
            if (!IsPeerAdmitted(g_peers[i])) continue;
            EnterCriticalSection(&g_peers[i].sendLock);
            const SOCKET s = g_peers[i].sock;
            LeaveCriticalSection(&g_peers[i].sendLock);
            if (s != INVALID_SOCKET && NetworkFormatSocketDiag(s, out, outCap)) {
                return true;
            }
        }
        return false;
    }
    EnterCriticalSection(&g_clientConn.sendLock);
    const SOCKET s = g_clientConn.sock;
    LeaveCriticalSection(&g_clientConn.sendLock);
    return NetworkFormatSocketDiag(s, out, outCap);
}

int LockstepNet_CheckPeerHealthAndDrainEvents(ULONGLONG tcpSilenceMs, ULONGLONG steamSilenceMs,
                                              LockstepPeerHealthEvent* outEvents, int maxEvents)
{
    Locks();
    if (g_isHost.load(std::memory_order_acquire)) {
        const ULONGLONG now = GetTickCount64();
        for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
            PeerSlot& peer = g_peers[i];
            if (peer.state.load(std::memory_order_acquire) != PEER_ACTIVE) continue;
            if (peer.desynced.load(std::memory_order_acquire)) continue;

            const uint32_t gen = peer.connGen.load(std::memory_order_acquire);
            if (peer.eofSeen.load(std::memory_order_acquire)) {
                EnterCriticalSection(&g_inLock);
                PushPeerHealthEventOnceLocked(peer, gen, "eof");
                LeaveCriticalSection(&g_inLock);
                LockstepNet_HostRemovePeer(peer.playerSlot, "eof", false);
                continue;
            }

            const ULONGLONG last = peer.lastReceivedMs.load(std::memory_order_acquire);
            const ULONGLONG silenceMs = (now >= last) ? (now - last) : 0ULL;
            const bool isSteam = peer.isSteamP2P.load(std::memory_order_acquire);
            const ULONGLONG limitMs = isSteam
                ? (steamSilenceMs > 0ULL ? steamSilenceMs : 20000ULL)
                : (tcpSilenceMs > 0ULL ? tcpSilenceMs : 20000ULL);

            if (silenceMs >= 4000ULL && !peer.silenceWarned) {
                peer.silenceWarned = true;
                char diag[192] = "";
                EnterCriticalSection(&peer.sendLock);
                const SOCKET s = peer.sock;
                LeaveCriticalSection(&peer.sendLock);
                if (s != INVALID_SOCKET) {
                    (void)NetworkFormatSocketDiag(s, diag, sizeof(diag));
                }
                DiagLog_Printf("NET", "[LOCKSTEP_HEALTH] silence_warn slot=%d silenceMs=%llu limitMs=%llu steam=%d diag=[%s]",
                               peer.playerSlot,
                               static_cast<unsigned long long>(silenceMs),
                               static_cast<unsigned long long>(limitMs),
                               isSteam ? 1 : 0, diag);
            } else if (silenceMs < 4000ULL && peer.silenceWarned) {
                peer.silenceWarned = false;
            }

            if (silenceMs > limitMs) {
                EnterCriticalSection(&g_inLock);
                PushPeerHealthEventOnceLocked(peer, gen, "silence_timeout");
                LeaveCriticalSection(&g_inLock);
                DiagLog_Printf("NET", "[LOCKSTEP_HEALTH] silence_timeout slot=%d silenceMs=%llu limitMs=%llu",
                               peer.playerSlot,
                               static_cast<unsigned long long>(silenceMs),
                               static_cast<unsigned long long>(limitMs));
                LockstepNet_HostRemovePeer(peer.playerSlot, "silence_timeout", false);
                continue;
            }

            const unsigned long long effCompleted = std::max(
                peer.completedTick.load(std::memory_order_acquire),
                peer.joinTick.load(std::memory_order_acquire));
            const unsigned long long lastGranted = g_lastGranted.load(std::memory_order_acquire);
            const ULONGLONG lastPoll = g_lastHostPollMs.load(std::memory_order_acquire);
            const bool hostPollingNow = (lastPoll != 0ULL) && (now >= lastPoll) && ((now - lastPoll) < 1000ULL);
            if (lastGranted <= effCompleted || !hostPollingNow) {
                peer.lastAckProgressMs.store(now, std::memory_order_release);
            } else {
                const ULONGLONG lastAck = peer.lastAckProgressMs.load(std::memory_order_acquire);
                const ULONGLONG ackStallMs = (now >= lastAck) ? (now - lastAck) : 0ULL;
                if (ackStallMs > limitMs) {
                    EnterCriticalSection(&g_inLock);
                    PushPeerHealthEventOnceLocked(peer, gen, "silence_timeout");
                    LeaveCriticalSection(&g_inLock);
                    DiagLog_Printf("NET", "[LOCKSTEP_HEALTH] ack_stall_timeout slot=%d ackStallMs=%llu granted=%llu completed=%llu limitMs=%llu",
                                   peer.playerSlot,
                                   static_cast<unsigned long long>(ackStallMs),
                                   lastGranted, effCompleted,
                                   static_cast<unsigned long long>(limitMs));
                    LockstepNet_HostRemovePeer(peer.playerSlot, "silence_timeout", false);
                }
            }
        }
    }

    if (!outEvents || maxEvents <= 0) return 0;
    int drained = 0;
    EnterCriticalSection(&g_inLock);
    while (drained < maxEvents && !g_healthEvents.empty()) {
        outEvents[drained++] = g_healthEvents.front();
        g_healthEvents.pop_front();
    }
    LeaveCriticalSection(&g_inLock);
    return drained;
}

void LockstepNet_BroadcastRoster(const LockstepRosterEntry* entries, int count)
{
    if (count < 0) count = 0;
    if (count > LOCKSTEP_MAX_PLAYERS) count = LOCKSTEP_MAX_PLAYERS;
    Locks();
    EnterCriticalSection(&g_inLock);
    g_rosterCount = (entries != nullptr) ? count : 0;
    for (int i = 0; i < g_rosterCount; ++i) {
        g_roster[i] = entries[i];
        g_roster[i].playerName[sizeof(g_roster[i].playerName) - 1u] = '\0';
        const int slot = static_cast<int>(g_roster[i].playerSlot);
        if (slot >= 2 && slot <= LOCKSTEP_MAX_PLAYERS) {
            PeerSlot& peer = g_peers[slot - 2];
            peer.colorIdx = g_roster[i].colorIdx;
            strncpy_s(peer.peerName, sizeof(peer.peerName), g_roster[i].playerName, _TRUNCATE);
            peer.cursor.colorIdx = g_roster[i].colorIdx;
            strncpy_s(peer.cursor.playerName, sizeof(peer.cursor.playerName), g_roster[i].playerName, _TRUNCATE);
        }
    }
    LeaveCriticalSection(&g_inLock);

    if (g_isHost.load(std::memory_order_acquire) && entries && g_rosterCount > 0) {
        BroadcastToActivePeers(LS_ROSTER, entries,
                               static_cast<size_t>(g_rosterCount) * sizeof(LockstepRosterEntry));
    }
}

int LockstepNet_GetRoster(LockstepRosterEntry* outEntries, int maxEntries)
{
    if (!outEntries || maxEntries <= 0) return 0;
    Locks();
    EnterCriticalSection(&g_inLock);
    if (g_rosterCount > 0) {
        const int n = std::min(g_rosterCount, maxEntries);
        memcpy(outEntries, g_roster, static_cast<size_t>(n) * sizeof(LockstepRosterEntry));
        LeaveCriticalSection(&g_inLock);
        return n;
    }
    int synth = 0;
    if (g_isHost.load(std::memory_order_acquire) &&
        (g_hostSessionInitialized.load(std::memory_order_acquire) || LockstepNet_ActivePeerCount() > 0)) {
        LockstepRosterEntry hostEntry = {};
        hostEntry.playerSlot = 1u;
        hostEntry.colorIdx = 0u;
        hostEntry.active = 1u;
        hostEntry.rttMs = 0u;
        strncpy_s(hostEntry.playerName, sizeof(hostEntry.playerName), "Host", _TRUNCATE);
        outEntries[synth++] = hostEntry;
        for (int i = 0; i < LOCKSTEP_MAX_PEERS && synth < maxEntries; ++i) {
            if (!IsPeerAdmitted(g_peers[i])) continue;
            LockstepRosterEntry pe = {};
            pe.playerSlot = static_cast<uint8_t>(g_peers[i].playerSlot);
            pe.colorIdx = g_peers[i].colorIdx;
            pe.active = 1u;
            const ULONGLONG rtt = g_peers[i].rttMs.load(std::memory_order_acquire);
            pe.rttMs = static_cast<uint16_t>(rtt > 65535ULL ? 65535u : rtt);
            strncpy_s(pe.playerName, sizeof(pe.playerName), g_peers[i].peerName, _TRUNCATE);
            outEntries[synth++] = pe;
        }
    }
    LeaveCriticalSection(&g_inLock);
    return synth;
}

void LockstepNet_SendHotJoinBarrier(uint64_t targetTick)
{
    if (!g_isHost.load(std::memory_order_acquire)) return;
    BroadcastToActivePeers(LS_HOTJOIN_BARRIER, &targetTick, sizeof(targetTick));
}

template <typename T>
static bool TakeLatchedInLockValue(bool& pendingFlag, const T& latchedVal, T* outVal)
{
    Locks();
    EnterCriticalSection(&g_inLock);
    if (!pendingFlag) {
        LeaveCriticalSection(&g_inLock);
        return false;
    }
    if (outVal) *outVal = latchedVal;
    pendingFlag = false;
    LeaveCriticalSection(&g_inLock);
    return true;
}

bool LockstepNet_TakeHotJoinBarrier(uint64_t* outTargetTick)
{
    return TakeLatchedInLockValue(g_hotJoinBarrierPending, g_hotJoinBarrierTick, outTargetTick);
}

static void ApplySpeedControlModeLocked(int clamped)
{
    g_speedControlMode.store(clamped, std::memory_order_release);
    if (clamped < COOP_SPEED_FULL_EQUAL) {
        g_fallbackRemoteBoost = 0;
        for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
            g_peers[i].remoteBoost.store(0, std::memory_order_release);
        }
        if (clamped < COOP_SPEED_CLIENT_NORMAL) {
            g_speedRequest = 0;
        }
        if (clamped < COOP_SPEED_CLIENT_PAUSE) {
            g_pauseToggles = 0;
            g_hasPauseTarget = false;
        }
    }
}

void LockstepNet_SetSpeedControlMode(int mode)
{
    const int clamped = ClampCoopSpeedControlMode(mode);
    Locks();
    EnterCriticalSection(&g_inLock);
    ApplySpeedControlModeLocked(clamped);
    LeaveCriticalSection(&g_inLock);
}

int LockstepNet_GetSpeedControlMode()
{
    Locks();
    EnterCriticalSection(&g_inLock);
    const int mode = g_speedControlMode.load(std::memory_order_acquire);
    LeaveCriticalSection(&g_inLock);
    return mode;
}

bool LockstepNet_TakeClientSpeedPolicyChanged(int* outNewMode)
{
    return TakeLatchedInLockValue(g_clientSpeedPolicyChanged, g_clientSpeedPolicyValue, outNewMode);
}

void LockstepNet_SetHostOnlySpeedControl(bool hostOnly)
{
    LockstepNet_SetSpeedControlMode(hostOnly ? COOP_SPEED_HOST_ONLY : COOP_SPEED_FULL_EQUAL);
}

bool LockstepNet_IsHostOnlySpeedControl()
{
    return LockstepNet_GetSpeedControlMode() == COOP_SPEED_HOST_ONLY;
}

static bool IsGlobalDesynced()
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

unsigned long long LockstepNet_LastMatchedTick()
{
    if (g_isHost.load(std::memory_order_acquire)) {
        unsigned long long minMatched = ~0ULL;
        bool anyActive = false;
        for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
            if (!IsPeerAdmitted(g_peers[i])) continue;
            anyActive = true;
            const unsigned long long m = g_peers[i].lastMatchedTick.load(std::memory_order_acquire);
            if (m < minMatched) minMatched = m;
        }
        if (anyActive) return (minMatched == ~0ULL) ? 0ULL : minMatched;
    }
    return g_peers[0].lastMatchedTick.load(std::memory_order_acquire);
}

// ---------------------------------------------------------------------------
// State comparison (Host per-peer N-way StateHash & Mode=0 Single-Peer Eviction)
// ---------------------------------------------------------------------------

static bool MoneyValDiffers(double a, double b, double eps)
{
    return !isfinite(a) || !isfinite(b) || fabs(a - b) > eps;
}

static bool AnySummaryMoneyDiffers(const StateSummary& a, const StateSummary& b, double eps)
{
    return MoneyValDiffers(a.rub, b.rub, eps) ||
           MoneyValDiffers(a.usd, b.usd, eps) ||
           MoneyValDiffers(a.rubState[0], b.rubState[0], eps) ||
           MoneyValDiffers(a.rubState[1], b.rubState[1], eps) ||
           MoneyValDiffers(a.usdState[0], b.usdState[0], eps) ||
           MoneyValDiffers(a.usdState[1], b.usdState[1], eps);
}

static uint32_t DiffBit(bool cond, unsigned shift)
{
    return cond ? (1u << shift) : 0u;
}

static void AppendWhatIf(bool cond, char* what, size_t whatSize, const char* token)
{
    if (cond) strcat_s(what, whatSize, token);
}

static void EvaluateStateSummaryDiff(const StateSummary& a, const StateSummary& b,
                                     bool& bldSoftDiff, bool& conSoftDiff,
                                     bool& vehLogicalDiff, bool& vehPosDiff,
                                     bool& citSoftDiff, bool& moneyDiff,
                                     char* what, size_t whatSize,
                                     uint32_t* outHardMask = nullptr,
                                     uint32_t* outSoftMask = nullptr)
{
    const bool clockDiff     = (a.hashClock != b.hashClock);
    const bool bldCountDiff  = (a.buildings != b.buildings);
    bldSoftDiff              = (!bldCountDiff && a.hashBuildings != b.hashBuildings);
    const bool conCountDiff  = (a.constructions != b.constructions);
    conSoftDiff              = (!conCountDiff && a.hashConstructions != b.hashConstructions);
    const bool vehCountDiff  = (a.vehicles != b.vehicles);
    vehLogicalDiff           = (!vehCountDiff && a.hashVehicles != b.hashVehicles);
    vehPosDiff               = (!vehCountDiff && a.hashVehiclesPos != b.hashVehiclesPos);
    const bool citCountDiff  = (a.citizens != b.citizens);
    citSoftDiff              = (!citCountDiff && a.hashCitizens != b.hashCitizens);
    const bool netDiff       = (a.hashNetworks != b.hashNetworks);
    const bool lineDiff      = (a.lines != b.lines || a.hashLines != b.hashLines);
    const bool loanDiff      = (a.loans != b.loans || a.hashLoans != b.hashLoans);
    const bool researchDiff  = (a.hashResearch != b.hashResearch);
    const bool spaceDiff     = (a.hashSpace != b.hashSpace);
    const bool pluginsDiff   = (a.hashPlugins != b.hashPlugins);
    moneyDiff                = AnySummaryMoneyDiffers(a, b, 0.05);
    const bool hardMoneyDiff = AnySummaryMoneyDiffers(a, b, 1.0);

    const uint32_t hardMask =
        DiffBit(clockDiff, 0u) | DiffBit(bldCountDiff, 1u) | DiffBit(conCountDiff, 2u) |
        DiffBit(vehCountDiff, 3u) | DiffBit(citCountDiff, 4u) | DiffBit(netDiff, 5u) |
        DiffBit(lineDiff, 6u) | DiffBit(loanDiff, 7u) | DiffBit(spaceDiff, 8u) |
        DiffBit(pluginsDiff, 9u);
    const uint32_t softMask =
        DiffBit(researchDiff, 0u) | DiffBit(hardMoneyDiff, 1u) | DiffBit(vehLogicalDiff, 2u) |
        DiffBit(bldSoftDiff, 3u) | DiffBit(conSoftDiff, 4u) | DiffBit(citSoftDiff, 5u);
    if (outHardMask) *outHardMask = hardMask;
    if (outSoftMask) *outSoftMask = softMask;

    what[0] = '\0';
    AppendWhatIf(clockDiff,      what, whatSize, "clock ");
    AppendWhatIf(bldCountDiff,   what, whatSize, "buildings ");
    AppendWhatIf(conCountDiff,   what, whatSize, "constructions ");
    AppendWhatIf(vehCountDiff,   what, whatSize, "vehicles ");
    AppendWhatIf(citCountDiff,   what, whatSize, "citizens ");
    AppendWhatIf(netDiff,        what, whatSize, "networks ");
    AppendWhatIf(lineDiff,       what, whatSize, "lines ");
    AppendWhatIf(loanDiff,       what, whatSize, "loans ");
    AppendWhatIf(researchDiff,   what, whatSize, "research ");
    AppendWhatIf(spaceDiff,      what, whatSize, "space ");
    AppendWhatIf(pluginsDiff,    what, whatSize, "plugins ");
    AppendWhatIf(hardMoneyDiff,  what, whatSize, "money ");
    AppendWhatIf(vehLogicalDiff, what, whatSize, "veh-logical ");
    AppendWhatIf(bldSoftDiff,    what, whatSize, "bld-storage ");
    AppendWhatIf(conSoftDiff,    what, whatSize, "con-progress ");
    AppendWhatIf(citSoftDiff,    what, whatSize, "citizens-state ");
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

static void SendDesyncPacketToPeer(PeerSlot& peer, const char* desyncBuf)
{
    if (CoopPluginSync_GetActiveRegisteredCount() > 0u) {
        const size_t msgLen = strlen(desyncBuf);
        std::vector<uint8_t> desyncWire(msgLen + 1u);
        memcpy(desyncWire.data(), desyncBuf, msgLen + 1u);
        CoopPluginSync_AppendDesyncPeerTail(desyncWire);
        (void)EnqueueToEndpoint(&peer, LS_DESYNC, desyncWire.data(), desyncWire.size(), nullptr, 0, true);
    } else {
        (void)EnqueueToEndpoint(&peer, LS_DESYNC, desyncBuf, strlen(desyncBuf), nullptr, 0, true);
    }
}

static void HandleConfirmedPeerDesync(int peerIdx, PeerSlot& peer, unsigned long long tick,
                                      const StateSummary& a, const StateSummary& b,
                                      const char* what, bool isLiveSessionPeer)
{
    char desyncBuf[256] = "";
    _snprintf_s(desyncBuf, sizeof(desyncBuf), _TRUNCATE, "the games differ after tick %llu: %s", tick, what);
    strncpy_s(peer.desyncText, sizeof(peer.desyncText), desyncBuf, _TRUNCATE);

    const bool singlePeerIsolate = isLiveSessionPeer && !TwoStates_IsActive();
    if (singlePeerIsolate) {
        char peerNameSnap[48] = "Client";
        const uint32_t curGen = peer.connGen.load(std::memory_order_acquire);
        Locks();
        EnterCriticalSection(&g_inLock);
        peer.remoteBoost.store(0, std::memory_order_release);
        peer.cursor.valid = false;
        if (peer.peerName[0]) {
            strncpy_s(peerNameSnap, sizeof(peerNameSnap), peer.peerName, _TRUNCATE);
        }
        PushPeerHealthEventOnceLocked(peer, curGen, "desync");
        LeaveCriticalSection(&g_inLock);

        if (H && H->log) {
            Logf("republicmp  LOCKSTEP: DESYNC - %s (isolating player #%d '%s')",
                 desyncBuf, peer.playerSlot, peerNameSnap);
        }
        LogDesyncSummaryLines(a, b);
        const ULONGLONG nowMs = GetTickCount64();
        if (g_lastHostDesyncBreakdownMs == 0ULL || (nowMs - g_lastHostDesyncBreakdownMs) >= 30000ULL) {
            g_lastHostDesyncBreakdownMs = nowMs;
            StateHash_LogDesyncBreakdown(what, tick);
        }
        SendDesyncPacketToPeer(peer, desyncBuf);
        peer.desynced.store(true, std::memory_order_release);

        ScheduleDelayedDesyncReap(peerIdx, curGen, 1500ULL);

        char toast[256] = {};
        _snprintf_s(toast, sizeof(toast), _TRUNCATE,
                    Tr("⚠ Игрок #%d %s отключён (рассинхронизация)",
                       "⚠ Player #%d %s disconnected (desync)"),
                    peer.playerSlot, peerNameSnap);
        TwoStates_AddToast(toast, 2);
    } else {
        Locks();
        EnterCriticalSection(&g_inLock);
        memcpy(g_desync, desyncBuf, sizeof(g_desync));
        LeaveCriticalSection(&g_inLock);
        if (H && H->log) {
            Logf("republicmp  LOCKSTEP: DESYNC - %s", desyncBuf);
        }
        LogDesyncSummaryLines(a, b);
        StateHash_LogDesyncBreakdown(what, tick);
        if (isLiveSessionPeer) {
            SendDesyncPacketToPeer(peer, desyncBuf);
        }
    }

    Determinism_DumpMoneyTrace(tick);
    DiagLog_Flush();
    CrashUpload_NotifyDesyncAsync(desyncBuf, tick);
}

static int AdvanceCategoryBitStreaks(uint8_t* streaks, unsigned numBits, uint32_t activeMask)
{
    int maxStreak = 0;
    for (unsigned b = 0u; b < numBits; ++b) {
        if ((activeMask & (1u << b)) != 0u) {
            if (streaks[b] < 255u) {
                ++streaks[b];
            }
        } else {
            streaks[b] = 0u;
        }
        if (static_cast<int>(streaks[b]) > maxStreak) {
            maxStreak = static_cast<int>(streaks[b]);
        }
    }
    return maxStreak;
}

static int AdvancePeerSummaryMismatchStreak(PeerSlot& peer, uint32_t hardMask,
                                            uint32_t softMask, int* outConfirmChecks)
{
    if (hardMask != 0u) {
        memset(peer.softBitStreaks, 0, sizeof(peer.softBitStreaks));
        *outConfirmChecks = kHardDesyncConfirmChecks;
        return AdvanceCategoryBitStreaks(peer.hardBitStreaks, kNumHardDiffBits, hardMask);
    }
    memset(peer.hardBitStreaks, 0, sizeof(peer.hardBitStreaks));
    *outConfirmChecks = kSoftOnlyDesyncConfirmChecks;
    return AdvanceCategoryBitStreaks(peer.softBitStreaks, kNumSoftDiffBits, softMask);
}

static void RequestAndLogInTransitSoftDrift(unsigned long long tick,
                                            const StateSummary& a, const StateSummary& b,
                                            bool urgentSoftHealableDiff,
                                            bool bldSoftDiff, bool conSoftDiff,
                                            bool vehLogicalDiff, bool vehPosDiff,
                                            bool moneyDiff, bool researchDiff)
{
    if (urgentSoftHealableDiff) {
        VehicleSoftSync_RequestImmediateSweep();
    } else if (g_lastVehPosOnlyImmediateTick == 0 || tick >= g_lastVehPosOnlyImmediateTick + 180) {
        const unsigned long long lastDone = VehicleSoftSync_LastSweepDoneTick();
        if (lastDone == 0ULL || tick >= lastDone + 90ULL) {
            g_lastVehPosOnlyImmediateTick = tick;
            VehicleSoftSync_RequestImmediate();
        }
    }
    const unsigned curMask =
        DiffBit(bldSoftDiff, 0u) | DiffBit(conSoftDiff, 1u) | DiffBit(vehLogicalDiff, 2u) |
        DiffBit(vehPosDiff, 3u) | DiffBit(moneyDiff, 5u) | DiffBit(researchDiff, 6u);
    const bool timerElapsed = (tick >= g_lastSoftDriftLogTick + 300);
    const bool newFlagActivated = ((curMask & ~g_lastSoftDriftLogMask) != 0u);
    if (!timerElapsed && !newFlagActivated) return;

    if (timerElapsed) {
        g_lastSoftDriftLogTick = tick;
        g_lastSoftDriftLogMask = curMask;
    } else {
        g_lastSoftDriftLogMask |= curMask;
    }
    if (H && H->log) {
        Logf("republicmp  SOFT_SYNC: tick %llu in-transit drift (bldSoft=%d conSoft=%d vehLogic=%d vehPos=%d money=%d res=%d, buildings %d/%d con %d/%d vehicles %d/%d cargo %.2f/%.2f rub %.2f/%.2f) - healing via LS_CMD_VEHICLE_SOFT_SYNC",
             tick, (int)bldSoftDiff, (int)conSoftDiff, (int)vehLogicalDiff, (int)vehPosDiff, (int)moneyDiff, (int)researchDiff,
             a.buildings, b.buildings, a.constructions, b.constructions, a.vehicles, b.vehicles, a.cargoTotal, b.cargoTotal,
             a.rub, b.rub);
    }
}

static void ComparePeerSummaryPair(int peerIdx, PeerSlot& peer, unsigned long long tick,
                                   const StateSummary& a, const StateSummary& b, bool isLiveSessionPeer)
{
    if (peer.desynced.load(std::memory_order_acquire)) return;
    if ((!isLiveSessionPeer || TwoStates_IsActive()) && IsGlobalDesynced()) return;

    char what[256] = "";
    bool bldSoftDiff = false, conSoftDiff = false, vehLogicalDiff = false;
    bool vehPosDiff = false, citSoftDiff = false, moneyDiff = false;
    uint32_t hardMask = 0u, softMask = 0u;
    EvaluateStateSummaryDiff(a, b, bldSoftDiff, conSoftDiff, vehLogicalDiff,
                             vehPosDiff, citSoftDiff, moneyDiff, what, sizeof(what),
                             &hardMask, &softMask);

    const bool researchDiff = (a.hashResearch != b.hashResearch);
    const bool urgentSoftHealableDiff =
        bldSoftDiff || conSoftDiff || vehLogicalDiff || moneyDiff || researchDiff;
    if (urgentSoftHealableDiff || vehPosDiff) {
        RequestAndLogInTransitSoftDrift(tick, a, b, urgentSoftHealableDiff,
                                        bldSoftDiff, conSoftDiff, vehLogicalDiff,
                                        vehPosDiff, moneyDiff, researchDiff);
    }

    if (!what[0]) {
        ResetPeerSummaryMismatchStreaks(peer);
        peer.lastMatchedTick.store(tick, std::memory_order_release);
        return;
    }

    const bool hasSoftSyncRelevantHardDiff =
        urgentSoftHealableDiff || vehPosDiff ||
        (a.buildings != b.buildings) || (a.constructions != b.constructions) || (a.vehicles != b.vehicles);
    if (urgentSoftHealableDiff) {
        VehicleSoftSync_RequestImmediateSweep();
    } else if (hasSoftSyncRelevantHardDiff) {
        VehicleSoftSync_RequestImmediate();
    }

    int confirmChecks = kHardDesyncConfirmChecks;
    const int activeStreak = AdvancePeerSummaryMismatchStreak(peer, hardMask, softMask, &confirmChecks);
    if (activeStreak < confirmChecks) {
        if (H && H->log) {
            Logf("republicmp  LOCKSTEP: transient %sdifference after tick %llu (%d/%d) - awaiting soft sync convergence (prod %.2f/%.2f storage %.2f/%.2f cargo %.2f/%.2f rub %.2f/%.2f usd %.2f/%.2f)",
                 what, tick, activeStreak, confirmChecks,
                 a.productionTotal, b.productionTotal, a.storageTotal, b.storageTotal,
                 a.cargoTotal, b.cargoTotal, a.rub, b.rub, a.usd, b.usd);
        }
        if (activeStreak == 1) {
            LogDesyncSummaryLines(a, b);
        }
        return;
    }

    HandleConfirmedPeerDesync(peerIdx, peer, tick, a, b, what, isLiveSessionPeer);
}

static void CompareForPeer(int peerIdx, PeerSlot& peer, const LsHash& theirs)
{
    if (peer.desynced.load(std::memory_order_acquire)) return;
    if (TwoStates_IsActive() && IsGlobalDesynced()) return;
    if (theirs.tick < peer.joinTick.load(std::memory_order_acquire)) return;

    const OwnHash* mine = nullptr;
    for (const OwnHash& h : g_ownHashes) {
        if (h.valid && h.tick == theirs.tick) {
            mine = &h;
            break;
        }
    }
    if (!mine) {
        if (peer.earlyHashCount < LS_HASH_KEEP) {
            peer.earlyHashes[peer.earlyHashCount++] = theirs;
        }
        return;
    }
    const bool isLive = (peer.state.load(std::memory_order_acquire) == PEER_ACTIVE);
    ComparePeerSummaryPair(peerIdx, peer, theirs.tick, mine->s, theirs.s, isLive);
}

void LockstepNet_ResetCompareForTest()
{
    Locks();
    EnterCriticalSection(&g_inLock);
    g_desync[0] = '\0';
    LeaveCriticalSection(&g_inLock);
    g_lastSoftDriftLogTick = 0;
    g_lastSoftDriftLogMask = 0;
    g_lastVehPosOnlyImmediateTick = 0;
    g_lastHostDesyncBreakdownMs = 0ULL;
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        ResetPeerSummaryMismatchStreaks(g_peers[i]);
        g_peers[i].lastMatchedTick.store(0ULL, std::memory_order_release);
        g_peers[i].earlyHashCount = 0;
        g_peers[i].desynced.store(false, std::memory_order_release);
        g_peers[i].desyncText[0] = '\0';
    }
}

void LockstepNet_CompareSummariesForTest(unsigned long long tick, const StateSummary& hostSum, const StateSummary& playerSum)
{
    ComparePeerSummaryPair(0, g_peers[0], tick, hostSum, playerSum, false);
}

void LockstepNet_StateAfter(unsigned long long tick, const StateSummary& s)
{
    if (!LockstepNet_IsConnected()) return;
    if (!g_isHost.load(std::memory_order_acquire)) {
        LsHash h = { tick, s };
        (void)EnqueueToEndpoint(&g_clientConn, LS_HASH, &h, sizeof(h));
        return;
    }
    OwnHash& slot = g_ownHashes[(tick / LOCKSTEP_HASH_TICKS) % LS_HASH_KEEP];
    slot.tick = tick;
    slot.s = s;
    slot.valid = true;

    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        PeerSlot& peer = g_peers[i];
        if (!IsPeerAdmitted(peer)) continue;
        for (int k = 0; k < peer.earlyHashCount; ++k) {
            if (peer.earlyHashes[k].tick != tick) continue;
            const LsHash h = peer.earlyHashes[k];
            peer.earlyHashes[k] = peer.earlyHashes[--peer.earlyHashCount];
            ComparePeerSummaryPair(i, peer, tick, s, h.s, true);
            break;
        }
    }
}

// ---------------------------------------------------------------------------
// Game Thread Poll & Admission
// ---------------------------------------------------------------------------

static PeerSlot* ValidateActiveHostPeerMessage(const LsMessage& m, int* outPeerIdx)
{
    const int slot = (m.fromPlayerId >= 2u && m.fromPlayerId <= static_cast<uint8_t>(LOCKSTEP_MAX_PLAYERS))
        ? static_cast<int>(m.fromPlayerId)
        : 2;
    const int idx = slot - 2;
    if (outPeerIdx) *outPeerIdx = idx;
    PeerSlot& peer = g_peers[idx];
    if (m.connGen != 0u) {
        if (peer.connGen.load(std::memory_order_acquire) != m.connGen || !IsPeerAdmitted(peer)) {
            return nullptr;
        }
    }
    return &peer;
}

static void HandlePolledClientDesync(const BYTE* p, size_t n)
{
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
}

static bool AllowPolledClientBoundMessage(const LsMessage& m, bool isHost)
{
    // Wire frames on g_clientConn carry fromPlayerId == 1 (even in dual-role loopback tests);
    // test frames injected via EnqueueInboxForTest (connGen == 0) respect g_isHost.
    return (m.connGen != 0u) ? (m.fromPlayerId == 1u) : !isHost;
}

static void HandlePolledPeerPauseMessage(const LsMessage& m, const BYTE* p, size_t n)
{
    if (n != sizeof(LsPause) && n != 0u) return;
    if (ValidateActiveHostPeerMessage(m, nullptr) == nullptr) return;
    EnterCriticalSection(&g_inLock);
    if (g_speedControlMode.load(std::memory_order_acquire) >= COOP_SPEED_CLIENT_PAUSE) {
        if (n == sizeof(LsPause)) {
            g_hasPauseTarget = true;
            g_pauseTarget = (p[0] != 0u);
        } else {
            g_pauseToggles++;
        }
    }
    LeaveCriticalSection(&g_inLock);
}

static void HandlePolledPeerSpeedMessage(const LsMessage& m, const BYTE* p, size_t n)
{
    if (n != sizeof(int)) return;
    PeerSlot* peer = ValidateActiveHostPeerMessage(m, nullptr);
    if (!peer) return;
    int req = 0;
    memcpy(&req, p, sizeof(req));
    EnterCriticalSection(&g_inLock);
    const int speedMode = g_speedControlMode.load(std::memory_order_acquire);
    if (req >= 10) {
        if (req <= 11 && (req == 10 || speedMode == COOP_SPEED_FULL_EQUAL)) {
            const int boostVal = (req == 11) ? 1 : 0;
            if (m.connGen != 0u) {
                peer->remoteBoost.store(boostVal, std::memory_order_release);
            } else {
                g_fallbackRemoteBoost = boostVal;
            }
        }
    } else if ((req == 1 || req == 2) && speedMode >= COOP_SPEED_CLIENT_NORMAL) {
        g_speedRequest = req;
    }
    LeaveCriticalSection(&g_inLock);
}

static void HandlePolledHostStateMessage(bool isHost, const BYTE* p, size_t n)
{
    if (n != sizeof(LsState)) return;
    LsState incoming = {};
    memcpy(&incoming, p, sizeof(incoming));
    EnterCriticalSection(&g_inLock);
    g_hostState = incoming;
    g_hostStateKnown = true;
    if (!isHost && incoming.speedControlMode <= static_cast<uint8_t>(COOP_SPEED_FULL_EQUAL)) {
        const int nextMode = static_cast<int>(incoming.speedControlMode);
        if (nextMode != g_speedControlMode.load(std::memory_order_acquire)) {
            ApplySpeedControlModeLocked(nextMode);
            g_clientSpeedPolicyChanged = true;
            g_clientSpeedPolicyValue = nextMode;
        }
    }
    LeaveCriticalSection(&g_inLock);
}

void LockstepNet_Poll()
{
    const bool isHost = g_isHost.load(std::memory_order_acquire);
    if (isHost) {
        g_lastHostPollMs.store(GetTickCount64(), std::memory_order_release);
    }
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
        const bool allowClientBound = AllowPolledClientBoundMessage(m, isHost);
        switch (m.type) {
        case LS_GRANT:
            if (allowClientBound && n == sizeof(LsGrant)) {
                LsGrant g = {};
                memcpy(&g, p, sizeof(g));
                batchGrants.push_back(g);
            }
            break;
        case LS_CMD:
            if (n >= sizeof(LsCommandHead)) {
                int peerIdx = 0;
                PeerSlot* peer = ValidateActiveHostPeerMessage(m, &peerIdx);
                if (peer) {
                    const LsCommandHead* head = reinterpret_cast<const LsCommandHead*>(p);
                    const int fromSlot = (peer->playerSlot >= 2) ? peer->playerSlot : (peerIdx + 2);
                    Commands_SubmitRemote(head->kind, fromSlot,
                                          p + sizeof(LsCommandHead), n - sizeof(LsCommandHead));
                }
            }
            break;
        case LS_CMDS:
            if (allowClientBound && n >= sizeof(LsCommandHead)) {
                const LsCommandHead* head = reinterpret_cast<const LsCommandHead*>(p);
                Commands_Receive(head->kind, head->afterTick,
                                 p + sizeof(LsCommandHead), n - sizeof(LsCommandHead));
            }
            break;
        case LS_ACK:
            if (n == sizeof(unsigned long long)) {
                PeerSlot* peer = ValidateActiveHostPeerMessage(m, nullptr);
                if (peer) {
                    unsigned long long acked = 0ULL;
                    memcpy(&acked, p, sizeof(acked));
                    const unsigned long long maxValidAck = std::max<unsigned long long>(
                        g_lastGranted.load(std::memory_order_acquire),
                        peer->joinTick.load(std::memory_order_acquire));
                    if (acked > maxValidAck + 64ULL) {
                        break;
                    }
                    unsigned long long prev = peer->completedTick.load(std::memory_order_acquire);
                    bool updated = false;
                    while (acked > prev) {
                        if (peer->completedTick.compare_exchange_weak(
                                prev, acked, std::memory_order_acq_rel, std::memory_order_acquire)) {
                            updated = true;
                            break;
                        }
                    }
                    if (updated) {
                        peer->lastAckProgressMs.store(GetTickCount64(), std::memory_order_release);
                    }
                }
            }
            break;
        case LS_HASH:
            if (n == sizeof(LsHash)) {
                int peerIdx = 0;
                PeerSlot* peer = ValidateActiveHostPeerMessage(m, &peerIdx);
                if (peer) {
                    LsHash h = {};
                    memcpy(&h, p, sizeof(h));
                    CompareForPeer(peerIdx, *peer, h);
                }
            }
            break;
        case LS_PAUSE:
            HandlePolledPeerPauseMessage(m, p, n);
            break;
        case LS_SPEED:
            HandlePolledPeerSpeedMessage(m, p, n);
            break;
        case LS_STATE:
            if (allowClientBound) {
                HandlePolledHostStateMessage(isHost, p, n);
            }
            break;
        case LS_ROSTER:
            if (allowClientBound) ParseAndStoreRosterPayload(p, n);
            break;
        case LS_HOTJOIN_BARRIER:
            if (allowClientBound) StoreHotJoinBarrierPayload(p, n);
            break;
        case LS_DESYNC:
            if (allowClientBound) HandlePolledClientDesync(p, n);
            break;
        default:
            break;
        }
    }
    pollScratch.clear();
    if (!batchGrants.empty()) {
        EnterCriticalSection(&g_inLock);
        for (const LsGrant& g : batchGrants) {
            g_grants.push_back(g);
        }
        g_grantBacklog = static_cast<LONG>(g_grants.size());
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

void LockstepNet_EnqueueInboxFromPlayerForTest(unsigned type, int fromPlayerId, const void* data, size_t size)
{
    Locks();
    LsMessage m;
    if (!m.Assign(type, data, size)) return;
    m.connGen = 0u;
    m.fromPlayerId = (fromPlayerId >= 1 && fromPlayerId <= LOCKSTEP_MAX_PLAYERS)
        ? static_cast<uint8_t>(fromPlayerId)
        : 2u;
    EnterCriticalSection(&g_inLock);
    g_inbox.push_back(std::move(m));
    g_inboxNonEmpty.store(true, std::memory_order_release);
    LeaveCriticalSection(&g_inLock);
}

void LockstepNet_EnqueueInboxForTest(unsigned type, const void* data, size_t size)
{
    LockstepNet_EnqueueInboxFromPlayerForTest(type, 2, data, size);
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

static bool ComputeMinAdmittedPeerCompletedTick(unsigned long long* outMinCompleted)
{
    unsigned long long minCompleted = ~0ULL;
    bool anyActive = false;
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        if (!IsPeerAdmitted(g_peers[i])) continue;
        anyActive = true;
        const unsigned long long eff = std::max(
            g_peers[i].completedTick.load(std::memory_order_acquire),
            g_peers[i].joinTick.load(std::memory_order_acquire));
        if (eff < minCompleted) minCompleted = eff;
    }
    if (outMinCompleted) *outMinCompleted = anyActive ? minCompleted : 0ULL;
    return anyActive;
}

bool LockstepNet_MayRun(unsigned long long tick)
{
    unsigned long long minCompleted = 0ULL;
    if (!g_isHost.load(std::memory_order_acquire) ||
        !ComputeMinAdmittedPeerCompletedTick(&minCompleted)) {
        return false;
    }
    const unsigned long long effWindow = static_cast<unsigned long long>(LockstepNet_EffectiveWindow());
    const bool may = (tick <= effWindow) || (minCompleted >= tick - effWindow);
    if (!may) {
        const ULONGLONG now = GetTickCount64();
        if (now - g_lastStallMs > 1000ULL) {
            InterlockedIncrement(&g_stalls);
            g_lastStallMs = now;
        }
    }
    return may;
}

void LockstepNet_Grant(unsigned long long tick, int speed)
{
    g_lastGranted.store(tick, std::memory_order_release);
    LsGrant g = { tick, speed };
    BroadcastToActivePeers(LS_GRANT, &g, sizeof(g));
}

int LockstepNet_TakePauseToggles()
{
    Locks();
    EnterCriticalSection(&g_inLock);
    const int n = g_pauseToggles;
    g_pauseToggles = 0;
    LeaveCriticalSection(&g_inLock);
    return n;
}

bool LockstepNet_TakePauseRequest(bool* outWantPaused)
{
    return TakeLatchedInLockValue(g_hasPauseTarget, g_pauseTarget, outWantPaused);
}

int LockstepNet_TakeSpeedRequest()
{
    Locks();
    EnterCriticalSection(&g_inLock);
    const int s = g_speedRequest;
    g_speedRequest = 0;
    LeaveCriticalSection(&g_inLock);
    return s;
}

int LockstepNet_MaxRemoteBoost()
{
    Locks();
    EnterCriticalSection(&g_inLock);
    if (g_speedControlMode.load(std::memory_order_acquire) != COOP_SPEED_FULL_EQUAL) {
        LeaveCriticalSection(&g_inLock);
        return 0;
    }
    int maxBoost = g_fallbackRemoteBoost;
    for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
        if (!IsPeerAdmitted(g_peers[i])) continue;
        const int b = g_peers[i].remoteBoost.load(std::memory_order_acquire);
        if (b > maxBoost) {
            maxBoost = b;
        }
    }
    LeaveCriticalSection(&g_inLock);
    return maxBoost;
}

void LockstepNet_SendState(bool paused, int speed)
{
    LsState s = {
        paused ? 1 : 0,
        speed,
        static_cast<uint8_t>(LockstepNet_GetSpeedControlMode())
    };
    BroadcastToActivePeers(LS_STATE, &s, sizeof(s));
}

int LockstepNet_GrantBacklog(unsigned long long nextTick)
{
    Locks();
    EnterCriticalSection(&g_inLock);
    while (!g_grants.empty() && g_grants.front().tick < nextTick) g_grants.pop_front();
    g_grantBacklog = static_cast<LONG>(g_grants.size());
    const int count = (g_grants.empty() || g_grants.front().tick != nextTick)
        ? 0
        : static_cast<int>(g_grants.size());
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
    g_grantBacklog = static_cast<LONG>(g_grants.size());
    LeaveCriticalSection(&g_inLock);
    return true;
}

void LockstepNet_Ping()
{
    LsPing p = { GetTickCount64(), 0 };
    (void)SendFromLocalRole(LS_PING, &p, sizeof(p));
}

bool LockstepNet_RoundTrip(unsigned long long* ms)
{
    if (g_isHost.load(std::memory_order_acquire)) {
        ULONGLONG maxRtt = 0ULL;
        bool anyKnown = false;
        for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
            if (!IsPeerAdmitted(g_peers[i])) continue;
            if (g_peers[i].rttKnown.load(std::memory_order_acquire)) {
                anyKnown = true;
                const ULONGLONG r = g_peers[i].rttMs.load(std::memory_order_acquire);
                if (r > maxRtt) maxRtt = r;
            }
        }
        if (ms) *ms = maxRtt;
        return anyKnown;
    }
    if (ms) *ms = g_clientConn.rttMs.load(std::memory_order_acquire);
    return g_clientConn.rttKnown.load(std::memory_order_acquire);
}

LockstepFlow LockstepNet_Flow()
{
    LockstepFlow f = {};
    f.stalls = static_cast<int>(g_stalls);
    const ULONGLONG stallMs = g_lastStallMs;
    const ULONGLONG now = GetTickCount64();
    f.msSinceStall = stallMs ? (now >= stallMs ? (now - stallMs) : 0ULL) : ~0ULL;
    if (g_isHost.load(std::memory_order_acquire)) {
        const unsigned long long granted = g_lastGranted.load(std::memory_order_acquire);
        unsigned long long minCompleted = granted;
        if (ComputeMinAdmittedPeerCompletedTick(&minCompleted)) {
            f.behind = (granted > minCompleted) ? (granted - minCompleted) : 0ULL;
        } else {
            f.behind = 0ULL;
        }
    } else {
        f.behind = static_cast<unsigned long long>(g_grantBacklog);
    }
    return f;
}

unsigned long long LockstepNet_MsSinceReceived()
{
    const ULONGLONG now = GetTickCount64();
    if (g_isHost.load(std::memory_order_acquire)) {
        ULONGLONG maxSilence = 0ULL;
        for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
            if (!IsPeerAdmitted(g_peers[i])) continue;
            const ULONGLONG last = g_peers[i].lastReceivedMs.load(std::memory_order_acquire);
            const ULONGLONG s = (now >= last) ? (now - last) : 0ULL;
            if (s > maxSilence) maxSilence = s;
        }
        return maxSilence;
    }
    const ULONGLONG last = g_clientConn.lastReceivedMs.load(std::memory_order_acquire);
    return (now >= last) ? (now - last) : 0ULL;
}

void LockstepNet_SendResync()
{
    BroadcastToActivePeers(LS_RESYNC, nullptr, 0);
}

void LockstepNet_SendResyncToPeer(int playerSlot)
{
    if (!g_isHost.load(std::memory_order_acquire)) return;
    if (playerSlot < 2 || playerSlot > LOCKSTEP_MAX_PLAYERS) return;
    (void)EnqueueToEndpoint(&g_peers[playerSlot - 2], LS_RESYNC, nullptr, 0, nullptr, 0, true);
}

bool LockstepNet_TakeResync()
{
    return g_resyncReceived.exchange(false, std::memory_order_acq_rel);
}

void LockstepNet_Ack(unsigned long long completed)
{
    (void)EnqueueToEndpoint(&g_clientConn, LS_ACK, &completed, sizeof(completed));
}

void LockstepNet_SendPause(bool wantPaused)
{
    LsPause p = { static_cast<uint8_t>(wantPaused ? 1u : 0u) };
    (void)EnqueueToEndpoint(&g_clientConn, LS_PAUSE, &p, sizeof(p));
}

void LockstepNet_SendPauseToggle()
{
    (void)EnqueueToEndpoint(&g_clientConn, LS_PAUSE, nullptr, 0);
}

void LockstepNet_SendSpeed(int speed)
{
    (void)EnqueueToEndpoint(&g_clientConn, LS_SPEED, &speed, sizeof(speed));
}

bool LockstepNet_HostState(bool* paused, int* speed)
{
    Locks();
    EnterCriticalSection(&g_inLock);
    if (!g_hostStateKnown) {
        LeaveCriticalSection(&g_inLock);
        return false;
    }
    if (paused) *paused = (g_hostState.paused != 0);
    if (speed) *speed = g_hostState.speed;
    LeaveCriticalSection(&g_inLock);
    return true;
}

void LockstepNet_SendCommand(int kind, unsigned long long afterTick, const void* data, size_t size)
{
    LsCommandHead h = { afterTick, kind };
    const unsigned msgType = g_isHost.load(std::memory_order_acquire) ? LS_CMDS : LS_CMD;
    (void)SendFromLocalRole(msgType, &h, sizeof(h), data, size);
}

void LockstepNet_SendCursor(float x, float y, float z,
                            const float camPos[3], const float camLookAt[3],
                            bool isPing)
{
    if (!LockstepNet_IsConnected()) return;
    LsCursorV2 pkt = {};
    pkt.base.x = x;
    pkt.base.y = y;
    pkt.base.z = z;
    if (camLookAt) {
        pkt.base.camX = camLookAt[0];
        pkt.base.camZ = camLookAt[2];
        pkt.base.camLookAt[0] = camLookAt[0];
        pkt.base.camLookAt[1] = camLookAt[1];
        pkt.base.camLookAt[2] = camLookAt[2];
    }
    if (camPos) {
        pkt.base.camPos[0] = camPos[0];
        pkt.base.camPos[1] = camPos[1];
        pkt.base.camPos[2] = camPos[2];
    }
    pkt.base.isPing = static_cast<unsigned char>(isPing ? 1u : 0u);
    const int localSlot = LockstepNet_LocalPlayerId();
    pkt.playerSlot = static_cast<uint8_t>((localSlot >= 1 && localSlot <= LOCKSTEP_MAX_PLAYERS) ? localSlot : 1);
    (void)SendFromLocalRole(LS_CURSOR, &pkt, sizeof(pkt));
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
    if (!LockstepNet_IsConnected()) return out;
    Locks();
    EnterCriticalSection(&g_inLock);
    if (g_isHost.load(std::memory_order_acquire)) {
        for (int i = 0; i < LOCKSTEP_MAX_PEERS; ++i) {
            if (IsPeerAdmitted(g_peers[i]) && g_peers[i].cursor.valid) {
                out = g_peers[i].cursor;
                break;
            }
        }
    } else {
        if (g_clientPeerCursors[1].valid) {
            out = g_clientPeerCursors[1];
        } else {
            for (int slot = 2; slot <= LOCKSTEP_MAX_PLAYERS; ++slot) {
                if (slot != g_localPlayerId.load(std::memory_order_acquire) &&
                    g_clientPeerCursors[slot].valid) {
                    out = g_clientPeerCursors[slot];
                    break;
                }
            }
        }
    }
    LeaveCriticalSection(&g_inLock);
    return out;
}

void LockstepNet_GetPeerCursors(PartnerCursorInfo* outCursors, int maxCursors, int* outCount)
{
    if (outCount) *outCount = 0;
    if (!outCursors || maxCursors <= 0 || !LockstepNet_IsConnected()) return;
    Locks();
    int written = 0;
    EnterCriticalSection(&g_inLock);
    if (g_isHost.load(std::memory_order_acquire)) {
        for (int i = 0; i < LOCKSTEP_MAX_PEERS && written < maxCursors; ++i) {
            if (!IsPeerAdmitted(g_peers[i]) || !g_peers[i].cursor.valid) continue;
            PartnerCursorInfo info = g_peers[i].cursor;
            info.playerSlot = static_cast<uint8_t>(g_peers[i].playerSlot);
            info.colorIdx = g_peers[i].colorIdx;
            info.muted = (info.playerSlot <= LOCKSTEP_MAX_PLAYERS) ? g_peerMuted[info.playerSlot] : false;
            strncpy_s(info.playerName, sizeof(info.playerName), g_peers[i].peerName, _TRUNCATE);
            outCursors[written++] = info;
        }
    } else {
        const int selfSlot = g_localPlayerId.load(std::memory_order_acquire);
        for (int slot = 1; slot <= LOCKSTEP_MAX_PLAYERS && written < maxCursors; ++slot) {
            if (slot == selfSlot || !g_clientPeerCursors[slot].valid) continue;
            PartnerCursorInfo info = g_clientPeerCursors[slot];
            info.playerSlot = static_cast<uint8_t>(slot);
            info.muted = g_peerMuted[slot];
            outCursors[written++] = info;
        }
    }
    LeaveCriticalSection(&g_inLock);
    if (outCount) *outCount = written;
}

void LockstepNet_SetPeerMuted(int playerSlot, bool muted)
{
    if (playerSlot < 1 || playerSlot > LOCKSTEP_MAX_PLAYERS) return;
    Locks();
    EnterCriticalSection(&g_inLock);
    g_peerMuted[playerSlot] = muted;
    g_clientPeerCursors[playerSlot].muted = muted;
    if (playerSlot >= 2) {
        g_peers[playerSlot - 2].cursor.muted = muted;
    }
    LeaveCriticalSection(&g_inLock);
}
