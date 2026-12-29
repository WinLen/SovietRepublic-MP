// SPDX-License-Identifier: GPL-3.0-only
// See steam_p2p.h.
#include "steam_p2p.h"
#include "steam_gns_abi.h"
#include "network.h"
#include "../core/safe_mem.h"
#include "../session/save_sync.h"
#include "../lockstep/lockstep_net.h"
#include <mmsystem.h>
#include <atomic>
#include <deque>
#include <vector>
#include <algorithm>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

static std::atomic<DWORD> g_mainThreadId{ 0 };

static bool IsSteamMainThread()
{
    const DWORD mainTid = g_mainThreadId.load(std::memory_order_acquire);
    return (mainTid == 0u) || (GetCurrentThreadId() == mainTid);
}

static void LatchSteamMainThreadIfUnset()
{
    DWORD expected = 0u;
    (void)g_mainThreadId.compare_exchange_strong(
        expected, GetCurrentThreadId(), std::memory_order_acq_rel);
}

void SteamP2P_Bind(const TsmHost* host)
{
    TsmBind(host);
    g_mainThreadId.store(GetCurrentThreadId(), std::memory_order_release);
}

// ---------------------------------------------------------------------------
// Dynamic bindings to steam_api64.dll (Steamworks SDK v1.44-v1.46 ABI)
// ---------------------------------------------------------------------------

typedef int32_t HSteamUser;
typedef bool (*Fn_SteamAPI_IsSteamRunning)();
typedef void (*Fn_SteamAPI_RunCallbacks)();
typedef HSteamUser (*Fn_SteamAPI_GetHSteamUser)();
typedef void* (*Fn_SteamInternal_FindOrCreateUserInterface)(HSteamUser hSteamUser, const char* pszVersion);
typedef void (*Fn_SteamAPI_RegisterCallback)(void* pCallback, int iCallback);
typedef void (*Fn_SteamAPI_UnregisterCallback)(void* pCallback);

// ISteamUser
typedef uint64_t (*Fn_ISteamUser_GetSteamID)(void* self);
typedef bool (*Fn_ISteamUser_BLoggedOn)(void* self);

// ISteamFriends
#pragma pack(push, 8)
struct SteamFriendGameInfo_t {
    uint64_t m_gameID;
    uint32_t m_unGameIP;
    uint16_t m_usGamePort;
    uint16_t m_usQueryPort;
    uint64_t m_steamIDLobby;
};
#pragma pack(pop)

typedef const char* (*Fn_ISteamFriends_GetPersonaName)(void* self);
typedef int (*Fn_ISteamFriends_GetFriendCount)(void* self, int iFriendFlags);
typedef uint64_t (*Fn_ISteamFriends_GetFriendByIndex)(void* self, int iFriend, int iFriendFlags);
typedef const char* (*Fn_ISteamFriends_GetFriendPersonaName)(void* self, uint64_t steamIDFriend);
typedef int (*Fn_ISteamFriends_GetFriendPersonaState)(void* self, uint64_t steamIDFriend);
typedef bool (*Fn_ISteamFriends_GetFriendGamePlayed)(void* self, uint64_t steamIDFriend, SteamFriendGameInfo_t* pFriendGameInfo);
typedef bool (*Fn_ISteamFriends_SetRichPresence)(void* self, const char* pchKey, const char* pchValue);
typedef void (*Fn_ISteamFriends_ClearRichPresence)(void* self);
typedef const char* (*Fn_ISteamFriends_GetFriendRichPresence)(void* self, uint64_t steamIDFriend, const char* pchKey);
typedef bool (*Fn_ISteamFriends_RequestFriendRichPresence)(void* self, uint64_t steamIDFriend);
typedef bool (*Fn_ISteamFriends_InviteUserToGame)(void* self, uint64_t steamIDFriend, const char* pchConnectString);

// ISteamNetworking
enum EP2PSend {
    k_EP2PSendUnreliable = 0,
    k_EP2PSendUnreliableNoDelay = 1,
    k_EP2PSendReliable = 2,
    k_EP2PSendReliableWithBuffering = 3,
};

#pragma pack(push, 8)
struct P2PSessionState_t {
    uint8_t m_bConnectionActive;
    uint8_t m_bConnecting;
    uint8_t m_eP2PSessionError;
    uint8_t m_bUsingRelay;
    int32_t m_nBytesQueuedForSend;
    int32_t m_nPacketsQueuedForSend;
    uint32_t m_nRemoteIP;
    uint16_t m_nRemotePort;
};
#pragma pack(pop)

typedef bool (*Fn_ISteamNetworking_SendP2PPacket)(void* self, uint64_t steamIDRemote, const void* pubData, uint32_t cubData, int eP2PSendType, int nChannel);
typedef bool (*Fn_ISteamNetworking_IsP2PPacketAvailable)(void* self, uint32_t* pcubMsgSize, int nChannel);
typedef bool (*Fn_ISteamNetworking_ReadP2PPacket)(void* self, void* pubDest, uint32_t cubDest, uint32_t* pcubMsgSize, uint64_t* psteamIDRemote, int nChannel);
typedef bool (*Fn_ISteamNetworking_AcceptP2PSessionWithUser)(void* self, uint64_t steamIDRemote);
typedef bool (*Fn_ISteamNetworking_CloseP2PSessionWithUser)(void* self, uint64_t steamIDRemote);
typedef bool (*Fn_ISteamNetworking_CloseP2PChannelWithUser)(void* self, uint64_t steamIDRemote, int nChannel);
typedef bool (*Fn_ISteamNetworking_GetP2PSessionState)(void* self, uint64_t steamIDRemote, P2PSessionState_t* pConnectionState);
typedef bool (*Fn_ISteamNetworking_AllowP2PPacketRelay)(void* self, bool bAllow);

static HMODULE s_hSteamDll = nullptr;
static bool s_initAttempted = false;
static bool s_available = false;
static bool s_loggedNotLoggedOn = false;
static bool s_loggedWaitingForSteam = false;
static bool s_loggedMissingSteamClient = false;
static volatile bool s_shuttingDown = false;
static std::atomic<bool> s_steamApiShutDown{ false };

struct SteamApiTestMock {
    bool active = false;
    HMODULE hSteamApi = nullptr;
    HMODULE hSteamClient = nullptr;
    HSteamUser hUser = 1;
    bool steamRunning = true;
    bool loggedOn = true;
    uint64_t steamId = 76561198012345678ULL;
    const char* personaName = "MockComrade";
    uint32_t registerCount = 0;
    uint32_t unregisterCount = 0;
    uint32_t clearRpCount = 0;
    uint32_t setRpCount = 0;
    uint32_t runCallbacksCount = 0;
};
static SteamApiTestMock s_apiMock = {};

static HMODULE QuerySteamApiModule()
{
    return s_apiMock.active ? s_apiMock.hSteamApi : GetModuleHandleA("steam_api64.dll");
}

static HMODULE QuerySteamClientModule()
{
    return s_apiMock.active ? s_apiMock.hSteamClient : GetModuleHandleW(L"steamclient64.dll");
}

static bool IsSteamBackendModulesPresent(HMODULE hSteamApi, HMODULE hSteamClient)
{
    return hSteamApi != nullptr && hSteamClient != nullptr;
}

static bool QueryLiveSteamBackendModules(HMODULE* outSteamApi, HMODULE* outSteamClient)
{
    const HMODULE hApi = QuerySteamApiModule();
    const HMODULE hClient = QuerySteamClientModule();
    if (outSteamApi) *outSteamApi = hApi;
    if (outSteamClient) *outSteamClient = hClient;
    return IsSteamBackendModulesPresent(hApi, hClient);
}

void SteamP2P_UnregisterCallbacks();
static void SteamP2P_Shutdown();

struct SteamExitGuard {
    ~SteamExitGuard() {
        SteamP2P_Shutdown();
    }
};
static SteamExitGuard s_steamExitGuard;

static bool IsDualTestbedEnvActive()
{
    return SaveSync_IsDualTestbed();
}

static Fn_SteamAPI_IsSteamRunning pSteamAPI_IsSteamRunning = nullptr;
static Fn_SteamAPI_RunCallbacks pSteamAPI_RunCallbacks = nullptr;
static Fn_SteamAPI_GetHSteamUser pSteamAPI_GetHSteamUser = nullptr;
static Fn_SteamInternal_FindOrCreateUserInterface pSteamInternal_FindOrCreateUserInterface = nullptr;
static Fn_SteamAPI_RegisterCallback pSteamAPI_RegisterCallback = nullptr;
static Fn_SteamAPI_UnregisterCallback pSteamAPI_UnregisterCallback = nullptr;

static Fn_ISteamUser_GetSteamID pISteamUser_GetSteamID = nullptr;
static Fn_ISteamUser_BLoggedOn pISteamUser_BLoggedOn = nullptr;

static Fn_ISteamFriends_GetPersonaName pISteamFriends_GetPersonaName = nullptr;
static Fn_ISteamFriends_GetFriendCount pISteamFriends_GetFriendCount = nullptr;
static Fn_ISteamFriends_GetFriendByIndex pISteamFriends_GetFriendByIndex = nullptr;
static Fn_ISteamFriends_GetFriendPersonaName pISteamFriends_GetFriendPersonaName = nullptr;
static Fn_ISteamFriends_GetFriendPersonaState pISteamFriends_GetFriendPersonaState = nullptr;
static Fn_ISteamFriends_GetFriendGamePlayed pISteamFriends_GetFriendGamePlayed = nullptr;
static Fn_ISteamFriends_SetRichPresence pISteamFriends_SetRichPresence = nullptr;
static Fn_ISteamFriends_ClearRichPresence pISteamFriends_ClearRichPresence = nullptr;
static Fn_ISteamFriends_GetFriendRichPresence pISteamFriends_GetFriendRichPresence = nullptr;
static Fn_ISteamFriends_RequestFriendRichPresence pISteamFriends_RequestFriendRichPresence = nullptr;
static Fn_ISteamFriends_InviteUserToGame pISteamFriends_InviteUserToGame = nullptr;

static Fn_ISteamNetworking_SendP2PPacket pISteamNetworking_SendP2PPacket = nullptr;
static Fn_ISteamNetworking_IsP2PPacketAvailable pISteamNetworking_IsP2PPacketAvailable = nullptr;
static Fn_ISteamNetworking_ReadP2PPacket pISteamNetworking_ReadP2PPacket = nullptr;
static Fn_ISteamNetworking_AcceptP2PSessionWithUser pISteamNetworking_AcceptP2PSessionWithUser = nullptr;
static Fn_ISteamNetworking_CloseP2PSessionWithUser pISteamNetworking_CloseP2PSessionWithUser = nullptr;
static Fn_ISteamNetworking_CloseP2PChannelWithUser pISteamNetworking_CloseP2PChannelWithUser = nullptr;
static Fn_ISteamNetworking_GetP2PSessionState pISteamNetworking_GetP2PSessionState = nullptr;
static Fn_ISteamNetworking_AllowP2PPacketRelay pISteamNetworking_AllowP2PPacketRelay = nullptr;

static void* s_pSteamUser = nullptr;
static void* s_pSteamFriends = nullptr;
static void* s_pSteamNetworking = nullptr;
static bool s_callbacksRegistered = false;
static HMODULE s_pendingUnregisterDll = nullptr;
static Fn_SteamAPI_UnregisterCallback s_pendingUnregisterFn = nullptr;

static void* s_pSteamNetSockets = nullptr;
static void* s_pSteamNetUtils = nullptr;
static bool s_gnsAvailable = false;
static bool s_gnsMockMode = false;
static bool s_gnsCallbackInstalled = false;

// ---------------------------------------------------------------------------
// Steam Callbacks (P2PSessionRequest_t = 1202, P2PSessionConnectFail_t = 1203,
// GameRichPresenceJoinRequested_t = 337)
// ---------------------------------------------------------------------------

#pragma pack(push, 8)
struct P2PSessionRequest_t {
    uint64_t m_steamIDRemote;
};
struct P2PSessionConnectFail_t {
    uint64_t m_steamIDRemote;
    uint8_t m_eP2PSessionError;
};
struct GameRichPresenceJoinRequested_t {
    uint64_t m_steamIDFriend;
    char m_rgchConnect[256];
};
#pragma pack(pop)

struct RawSteamCallback {
    void* vtable;
    uint8_t flags;
    uint8_t pad[3];
    int callbackId;
    int paramSize;
    void (*handler)(void* pvParam);
};

static void CallbackThunk_Run(RawSteamCallback* self, void* pvParam)
{
    if (self && self->handler && pvParam) self->handler(pvParam);
}

static int CallbackThunk_GetSize(RawSteamCallback* self)
{
    return self ? self->paramSize : 0;
}

static void* s_callbackVtable[3] = {
    (void*)&CallbackThunk_Run,
    (void*)&CallbackThunk_Run,
    (void*)&CallbackThunk_GetSize,
};

static void OnP2PSessionRequest(void* pvParam);
static void OnP2PSessionConnectFail(void* pvParam);
static void OnRichPresenceJoinRequested(void* pvParam);

// Initialized statically once; never overwritten in place so Steam's CCallbackBase::m_nCallbackFlags
// (+0x08) and internal callback registration map are never corrupted.
static RawSteamCallback s_cbP2PRequest = {
    s_callbackVtable, 0, { 0, 0, 0 }, 1202, static_cast<int>(sizeof(P2PSessionRequest_t)), &OnP2PSessionRequest
};
static RawSteamCallback s_cbP2PFail = {
    s_callbackVtable, 0, { 0, 0, 0 }, 1203, static_cast<int>(sizeof(P2PSessionConnectFail_t)), &OnP2PSessionConnectFail
};
static RawSteamCallback s_cbRichPresenceJoin = {
    s_callbackVtable, 0, { 0, 0, 0 }, 337, static_cast<int>(sizeof(GameRichPresenceJoinRequested_t)), &OnRichPresenceJoinRequested
};

static INIT_ONCE s_lockOnce = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION s_lock;
static char s_pendingJoinTarget[64] = "";
static int s_highResTimerActive = 0;

static bool ScanActiveSlotsLocked(bool* outLegacy = nullptr, bool* outNonBulkGns = nullptr);
static void ClearAllSlotBulkModesLocked();
static void WakeAllSlotsLocked();
static void ShutdownGnsLocked(bool clearRemoteCallback);
static void InitGnsLocked(HSteamUser hUser);
static void OnGnsConnectionStatusChanged(steam_gns::SteamNetConnectionStatusChangedCallback_t* pInfo);
static bool IsGnsInterfaceLiveLocked(const void* iface);
static bool IsSteamCallbackBackendLiveLocked();

bool SteamP2P_IsInterfaceVtableMapped(const void* iface)
{
    if (!iface) return false;
    const void* vtbl = nullptr;
    if (!SafeReadPod(iface, &vtbl) || !vtbl) {
        return false;
    }
    HMODULE hVtblMod = nullptr;
    return GetModuleHandleExW(
               GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
               reinterpret_cast<LPCWSTR>(vtbl),
               &hVtblMod) != FALSE &&
           hVtblMod != nullptr;
}

static bool IsSteamCallbackBackendLiveLocked()
{
    if (s_shuttingDown || s_steamApiShutDown.load(std::memory_order_acquire)) {
        return false;
    }
    HMODULE hSteam = nullptr;
    if (!QueryLiveSteamBackendModules(&hSteam, nullptr) || s_hSteamDll == nullptr || hSteam != s_hSteamDll) {
        return false;
    }
    if (!pSteamAPI_GetHSteamUser || pSteamAPI_GetHSteamUser() == 0) {
        return false;
    }
    return pSteamAPI_UnregisterCallback != nullptr;
}

static bool UnregisterBoundCallbacksOnMainThreadLocked(HMODULE boundDll, Fn_SteamAPI_UnregisterCallback unregFn)
{
    if (!IsSteamMainThread()) return false;
    if (s_shuttingDown || !boundDll || !unregFn) {
        return false;
    }
    if (QuerySteamApiModule() != boundDll) {
        s_cbP2PRequest.flags = 0;
        s_cbP2PFail.flags = 0;
        s_cbRichPresenceJoin.flags = 0;
        return false;
    }
    unregFn(&s_cbP2PRequest);
    unregFn(&s_cbP2PFail);
    unregFn(&s_cbRichPresenceJoin);
    return true;
}

static bool UnregisterCallbacksNowOnMainThreadLocked()
{
    if (!s_callbacksRegistered) {
        s_pendingUnregisterDll = nullptr;
        s_pendingUnregisterFn = nullptr;
        return false;
    }
    if (!IsSteamMainThread()) {
        return false;
    }
    const HMODULE boundDll = (s_pendingUnregisterDll != nullptr) ? s_pendingUnregisterDll : s_hSteamDll;
    const Fn_SteamAPI_UnregisterCallback unregFn =
        (s_pendingUnregisterFn != nullptr) ? s_pendingUnregisterFn : pSteamAPI_UnregisterCallback;
    s_pendingUnregisterDll = nullptr;
    s_pendingUnregisterFn = nullptr;
    const bool didUnregister = UnregisterBoundCallbacksOnMainThreadLocked(boundDll, unregFn);
    s_callbacksRegistered = false;
    return didUnregister;
}

static bool DrainPendingCallbackUnregisterLocked()
{
    if (s_pendingUnregisterDll == nullptr || !IsSteamMainThread()) {
        return false;
    }
    return UnregisterCallbacksNowOnMainThreadLocked();
}

static void ReleaseHighResTimerLocked()
{
    if (s_highResTimerActive > 0) {
        timeEndPeriod(1);
        s_highResTimerActive = 0;
    }
}

static void SyncHighResTimerLocked()
{
    const bool active = !s_shuttingDown && ScanActiveSlotsLocked();
    if (active && s_highResTimerActive == 0) {
        if (timeBeginPeriod(1) == TIMERR_NOERROR) {
            s_highResTimerActive = 1;
        }
    } else if (!active && s_highResTimerActive > 0) {
        ReleaseHighResTimerLocked();
    }
}

static void ResetSteamBindingsLocked()
{
    const bool steamBackendLive = IsSteamCallbackBackendLiveLocked();
    if (!s_gnsMockMode) {
        ShutdownGnsLocked(steamBackendLive);
    }

    if (s_callbacksRegistered) {
        if (IsSteamMainThread()) {
            (void)UnregisterCallbacksNowOnMainThreadLocked();
        } else if (s_pendingUnregisterDll == nullptr &&
                   s_hSteamDll != nullptr &&
                   pSteamAPI_UnregisterCallback != nullptr) {
            s_pendingUnregisterDll = s_hSteamDll;
            s_pendingUnregisterFn = pSteamAPI_UnregisterCallback;
        }
    }

    s_hSteamDll = nullptr;
    s_available = false;
    s_loggedNotLoggedOn = false;
    s_loggedWaitingForSteam = false;
    s_pSteamUser = nullptr;
    s_pSteamFriends = nullptr;
    s_pSteamNetworking = nullptr;

    pSteamAPI_IsSteamRunning = nullptr;
    pSteamAPI_RunCallbacks = nullptr;
    pSteamAPI_GetHSteamUser = nullptr;
    pSteamInternal_FindOrCreateUserInterface = nullptr;
    pSteamAPI_RegisterCallback = nullptr;
    pSteamAPI_UnregisterCallback = nullptr;

    pISteamUser_GetSteamID = nullptr;
    pISteamUser_BLoggedOn = nullptr;

    pISteamFriends_GetPersonaName = nullptr;
    pISteamFriends_GetFriendCount = nullptr;
    pISteamFriends_GetFriendByIndex = nullptr;
    pISteamFriends_GetFriendPersonaName = nullptr;
    pISteamFriends_GetFriendPersonaState = nullptr;
    pISteamFriends_GetFriendGamePlayed = nullptr;
    pISteamFriends_SetRichPresence = nullptr;
    pISteamFriends_ClearRichPresence = nullptr;
    pISteamFriends_GetFriendRichPresence = nullptr;
    pISteamFriends_RequestFriendRichPresence = nullptr;
    pISteamFriends_InviteUserToGame = nullptr;

    pISteamNetworking_SendP2PPacket = nullptr;
    pISteamNetworking_IsP2PPacketAvailable = nullptr;
    pISteamNetworking_ReadP2PPacket = nullptr;
    pISteamNetworking_AcceptP2PSessionWithUser = nullptr;
    pISteamNetworking_CloseP2PSessionWithUser = nullptr;
    pISteamNetworking_CloseP2PChannelWithUser = nullptr;
    pISteamNetworking_GetP2PSessionState = nullptr;
    pISteamNetworking_AllowP2PPacketRelay = nullptr;

    WakeAllSlotsLocked();
}

struct SteamSocketSlot;
static bool VerifyActiveSteamModuleLocked();
static bool IsSteamP2PReadyLocked();
static void RecordLegacySessionConnectFailLocked(uint64_t remoteId, bool* outHasActiveLegacySlot);
static bool HasOtherActiveLegacySlotLocked(uint64_t remoteId, const SteamSocketSlot* excludeSlot);

static void EnsureLock()
{
    InitOnceExecuteOnce(&s_lockOnce, [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
        InitializeCriticalSection(&s_lock);
        return TRUE;
    }, nullptr, nullptr);
}

static void OnP2PSessionRequest(void* pvParam)
{
    P2PSessionRequest_t* req = (P2PSessionRequest_t*)pvParam;
    if (!req) return;
    EnsureLock();
    EnterCriticalSection(&s_lock);
    bool accepted = false;
    uint64_t remoteId = req->m_steamIDRemote;
    if (VerifyActiveSteamModuleLocked() && IsSteamP2PReadyLocked()) {
        pISteamNetworking_AcceptP2PSessionWithUser(s_pSteamNetworking, remoteId);
        accepted = true;
    }
    LeaveCriticalSection(&s_lock);
    if (accepted) {
        Logf("republicmp  STEAM_P2P: accepted incoming P2P session request from SteamID %llu",
             (unsigned long long)remoteId);
    }
}

static void HandleLegacyConnectFail(uint64_t remoteId, unsigned errCode, bool closeSteamSession,
                                    bool* outHasActiveSlot, bool* outClosedSession,
                                    unsigned long* outCooldownMs)
{
    bool hasActiveLegacySlot = false;
    bool closedSession = false;
    EnsureLock();
    EnterCriticalSection(&s_lock);
    RecordLegacySessionConnectFailLocked(remoteId, &hasActiveLegacySlot);
    if (!hasActiveLegacySlot && closeSteamSession &&
        VerifyActiveSteamModuleLocked() && IsSteamP2PReadyLocked() &&
        pISteamNetworking_CloseP2PSessionWithUser != nullptr) {
        pISteamNetworking_CloseP2PSessionWithUser(s_pSteamNetworking, remoteId);
        closedSession = true;
    }
    LeaveCriticalSection(&s_lock);
    const unsigned long cooldownMs = hasActiveLegacySlot ? 0UL : 60000UL;
    if (outHasActiveSlot) *outHasActiveSlot = hasActiveLegacySlot;
    if (outClosedSession) *outClosedSession = closedSession;
    if (outCooldownMs) *outCooldownMs = cooldownMs;
    Logf("republicmp  [STEAM_P2P] connect_fail steamId=%llu err=%u activeSlot=%d cooldownMs=%lu closedSession=%d",
         (unsigned long long)remoteId, errCode, hasActiveLegacySlot ? 1 : 0,
         cooldownMs, closedSession ? 1 : 0);
}

static void OnP2PSessionConnectFail(void* pvParam)
{
    P2PSessionConnectFail_t* fail = (P2PSessionConnectFail_t*)pvParam;
    if (!fail) return;
    HandleLegacyConnectFail(fail->m_steamIDRemote, static_cast<unsigned>(fail->m_eP2PSessionError),
                            true, nullptr, nullptr, nullptr);
}

static void OnRichPresenceJoinRequested(void* pvParam)
{
    GameRichPresenceJoinRequested_t* join = (GameRichPresenceJoinRequested_t*)pvParam;
    if (!join) return;
    uint64_t targetId = join->m_steamIDFriend;
    const char* p = strstr(join->m_rgchConnect, "+connect_steam ");
    if (p) {
        uint64_t parsed = _strtoui64(p + 15, nullptr, 10);
        if (parsed >= 76561197960265728ULL) targetId = parsed;
    }
    if (targetId >= 76561197960265728ULL) {
        char logTarget[64] = {};
        EnsureLock();
        EnterCriticalSection(&s_lock);
        _snprintf_s(s_pendingJoinTarget, sizeof(s_pendingJoinTarget), _TRUNCATE,
                    "steam:%llu", (unsigned long long)targetId);
        strncpy_s(logTarget, sizeof(logTarget), s_pendingJoinTarget, _TRUNCATE);
        LeaveCriticalSection(&s_lock);
        Logf("republicmp  STEAM_P2P: Join Game requested via Steam Friends -> %s", logTarget);
    }
}

void SteamP2P_UnregisterCallbacks()
{
    EnsureLock();
    EnterCriticalSection(&s_lock);
    bool unregistered = false;
    const bool steamBackendLive = IsSteamCallbackBackendLiveLocked();
    if (s_gnsAvailable) {
        ShutdownGnsLocked(s_gnsMockMode || steamBackendLive);
    }
    if (s_callbacksRegistered) {
        if (IsSteamMainThread()) {
            unregistered = UnregisterCallbacksNowOnMainThreadLocked();
        } else {
            ResetSteamBindingsLocked();
        }
    }
    ReleaseHighResTimerLocked();
    WakeAllSlotsLocked();
    LeaveCriticalSection(&s_lock);
    if (unregistered) {
        Logf("republicmp  STEAM_P2P: unmounted callbacks 1202, 1203, 337");
    }
}

void SteamP2P_OnBeforeSteamApiShutdown(void)
{
    LatchSteamMainThreadIfUnset();
    EnsureLock();
    EnterCriticalSection(&s_lock);
    if (s_steamApiShutDown.load(std::memory_order_acquire)) {
        LeaveCriticalSection(&s_lock);
        return;
    }
    bool unregistered = false;
    const bool steamBackendLive = IsSteamCallbackBackendLiveLocked();
    if (s_gnsAvailable) {
        ShutdownGnsLocked(s_gnsMockMode || steamBackendLive);
    }
    if (s_callbacksRegistered && IsSteamMainThread()) {
        unregistered = UnregisterCallbacksNowOnMainThreadLocked();
    }
    s_steamApiShutDown.store(true, std::memory_order_release);
    if (!s_gnsMockMode) {
        ResetSteamBindingsLocked();
    }
    ClearAllSlotBulkModesLocked();
    ReleaseHighResTimerLocked();
    WakeAllSlotsLocked();
    LeaveCriticalSection(&s_lock);
    if (unregistered) {
        Logf("republicmp  STEAM_P2P: pre-SteamAPI_Shutdown unmounted callbacks 1202, 1203, 337");
    }
}

bool SteamP2P_IsSteamApiShutDown(void)
{
    return s_steamApiShutDown.load(std::memory_order_acquire);
}

static void SteamP2P_Shutdown()
{
    s_shuttingDown = true;
    s_available = false;
    EnsureLock();
    EnterCriticalSection(&s_lock);
    ShutdownGnsLocked(false);
    ClearAllSlotBulkModesLocked();
    ReleaseHighResTimerLocked();
    WakeAllSlotsLocked();
    LeaveCriticalSection(&s_lock);
}

static void EnsureCallbacksRegistered()
{
    if (!IsSteamMainThread()) return;
    if (!s_callbacksRegistered && pSteamAPI_RegisterCallback) {
        pSteamAPI_RegisterCallback(&s_cbP2PRequest, 1202);
        pSteamAPI_RegisterCallback(&s_cbP2PFail, 1203);
        pSteamAPI_RegisterCallback(&s_cbRichPresenceJoin, 337);
        s_callbacksRegistered = true;
        Logf("republicmp  STEAM_P2P: mounted callbacks 1202, 1203, 337");
    }
}

namespace {

static constexpr uint8_t kSteamCallbackFlagRegistered = 0x01u;
static int s_mockUserObj = 101;
static int s_mockFriendsObj = 102;
static int s_mockNetworkingObj = 103;

bool MockSteamAPI_IsSteamRunning() { return s_apiMock.steamRunning; }
void MockSteamAPI_RunCallbacks() { ++s_apiMock.runCallbacksCount; }
HSteamUser MockSteamAPI_GetHSteamUser() { return s_apiMock.hUser; }

void* MockSteamInternal_FindOrCreateUserInterface(HSteamUser hUser, const char* pszVersion)
{
    if (!pszVersion || hUser == 0) return nullptr;
    if (strncmp(pszVersion, "SteamUser", 9) == 0) return &s_mockUserObj;
    if (strncmp(pszVersion, "SteamFriends", 12) == 0) return &s_mockFriendsObj;
    if (strncmp(pszVersion, "SteamNetworking0", 16) == 0) return &s_mockNetworkingObj;
    return nullptr;
}

void MockSteamAPI_RegisterCallback(void* pCallback, int)
{
    ++s_apiMock.registerCount;
    RawSteamCallback* cb = static_cast<RawSteamCallback*>(pCallback);
    if (cb) cb->flags |= kSteamCallbackFlagRegistered;
}

void MockSteamAPI_UnregisterCallback(void* pCallback)
{
    ++s_apiMock.unregisterCount;
    RawSteamCallback* cb = static_cast<RawSteamCallback*>(pCallback);
    if (cb) cb->flags = static_cast<uint8_t>(cb->flags & ~kSteamCallbackFlagRegistered);
}

uint64_t MockISteamUser_GetSteamID(void*) { return s_apiMock.steamId; }
bool MockISteamUser_BLoggedOn(void*) { return s_apiMock.loggedOn; }
const char* MockISteamFriends_GetPersonaName(void*) { return s_apiMock.personaName; }
int MockISteamFriends_GetFriendCount(void*, int) { return 0; }
uint64_t MockISteamFriends_GetFriendByIndex(void*, int, int) { return 0; }
const char* MockISteamFriends_GetFriendPersonaName(void*, uint64_t) { return "Friend"; }
int MockISteamFriends_GetFriendPersonaState(void*, uint64_t) { return 1; }
bool MockISteamFriends_GetFriendGamePlayed(void*, uint64_t, SteamFriendGameInfo_t*) { return false; }
bool MockISteamFriends_SetRichPresence(void*, const char*, const char*)
{
    ++s_apiMock.setRpCount;
    return true;
}
void MockISteamFriends_ClearRichPresence(void*) { ++s_apiMock.clearRpCount; }
const char* MockISteamFriends_GetFriendRichPresence(void*, uint64_t, const char*) { return ""; }
bool MockISteamFriends_RequestFriendRichPresence(void*, uint64_t) { return true; }
bool MockISteamFriends_InviteUserToGame(void*, uint64_t, const char*) { return true; }

bool MockISteamNetworking_SendP2PPacket(void*, uint64_t, const void*, uint32_t, int, int) { return true; }
bool MockISteamNetworking_IsP2PPacketAvailable(void*, uint32_t*, int) { return false; }
bool MockISteamNetworking_ReadP2PPacket(void*, void*, uint32_t, uint32_t*, uint64_t*, int) { return false; }
bool MockISteamNetworking_AcceptP2PSessionWithUser(void*, uint64_t) { return true; }
bool MockISteamNetworking_CloseP2PSessionWithUser(void*, uint64_t) { return true; }
bool MockISteamNetworking_CloseP2PChannelWithUser(void*, uint64_t, int) { return true; }
bool MockISteamNetworking_GetP2PSessionState(void*, uint64_t, P2PSessionState_t* st)
{
    if (st) memset(st, 0, sizeof(*st));
    return false;
}
bool MockISteamNetworking_AllowP2PPacketRelay(void*, bool) { return true; }

struct ExportBindDesc {
    void** slot;
    const char* name;
    void* mockFn;
};

} // namespace

static bool BindSteamApiExportsLocked(const char** outMissingExport)
{
    if (outMissingExport) *outMissingExport = nullptr;
    const ExportBindDesc kExports[] = {
        { reinterpret_cast<void**>(&pSteamAPI_IsSteamRunning), "SteamAPI_IsSteamRunning", reinterpret_cast<void*>(&MockSteamAPI_IsSteamRunning) },
        { reinterpret_cast<void**>(&pSteamAPI_RunCallbacks), "SteamAPI_RunCallbacks", reinterpret_cast<void*>(&MockSteamAPI_RunCallbacks) },
        { reinterpret_cast<void**>(&pSteamAPI_GetHSteamUser), "SteamAPI_GetHSteamUser", reinterpret_cast<void*>(&MockSteamAPI_GetHSteamUser) },
        { reinterpret_cast<void**>(&pSteamInternal_FindOrCreateUserInterface), "SteamInternal_FindOrCreateUserInterface", reinterpret_cast<void*>(&MockSteamInternal_FindOrCreateUserInterface) },
        { reinterpret_cast<void**>(&pSteamAPI_RegisterCallback), "SteamAPI_RegisterCallback", reinterpret_cast<void*>(&MockSteamAPI_RegisterCallback) },
        { reinterpret_cast<void**>(&pSteamAPI_UnregisterCallback), "SteamAPI_UnregisterCallback", reinterpret_cast<void*>(&MockSteamAPI_UnregisterCallback) },
        { reinterpret_cast<void**>(&pISteamUser_GetSteamID), "SteamAPI_ISteamUser_GetSteamID", reinterpret_cast<void*>(&MockISteamUser_GetSteamID) },
        { reinterpret_cast<void**>(&pISteamUser_BLoggedOn), "SteamAPI_ISteamUser_BLoggedOn", reinterpret_cast<void*>(&MockISteamUser_BLoggedOn) },
        { reinterpret_cast<void**>(&pISteamFriends_GetPersonaName), "SteamAPI_ISteamFriends_GetPersonaName", reinterpret_cast<void*>(&MockISteamFriends_GetPersonaName) },
        { reinterpret_cast<void**>(&pISteamFriends_GetFriendCount), "SteamAPI_ISteamFriends_GetFriendCount", reinterpret_cast<void*>(&MockISteamFriends_GetFriendCount) },
        { reinterpret_cast<void**>(&pISteamFriends_GetFriendByIndex), "SteamAPI_ISteamFriends_GetFriendByIndex", reinterpret_cast<void*>(&MockISteamFriends_GetFriendByIndex) },
        { reinterpret_cast<void**>(&pISteamFriends_GetFriendPersonaName), "SteamAPI_ISteamFriends_GetFriendPersonaName", reinterpret_cast<void*>(&MockISteamFriends_GetFriendPersonaName) },
        { reinterpret_cast<void**>(&pISteamFriends_GetFriendPersonaState), "SteamAPI_ISteamFriends_GetFriendPersonaState", reinterpret_cast<void*>(&MockISteamFriends_GetFriendPersonaState) },
        { reinterpret_cast<void**>(&pISteamFriends_GetFriendGamePlayed), "SteamAPI_ISteamFriends_GetFriendGamePlayed", reinterpret_cast<void*>(&MockISteamFriends_GetFriendGamePlayed) },
        { reinterpret_cast<void**>(&pISteamFriends_SetRichPresence), "SteamAPI_ISteamFriends_SetRichPresence", reinterpret_cast<void*>(&MockISteamFriends_SetRichPresence) },
        { reinterpret_cast<void**>(&pISteamFriends_ClearRichPresence), "SteamAPI_ISteamFriends_ClearRichPresence", reinterpret_cast<void*>(&MockISteamFriends_ClearRichPresence) },
        { reinterpret_cast<void**>(&pISteamFriends_GetFriendRichPresence), "SteamAPI_ISteamFriends_GetFriendRichPresence", reinterpret_cast<void*>(&MockISteamFriends_GetFriendRichPresence) },
        { reinterpret_cast<void**>(&pISteamFriends_RequestFriendRichPresence), "SteamAPI_ISteamFriends_RequestFriendRichPresence", reinterpret_cast<void*>(&MockISteamFriends_RequestFriendRichPresence) },
        { reinterpret_cast<void**>(&pISteamFriends_InviteUserToGame), "SteamAPI_ISteamFriends_InviteUserToGame", reinterpret_cast<void*>(&MockISteamFriends_InviteUserToGame) },
        { reinterpret_cast<void**>(&pISteamNetworking_SendP2PPacket), "SteamAPI_ISteamNetworking_SendP2PPacket", reinterpret_cast<void*>(&MockISteamNetworking_SendP2PPacket) },
        { reinterpret_cast<void**>(&pISteamNetworking_IsP2PPacketAvailable), "SteamAPI_ISteamNetworking_IsP2PPacketAvailable", reinterpret_cast<void*>(&MockISteamNetworking_IsP2PPacketAvailable) },
        { reinterpret_cast<void**>(&pISteamNetworking_ReadP2PPacket), "SteamAPI_ISteamNetworking_ReadP2PPacket", reinterpret_cast<void*>(&MockISteamNetworking_ReadP2PPacket) },
        { reinterpret_cast<void**>(&pISteamNetworking_AcceptP2PSessionWithUser), "SteamAPI_ISteamNetworking_AcceptP2PSessionWithUser", reinterpret_cast<void*>(&MockISteamNetworking_AcceptP2PSessionWithUser) },
        { reinterpret_cast<void**>(&pISteamNetworking_CloseP2PSessionWithUser), "SteamAPI_ISteamNetworking_CloseP2PSessionWithUser", reinterpret_cast<void*>(&MockISteamNetworking_CloseP2PSessionWithUser) },
        { reinterpret_cast<void**>(&pISteamNetworking_CloseP2PChannelWithUser), "SteamAPI_ISteamNetworking_CloseP2PChannelWithUser", reinterpret_cast<void*>(&MockISteamNetworking_CloseP2PChannelWithUser) },
        { reinterpret_cast<void**>(&pISteamNetworking_GetP2PSessionState), "SteamAPI_ISteamNetworking_GetP2PSessionState", reinterpret_cast<void*>(&MockISteamNetworking_GetP2PSessionState) },
        { reinterpret_cast<void**>(&pISteamNetworking_AllowP2PPacketRelay), "SteamAPI_ISteamNetworking_AllowP2PPacketRelay", reinterpret_cast<void*>(&MockISteamNetworking_AllowP2PPacketRelay) },
    };
    for (const ExportBindDesc& d : kExports) {
        void* resolved = s_apiMock.active
            ? d.mockFn
            : reinterpret_cast<void*>(GetProcAddress(s_hSteamDll, d.name));
        *d.slot = resolved;
        if (!resolved) {
            if (outMissingExport) *outMissingExport = d.name;
            return false;
        }
    }
    return true;
}

static void* FindInterface(HSteamUser hUser, const char* const* versions, int count)
{
    if (!pSteamInternal_FindOrCreateUserInterface) return nullptr;
    for (int i = 0; i < count; ++i) {
        void* iface = pSteamInternal_FindOrCreateUserInterface(hUser, versions[i]);
        if (iface) return iface;
    }
    return nullptr;
}

static void CheckCommandLineSteamJoinOnceLocked()
{
    static bool s_checkedCmdLine = false;
    if (s_checkedCmdLine) return;
    s_checkedCmdLine = true;
    const char* cmdLine = GetCommandLineA();
    const char* p = cmdLine ? strstr(cmdLine, "+connect_steam ") : nullptr;
    if (!p) return;
    const uint64_t parsed = _strtoui64(p + 15, nullptr, 10);
    if (parsed >= 76561197960265728ULL) {
        _snprintf_s(s_pendingJoinTarget, sizeof(s_pendingJoinTarget), _TRUNCATE,
                    "steam:%llu", (unsigned long long)parsed);
        Logf("republicmp  STEAM_P2P: +connect_steam from command line -> %s", s_pendingJoinTarget);
    }
}

bool SteamP2P_Init()
{
    if (s_shuttingDown || s_steamApiShutDown.load(std::memory_order_acquire) || s_gnsMockMode) return false;
    if (!s_apiMock.active && IsDualTestbedEnvActive()) {
        static bool s_loggedTestbedSkip = false;
        if (!s_loggedTestbedSkip) {
            Logf("republicmp  STEAM_P2P: disabled in local dual-window testbed mode (using localhost TCP)");
            s_loggedTestbedSkip = true;
        }
        return false;
    }
    EnsureLock();
    EnterCriticalSection(&s_lock);
    if (IsSteamMainThread()) {
        (void)DrainPendingCallbackUnregisterLocked();
    }
    HMODULE hSteam = nullptr;
    HMODULE hSteamClient = nullptr;
    if (!QueryLiveSteamBackendModules(&hSteam, &hSteamClient)) {
        if (hSteam != nullptr && hSteamClient == nullptr && !s_loggedMissingSteamClient) {
            s_loggedMissingSteamClient = true;
            Logf("republicmp  STEAM_P2P: steam_api64.dll loaded without steamclient64.dll (emulator/offline wrapper) - Steam P2P disabled; using TCP/LAN");
        }
        ResetSteamBindingsLocked();
        LeaveCriticalSection(&s_lock);
        return false;
    }
    s_loggedMissingSteamClient = false;
    if (s_hSteamDll && s_hSteamDll != hSteam) {
        ResetSteamBindingsLocked();
    }
    if (s_available) {
        if (pSteamAPI_GetHSteamUser && pSteamAPI_GetHSteamUser() &&
            pSteamAPI_IsSteamRunning && pSteamAPI_IsSteamRunning() &&
            s_pSteamUser && pISteamUser_BLoggedOn && pISteamUser_BLoggedOn(s_pSteamUser)) {
            LeaveCriticalSection(&s_lock);
            return true;
        }
        ResetSteamBindingsLocked();
    }
    if (!IsSteamMainThread() || s_callbacksRegistered) {
        LeaveCriticalSection(&s_lock);
        return false;
    }

    static ULONGLONG s_lastAttemptTick = 0;
    ULONGLONG now = GetTickCount64();
    if (!s_apiMock.active && s_initAttempted && (now - s_lastAttemptTick < 3000)) {
        LeaveCriticalSection(&s_lock);
        return false;
    }
    s_initAttempted = true;
    s_lastAttemptTick = now;

    s_hSteamDll = hSteam;
    const char* missingExport = nullptr;
    if (!BindSteamApiExportsLocked(&missingExport) ||
        !pSteamAPI_IsSteamRunning || !pSteamAPI_GetHSteamUser ||
        !pISteamUser_BLoggedOn || !pISteamUser_GetSteamID ||
        !pISteamFriends_GetPersonaName || !pISteamNetworking_AllowP2PPacketRelay) {
        ResetSteamBindingsLocked();
        LeaveCriticalSection(&s_lock);
        Logf("republicmp  STEAM_P2P: missing export %s", missingExport ? missingExport : "?");
        return false;
    }

    if (!s_apiMock.active) {
        SetEnvironmentVariableA("SteamAppId", "784150");
        SetEnvironmentVariableA("SteamGameId", "784150");
    }

    if (!pSteamAPI_IsSteamRunning()) {
        if (!s_loggedWaitingForSteam) {
            Logf("republicmp  STEAM_P2P: Steam client is not running yet (TCP/LAN ready; Steam P2P will auto-enable when Steam starts)");
            s_loggedWaitingForSteam = true;
        }
        LeaveCriticalSection(&s_lock);
        return false;
    }

    HSteamUser hUser = pSteamAPI_GetHSteamUser();
    if (!hUser) {
        LeaveCriticalSection(&s_lock);
        return false; // Wait until SOVIET64.exe has called SteamAPI_Init() on the main thread
    }

    // SOVIET64.exe + C3DDLL64.dll + steam_api64.dll flat thunks are compiled against:
    // SteamUser020, SteamFriends017, SteamNetworking005
    static const char* const kUserVersions[] = { "SteamUser020", "SteamUser021", "SteamUser019" };
    static const char* const kFriendsVersions[] = { "SteamFriends017", "SteamFriends016", "SteamFriends015" };
    static const char* const kNetVersions[] = { "SteamNetworking005", "SteamNetworking006", "SteamNetworking004" };

    s_pSteamUser = FindInterface(hUser, kUserVersions, 3);
    s_pSteamFriends = FindInterface(hUser, kFriendsVersions, 3);
    s_pSteamNetworking = FindInterface(hUser, kNetVersions, 3);

    if (!s_pSteamUser || !s_pSteamFriends || !s_pSteamNetworking) {
        LeaveCriticalSection(&s_lock);
        return false;
    }

    if (!pISteamUser_BLoggedOn(s_pSteamUser)) {
        if (!s_loggedNotLoggedOn) {
            Logf("republicmp  STEAM_P2P: Steam user is not logged on (offline mode) - Steam P2P disabled");
            s_loggedNotLoggedOn = true;
        }
        LeaveCriticalSection(&s_lock);
        return false;
    }

    pISteamNetworking_AllowP2PPacketRelay(s_pSteamNetworking, true);

    EnsureCallbacksRegistered();

    s_available = true;
    if (!s_gnsMockMode && !s_apiMock.active) {
        InitGnsLocked(hUser);
    }
    const bool gnsReady = s_gnsAvailable;
    if (IsSteamMainThread() && pISteamFriends_ClearRichPresence) {
        pISteamFriends_ClearRichPresence(s_pSteamFriends);
    }

    if (!s_apiMock.active) {
        CheckCommandLineSteamJoinOnceLocked();
    }

    uint64_t myId = pISteamUser_GetSteamID(s_pSteamUser);
    const char* myName = pISteamFriends_GetPersonaName(s_pSteamFriends);
    LeaveCriticalSection(&s_lock);
    Logf("republicmp  STEAM_P2P: initialized (SteamID=%llu, name='%s', relay=enabled, gns=%s)",
         (unsigned long long)myId, myName ? myName : "",
         gnsReady ? "SteamNetworkingSockets012" : "legacy-only");
    return true;
}

static bool VerifyActiveSteamModuleLocked()
{
    if (s_steamApiShutDown.load(std::memory_order_acquire)) {
        ResetSteamBindingsLocked();
        return false;
    }
    HMODULE hSteam = nullptr;
    if (!QueryLiveSteamBackendModules(&hSteam, nullptr) || hSteam != s_hSteamDll ||
        !pSteamAPI_GetHSteamUser || !pSteamAPI_GetHSteamUser()) {
        ResetSteamBindingsLocked();
        return false;
    }
    return true;
}

static bool IsSteamP2PReadyLocked()
{
    if (s_shuttingDown || s_steamApiShutDown.load(std::memory_order_acquire) || !s_available || !s_hSteamDll) return false;
    if (!s_pSteamUser || !s_pSteamFriends || !s_pSteamNetworking) return false;
    if (!pSteamAPI_IsSteamRunning || !pSteamAPI_RunCallbacks || !pSteamAPI_GetHSteamUser) return false;
    if (!pISteamUser_GetSteamID || !pISteamUser_BLoggedOn) return false;
    if (!pISteamFriends_GetPersonaName || !pISteamFriends_GetFriendCount ||
        !pISteamFriends_GetFriendByIndex || !pISteamFriends_GetFriendPersonaName ||
        !pISteamFriends_GetFriendPersonaState || !pISteamFriends_GetFriendGamePlayed ||
        !pISteamFriends_SetRichPresence || !pISteamFriends_ClearRichPresence ||
        !pISteamFriends_GetFriendRichPresence || !pISteamFriends_RequestFriendRichPresence ||
        !pISteamFriends_InviteUserToGame) {
        return false;
    }
    if (!pISteamNetworking_SendP2PPacket || !pISteamNetworking_IsP2PPacketAvailable ||
        !pISteamNetworking_ReadP2PPacket || !pISteamNetworking_AcceptP2PSessionWithUser ||
        !pISteamNetworking_GetP2PSessionState) {
        return false;
    }
    return true;
}

static bool IsSteamUserLoggedOnLocked(HMODULE hSteam)
{
    if (!hSteam) {
        ResetSteamBindingsLocked();
        return false;
    }
    if (s_hSteamDll != hSteam) {
        ResetSteamBindingsLocked();
    }

    Fn_SteamAPI_IsSteamRunning fnIsRunning = pSteamAPI_IsSteamRunning
        ? pSteamAPI_IsSteamRunning
        : (Fn_SteamAPI_IsSteamRunning)GetProcAddress(hSteam, "SteamAPI_IsSteamRunning");
    Fn_SteamAPI_GetHSteamUser fnGetUser = pSteamAPI_GetHSteamUser
        ? pSteamAPI_GetHSteamUser
        : (Fn_SteamAPI_GetHSteamUser)GetProcAddress(hSteam, "SteamAPI_GetHSteamUser");
    Fn_SteamInternal_FindOrCreateUserInterface fnFindIface = pSteamInternal_FindOrCreateUserInterface
        ? pSteamInternal_FindOrCreateUserInterface
        : (Fn_SteamInternal_FindOrCreateUserInterface)GetProcAddress(hSteam, "SteamInternal_FindOrCreateUserInterface");
    Fn_ISteamUser_BLoggedOn fnLoggedOn = pISteamUser_BLoggedOn
        ? pISteamUser_BLoggedOn
        : (Fn_ISteamUser_BLoggedOn)GetProcAddress(hSteam, "SteamAPI_ISteamUser_BLoggedOn");

    if (!fnIsRunning || !fnGetUser || !fnFindIface || !fnLoggedOn) return false;
    if (!fnIsRunning()) {
        ResetSteamBindingsLocked();
        return false;
    }

    HSteamUser hUser = fnGetUser();
    if (!hUser) {
        ResetSteamBindingsLocked();
        return false;
    }

    void* userIface = (s_available && s_hSteamDll == hSteam) ? s_pSteamUser : nullptr;
    if (!userIface) {
        static const char* const kUserVersions[] = { "SteamUser020", "SteamUser021", "SteamUser019" };
        for (int i = 0; i < 3 && !userIface; ++i) {
            userIface = fnFindIface(hUser, kUserVersions[i]);
        }
    }
    return (userIface != nullptr) && fnLoggedOn(userIface);
}

bool SteamP2P_IsLoggedOn()
{
    if (s_shuttingDown || s_steamApiShutDown.load(std::memory_order_acquire) ||
        (!s_apiMock.active && IsDualTestbedEnvActive())) {
        return false;
    }
    EnsureLock();
    EnterCriticalSection(&s_lock);
    HMODULE hSteam = nullptr;
    const bool backendLive = QueryLiveSteamBackendModules(&hSteam, nullptr);
    const bool loggedOn = backendLive && (s_apiMock.active ? (s_apiMock.steamRunning && s_apiMock.hUser != 0 && s_apiMock.loggedOn)
                                                           : IsSteamUserLoggedOnLocked(hSteam));
    LeaveCriticalSection(&s_lock);
    return loggedOn;
}

bool SteamP2P_IsAvailable()
{
    if (s_shuttingDown || s_steamApiShutDown.load(std::memory_order_acquire) ||
        (!s_apiMock.active && IsDualTestbedEnvActive())) {
        return false;
    }
    EnsureLock();
    EnterCriticalSection(&s_lock);
    if (IsSteamMainThread()) {
        (void)DrainPendingCallbackUnregisterLocked();
    }
    if (s_available) {
        if (!VerifyActiveSteamModuleLocked() || !IsSteamP2PReadyLocked()) {
            ResetSteamBindingsLocked();
            LeaveCriticalSection(&s_lock);
            return false;
        }
        if (!pSteamAPI_IsSteamRunning() || !pISteamUser_BLoggedOn(s_pSteamUser)) {
            ResetSteamBindingsLocked();
            LeaveCriticalSection(&s_lock);
            return false;
        }
        LeaveCriticalSection(&s_lock);
        return true;
    }
    LeaveCriticalSection(&s_lock);
    return SteamP2P_Init();
}

uint64_t SteamP2P_GetLocalSteamId()
{
    if (!SteamP2P_IsAvailable()) return 0;
    EnsureLock();
    EnterCriticalSection(&s_lock);
    uint64_t id = (VerifyActiveSteamModuleLocked() && IsSteamP2PReadyLocked())
        ? pISteamUser_GetSteamID(s_pSteamUser)
        : 0;
    LeaveCriticalSection(&s_lock);
    return id;
}

std::string SteamP2P_GetLocalPersonaNameCopy()
{
    if (!SteamP2P_IsAvailable()) return std::string();
    EnsureLock();
    EnterCriticalSection(&s_lock);
    const char* name = (VerifyActiveSteamModuleLocked() && IsSteamP2PReadyLocked())
        ? pISteamFriends_GetPersonaName(s_pSteamFriends)
        : nullptr;
    std::string copy = (name != nullptr) ? std::string(name) : std::string();
    LeaveCriticalSection(&s_lock);
    return copy;
}

const char* SteamP2P_GetLocalPersonaName()
{
    static thread_local char tlsPersona[256] = {};
    const std::string copy = SteamP2P_GetLocalPersonaNameCopy();
    strncpy_s(tlsPersona, sizeof(tlsPersona), copy.c_str(), _TRUNCATE);
    return tlsPersona;
}

static volatile bool s_isHostingOpen = false;
static volatile bool s_hostProbeDirty = false;
static volatile bool s_hostingPresenceDirty = false;
static uint8_t s_hostingCurPlayers = 1;
static uint8_t s_hostingMaxPlayers = 2;
static uint8_t s_hostingTwoStatesMode = 0;

struct FriendHostProbe {
    uint64_t steamId;
    bool hasPong;
    bool isOpen;
    bool hasPongPlayers;
    uint8_t pongCurPlayers;
    uint8_t pongMaxPlayers;
    bool probedUs;
    ULONGLONG lastPingSentTick;
    ULONGLONG lastPongRecvTick;
    ULONGLONG lastFailTick;
    ULONGLONG lastProbedUsTick;
};

static std::vector<FriendHostProbe> s_hostProbes;

static FriendHostProbe* FindOrCreateHostProbeLocked(uint64_t steamId)
{
    for (auto& fp : s_hostProbes) {
        if (fp.steamId == steamId) return &fp;
    }
    if (s_hostProbes.size() >= 256) {
        s_hostProbes.erase(s_hostProbes.begin());
    }
    FriendHostProbe fp = {};
    fp.steamId = steamId;
    s_hostProbes.push_back(fp);
    return &s_hostProbes.back();
}

static void PumpChannelLocked(int channel);
static bool SendUnreliableFrameLocked(uint64_t remoteSteamId, unsigned short port, uint8_t type,
                                      uint32_t connId, const void* payload, uint32_t payloadLen);

bool SteamP2P_ConsumeHostProbeDirty()
{
    EnsureLock();
    bool dirty = false;
    EnterCriticalSection(&s_lock);
    dirty = s_hostProbeDirty;
    s_hostProbeDirty = false;
    LeaveCriticalSection(&s_lock);
    return dirty;
}

void SteamP2P_ResetHostProbes()
{
    EnsureLock();
    EnterCriticalSection(&s_lock);
    s_hostProbes.clear();
    s_hostProbeDirty = true;
    LeaveCriticalSection(&s_lock);
}

bool SteamP2P_ShouldProbeFriendHost(bool rpHosting, ULONGLONG nowMs,
                                    ULONGLONG lastPingSentMs, ULONGLONG lastFailMs)
{
    if (!rpHosting) return false;
    if (lastFailMs != 0ULL && nowMs >= lastFailMs && (nowMs - lastFailMs) < 60000ULL) {
        return false;
    }
    if (lastPingSentMs != 0ULL && nowMs >= lastPingSentMs && (nowMs - lastPingSentMs) < 5000ULL) {
        return false;
    }
    return true;
}

bool SteamP2P_ResolveFriendHostingState(bool rpHosting, bool hasPong, bool pongIsOpen,
                                        ULONGLONG pongAgeMs, ULONGLONG pingSentTick,
                                        ULONGLONG pongRecvTick)
{
    if (hasPong && pongIsOpen && pongAgeMs <= 8000ULL) {
        return true;
    }
    if (rpHosting) {
        if (hasPong && !pongIsOpen && pongAgeMs <= 4000ULL &&
            pingSentTick > 0ULL && pongRecvTick >= pingSentTick) {
            return false;
        }
        return true;
    }
    return false;
}

static bool ParseRichPresencePlayers(const char* s, uint8_t* outCur, uint8_t* outMax)
{
    if (!s || !s[0]) return false;
    while (*s == ' ' || *s == '\t') ++s;
    if (*s < '0' || *s > '9') return false;
    unsigned cur = 0;
    while (*s >= '0' && *s <= '9') {
        cur = cur * 10u + static_cast<unsigned>(*s - '0');
        if (cur > 255u) return false;
        ++s;
    }
    if (*s != '/') return false;
    ++s;
    if (*s < '1' || *s > '9') return false;
    unsigned maxP = 0;
    while (*s >= '0' && *s <= '9') {
        maxP = maxP * 10u + static_cast<unsigned>(*s - '0');
        if (maxP > 255u) return false;
        ++s;
    }
    while (*s == ' ' || *s == '\t') ++s;
    if (*s != '\0' || maxP == 0u) return false;
    if (outCur) *outCur = static_cast<uint8_t>(cur);
    if (outMax) *outMax = static_cast<uint8_t>(maxP);
    return true;
}

static void PopulateFriendHostingMetadataLocked(uint64_t fid, const FriendHostProbe* fp,
                                                ULONGLONG now, SteamFriendEntry* outEntry)
{
    if (!outEntry || !s_pSteamFriends || !pISteamFriends_GetFriendRichPresence) return;
    const char* rpMode = pISteamFriends_GetFriendRichPresence(s_pSteamFriends, fid, "republicmp_mode");
    if (rpMode && strcmp(rpMode, "1") == 0) {
        outEntry->twoStatesMode = 1u;
    }
    const char* rpPlayers = pISteamFriends_GetFriendRichPresence(s_pSteamFriends, fid, "republicmp_players");
    uint8_t rpCur = 0;
    uint8_t rpMax = 0;
    if (ParseRichPresencePlayers(rpPlayers, &rpCur, &rpMax)) {
        outEntry->curPlayers = rpCur;
        outEntry->maxPlayers = rpMax;
    }
    if (fp && fp->hasPong && fp->hasPongPlayers && fp->pongMaxPlayers > 0 &&
        now >= fp->lastPongRecvTick && (now - fp->lastPongRecvTick) <= 8000ULL) {
        outEntry->curPlayers = fp->pongCurPlayers;
        outEntry->maxPlayers = fp->pongMaxPlayers;
    }
}

static bool IsFriendInSovietRepublicLocked(uint64_t steamId)
{
    if (!steamId || !s_pSteamFriends || !pISteamFriends_GetFriendGamePlayed) return false;
    SteamFriendGameInfo_t gameInfo = {};
    if (!pISteamFriends_GetFriendGamePlayed(s_pSteamFriends, steamId, &gameInfo)) return false;
    const uint32_t appId = static_cast<uint32_t>(gameInfo.m_gameID & 0xFFFFFFULL);
    return appId == 784150u;
}

void SteamP2P_GetOnlineFriends(std::vector<SteamFriendEntry>& outFriends)
{
    outFriends.clear();
    if (!SteamP2P_IsAvailable()) return;

    ULONGLONG now = GetTickCount64();
    EnsureLock();
    EnterCriticalSection(&s_lock);
    if (!VerifyActiveSteamModuleLocked() || !IsSteamP2PReadyLocked()) {
        LeaveCriticalSection(&s_lock);
        return;
    }
    PumpChannelLocked(5555);
    if (!IsSteamP2PReadyLocked()) {
        LeaveCriticalSection(&s_lock);
        return;
    }

    int inSovietCount = 0;
    const int k_EFriendFlagImmediate = 0x04;
    int count = pISteamFriends_GetFriendCount(s_pSteamFriends, k_EFriendFlagImmediate);
    for (int i = 0; i < count; ++i) {
        uint64_t fid = pISteamFriends_GetFriendByIndex(s_pSteamFriends, i, k_EFriendFlagImmediate);
        if (!fid) continue;
        int state = pISteamFriends_GetFriendPersonaState(s_pSteamFriends, fid);
        bool inSoviet = IsFriendInSovietRepublicLocked(fid);

        // Only consider friends who are currently playing Workers & Resources: Soviet Republic (AppID 784150)
        if (!inSoviet) continue;
        ++inSovietCount;

        pISteamFriends_RequestFriendRichPresence(s_pSteamFriends, fid);

        const char* conn = pISteamFriends_GetFriendRichPresence(s_pSteamFriends, fid, "connect");
        const char* hostFlag = pISteamFriends_GetFriendRichPresence(s_pSteamFriends, fid, "republicmp_hosting");
        bool rpHosting = (conn && strstr(conn, "+connect_steam") != nullptr) ||
                         (hostFlag && strcmp(hostFlag, "1") == 0);

        bool isHosting = rpHosting;
        FriendHostProbe* fp = FindOrCreateHostProbeLocked(fid);
        if (fp) {
            // Only send legacy ISteamNetworking HOST_PING when Steam Rich Presence already
            // advertises this friend as hosting (avoids spamming non-hosting friends and
            // triggering 15s P2PSessionConnectFail_t error=4 timeouts).
            if (SteamP2P_ShouldProbeFriendHost(rpHosting, now, fp->lastPingSentTick, fp->lastFailTick)) {
                fp->lastPingSentTick = now;
                pISteamNetworking_AcceptP2PSessionWithUser(s_pSteamNetworking, fid);
                SendUnreliableFrameLocked(fid, 5555, 5 /* P2P_FRAME_HOST_PING */, 0, nullptr, 0);
                if (!IsSteamP2PReadyLocked()) break;
            }
            const ULONGLONG pongAgeMs = (fp->hasPong && now >= fp->lastPongRecvTick)
                                        ? (now - fp->lastPongRecvTick)
                                        : ULLONG_MAX;
            isHosting = SteamP2P_ResolveFriendHostingState(
                rpHosting, fp->hasPong, fp->isOpen, pongAgeMs,
                fp->lastPingSentTick, fp->lastPongRecvTick);
        }

        // Only display friends who are ALREADY actively hosting an open Co-op server
        if (!isHosting) continue;

        SteamFriendEntry entry = {};
        entry.steamId = fid;
        const char* fname = pISteamFriends_GetFriendPersonaName(s_pSteamFriends, fid);
        strncpy_s(entry.name, fname ? fname : "Steam Friend", _TRUNCATE);
        entry.inThisGame = true;
        entry.isHosting = true;
        entry.personaState = state;
        if (conn && conn[0]) {
            strncpy_s(entry.connectString, conn, _TRUNCATE);
        } else {
            _snprintf_s(entry.connectString, sizeof(entry.connectString), _TRUNCATE,
                        "+connect_steam %llu", (unsigned long long)fid);
        }
        PopulateFriendHostingMetadataLocked(fid, fp, now, &entry);
        outFriends.push_back(entry);
    }

    static int s_lastLoggedInSoviet = -1;
    static int s_lastLoggedHosting = -1;
    const int hostingCount = static_cast<int>(outFriends.size());
    if (inSovietCount != s_lastLoggedInSoviet || hostingCount != s_lastLoggedHosting) {
        s_lastLoggedInSoviet = inSovietCount;
        s_lastLoggedHosting = hostingCount;
        Logf("republicmp  STEAM_P2P: friends scan -> total=%d, inSoviet=%d, hosting=%d",
             count, inSovietCount, hostingCount);
    }
    LeaveCriticalSection(&s_lock);

    std::sort(outFriends.begin(), outFriends.end(), [](const SteamFriendEntry& a, const SteamFriendEntry& b) {
        return _stricmp(a.name, b.name) < 0;
    });
}

bool SteamP2P_InviteFriend(uint64_t friendSteamId)
{
    if (!SteamP2P_IsAvailable() || !friendSteamId) return false;
    EnsureLock();
    EnterCriticalSection(&s_lock);
    if (!VerifyActiveSteamModuleLocked() || !IsSteamP2PReadyLocked()) {
        LeaveCriticalSection(&s_lock);
        return false;
    }
    uint64_t myId = pISteamUser_GetSteamID(s_pSteamUser);
    char connectCmd[64] = {};
    _snprintf_s(connectCmd, sizeof(connectCmd), _TRUNCATE, "+connect_steam %llu", (unsigned long long)myId);
    pISteamNetworking_AcceptP2PSessionWithUser(s_pSteamNetworking, friendSteamId);
    bool ok = pISteamFriends_InviteUserToGame(s_pSteamFriends, friendSteamId, connectCmd);
    LeaveCriticalSection(&s_lock);
    Logf("republicmp  STEAM_P2P: sent game invite to %llu (%s)",
         (unsigned long long)friendSteamId, ok ? "ok" : "failed");
    return ok;
}

static void SyncHostingPresenceLocked(bool hosting)
{
    if (!IsSteamMainThread()) {
        s_hostingPresenceDirty = true;
        return;
    }
    if (!VerifyActiveSteamModuleLocked() || !IsSteamP2PReadyLocked()) return;
    if (hosting) {
        uint64_t myId = pISteamUser_GetSteamID(s_pSteamUser);
        char connectCmd[64] = {};
        _snprintf_s(connectCmd, sizeof(connectCmd), _TRUNCATE, "+connect_steam %llu", (unsigned long long)myId);
        char playersStr[16] = {};
        _snprintf_s(playersStr, sizeof(playersStr), _TRUNCATE, "%u/%u",
                    static_cast<unsigned>(s_hostingCurPlayers),
                    static_cast<unsigned>(s_hostingMaxPlayers));
        char statusStr[64] = {};
        _snprintf_s(statusStr, sizeof(statusStr), _TRUNCATE, "RepublicMP Co-op (%u/%u)",
                    static_cast<unsigned>(s_hostingCurPlayers),
                    static_cast<unsigned>(s_hostingMaxPlayers));
        const char* modeStr = (s_hostingTwoStatesMode != 0) ? "1" : "0";
        pISteamFriends_SetRichPresence(s_pSteamFriends, "connect", connectCmd);
        pISteamFriends_SetRichPresence(s_pSteamFriends, "republicmp_hosting", "1");
        pISteamFriends_SetRichPresence(s_pSteamFriends, "republicmp_players", playersStr);
        pISteamFriends_SetRichPresence(s_pSteamFriends, "republicmp_mode", modeStr);
        pISteamFriends_SetRichPresence(s_pSteamFriends, "status", statusStr);
    } else {
        pISteamFriends_ClearRichPresence(s_pSteamFriends);
    }

    const uint8_t pongPayload[3] = {
        static_cast<uint8_t>(hosting ? 1u : 0u),
        s_hostingCurPlayers,
        s_hostingMaxPlayers
    };
    const ULONGLONG now = GetTickCount64();
    for (const auto& fp : s_hostProbes) {
        if (!fp.probedUs || fp.steamId == 0) continue;
        if ((now - fp.lastProbedUsTick) > 120000ULL) continue;
        if (fp.lastFailTick != 0 && (now - fp.lastFailTick) < 60000ULL) continue;
        if (!IsFriendInSovietRepublicLocked(fp.steamId)) continue;
        pISteamNetworking_AcceptP2PSessionWithUser(s_pSteamNetworking, fp.steamId);
        SendUnreliableFrameLocked(fp.steamId, 5555, 6 /* P2P_FRAME_HOST_PONG */, 0,
                                  pongPayload, sizeof(pongPayload));
        if (!IsSteamP2PReadyLocked()) break;
    }
}

void SteamP2P_SetHostingPresence(bool hosting, uint8_t curPlayers, uint8_t maxPlayers, uint8_t twoStatesMode)
{
    const uint8_t normMode = (twoStatesMode != 0) ? 1u : 0u;
    const uint8_t normMax = (maxPlayers > 0) ? maxPlayers : (normMode ? 2u : 10u);
    const uint8_t normCur = (curPlayers > 0) ? std::min<uint8_t>(curPlayers, normMax) : 1u;
    EnsureLock();
    EnterCriticalSection(&s_lock);
    s_isHostingOpen = hosting;
    s_hostingCurPlayers = normCur;
    s_hostingMaxPlayers = normMax;
    s_hostingTwoStatesMode = normMode;
    s_hostingPresenceDirty = true;
    LeaveCriticalSection(&s_lock);

    if (!IsSteamMainThread()) return;
    if (!SteamP2P_IsAvailable()) return;
    EnterCriticalSection(&s_lock);
    if (VerifyActiveSteamModuleLocked() && IsSteamP2PReadyLocked()) {
        SyncHostingPresenceLocked(s_isHostingOpen);
    }
    LeaveCriticalSection(&s_lock);
}

bool SteamP2P_ConsumePendingJoin(char* outTarget, size_t outSize)
{
    if (!outTarget || outSize == 0) return false;
    outTarget[0] = '\0';
    EnsureLock();
    bool found = false;
    EnterCriticalSection(&s_lock);
    size_t len = strlen(s_pendingJoinTarget);
    if (len > 0 && len < outSize) {
        memcpy(outTarget, s_pendingJoinTarget, len + 1);
        s_pendingJoinTarget[0] = 0;
        found = true;
    }
    LeaveCriticalSection(&s_lock);
    return found;
}

void SteamP2P_SetPendingJoinForTest(const char* target)
{
    EnsureLock();
    EnterCriticalSection(&s_lock);
    if (target && target[0]) {
        strncpy_s(s_pendingJoinTarget, sizeof(s_pendingJoinTarget), target, _TRUNCATE);
    } else {
        s_pendingJoinTarget[0] = '\0';
    }
    LeaveCriticalSection(&s_lock);
}

uint64_t SteamP2P_ParseTargetSteamId(const char* target)
{
    if (!target) return 0;
    auto isWs = [](char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };
    while (isWs(*target)) ++target;
    if (_strnicmp(target, "steam:", 6) == 0) {
        target += 6;
        while (isWs(*target)) ++target;
    }
    // Reject empty, sign prefixes, non-digits, and leading zeros.
    if (*target < '1' || *target > '9') return 0;

    uint64_t val = 0;
    int digits = 0;
    while (*target >= '0' && *target <= '9') {
        uint64_t d = (uint64_t)(*target - '0');
        if (val > (UINT64_MAX - d) / 10ULL) return 0;
        val = val * 10ULL + d;
        ++digits;
        ++target;
    }
    while (isWs(*target)) ++target;
    if (*target != '\0' || digits < 15 || digits > 20) return 0;
    return (val >= 76561197960265728ULL) ? val : 0;
}

// ---------------------------------------------------------------------------
// Virtual SOCKET Stream Multiplexer over Steam P2P Channels
// ---------------------------------------------------------------------------

#define STEAM_SOCKET_TAG                0x53544D0000000000ULL
#define STEAM_SOCKET_MASK               0xFFFFFF0000000000ULL
#define MAX_STEAM_SOCKETS               64
#define P2P_FRAME_MAGIC                 0x504D5052U // 'RPMP'
#define P2P_MAX_CHUNK                   16384U      // 16 KB chunks for legacy ISteamNetworking005 (~14 MTU fragments)
#define P2P_SEND_QUEUE_CAP              (256 * 1024)       // 256 KB cap for legacy low-latency channels
#define P2P_LEGACY_BULK_SEND_QUEUE_CAP  (512 * 1024)       // 512 KB cap for legacy bulk fallback
#define P2P_GNS_MAX_CHUNK               65536U             // 64 KB chunks for GNS control/lockstep
#define P2P_GNS_BULK_CHUNK              262144U            // 256 KB chunks for GNS bulk save transfer
#define P2P_GNS_SEND_QUEUE_CAP          (512 * 1024)       // 512 KB cap for GNS control/lockstep
#define P2P_GNS_BULK_SEND_QUEUE_CAP     (8 * 1024 * 1024)  // 8 MB in-flight cap for GNS bulk transfer

enum P2PFrameType : uint8_t {
    P2P_FRAME_SYN       = 1,
    P2P_FRAME_SYN_ACK   = 2,
    P2P_FRAME_DATA      = 3,
    P2P_FRAME_FIN       = 4,
    P2P_FRAME_HOST_PING = 5,
    P2P_FRAME_HOST_PONG = 6,
};

#pragma pack(push, 1)
struct P2PFrameHeader {
    uint32_t magic;
    uint8_t  type;
    uint16_t port;
    uint32_t connId;
    uint32_t payloadLen;
};
#pragma pack(pop)

struct PendingSyn {
    uint64_t remoteSteamId;
    unsigned short port;
    uint32_t connId;
    ULONGLONG receivedTick;
};

static constexpr size_t kMaxPendingSyns = 64;
static constexpr size_t kMaxSlotRecvBufBytes = 16u * 1024u * 1024u;
static constexpr size_t kRingInitialCap = 4096u;
static constexpr int kMaxPumpFramesPerCall = 64;
static constexpr int kMaxPumpFramesBulk = 256;
static constexpr uint32_t kP2PBulkBufferingMinBytes = 1024u;
static constexpr uint32_t kMaxDiscardScratchBytes = 65536u;

struct ByteRingBuffer {
    std::vector<uint8_t> buf;
    size_t cap = 0;
    size_t head = 0;
    size_t count = 0;

    bool Empty() const { return count == 0; }
    size_t Size() const { return count; }

    void Clear()
    {
        head = 0;
        count = 0;
    }

    void Release()
    {
        std::vector<uint8_t>().swap(buf);
        cap = 0;
        head = 0;
        count = 0;
    }

    bool EnsureCapacity(size_t needed)
    {
        if (needed > kMaxSlotRecvBufBytes) return false;
        if (needed <= cap && buf.size() >= cap && cap > 0) return true;
        size_t newCap = (cap >= kRingInitialCap) ? cap : kRingInitialCap;
        while (newCap < needed) {
            if (newCap >= kMaxSlotRecvBufBytes) {
                newCap = kMaxSlotRecvBufBytes;
                break;
            }
            newCap <<= 1;
        }
        if (newCap < needed) return false;
        std::vector<uint8_t> next(newCap);
        if (count > 0 && cap > 0 && buf.size() >= cap && head < cap && count <= cap) {
            const size_t first = std::min(count, cap - head);
            memcpy(next.data(), buf.data() + head, first);
            if (count > first) {
                memcpy(next.data() + first, buf.data(), count - first);
            }
        } else {
            count = 0;
        }
        buf.swap(next);
        cap = newCap;
        head = 0;
        return true;
    }

    bool Push(const uint8_t* src, size_t len)
    {
        if (len == 0) return true;
        if (!src) return false;
        if (len > kMaxSlotRecvBufBytes || count > kMaxSlotRecvBufBytes - len) {
            return false;
        }
        if (!EnsureCapacity(count + len)) return false;
        if (cap == 0 || buf.size() < cap) return false;
        const size_t mask = cap - 1u;
        const size_t tail = (head + count) & mask;
        const size_t first = std::min(len, cap - tail);
        memcpy(buf.data() + tail, src, first);
        if (len > first) {
            memcpy(buf.data(), src + first, len - first);
        }
        count += len;
        return true;
    }

    size_t Peek(uint8_t* dst, size_t maxLen) const
    {
        if (!dst || maxLen == 0 || count == 0 || cap == 0 || buf.size() < cap || head >= cap || count > cap) {
            return 0;
        }
        const size_t take = std::min(maxLen, count);
        const size_t first = std::min(take, cap - head);
        memcpy(dst, buf.data() + head, first);
        if (take > first) {
            memcpy(dst + first, buf.data(), take - first);
        }
        return take;
    }

    void Drain(size_t n)
    {
        if (n == 0 || count == 0) return;
        const size_t drop = std::min(n, count);
        count -= drop;
        if (count == 0 || cap == 0) {
            head = 0;
        } else {
            head = (head + drop) & (cap - 1u);
        }
    }

    size_t Pop(uint8_t* dst, size_t maxLen)
    {
        const size_t take = Peek(dst, maxLen);
        Drain(take);
        return take;
    }
};

struct SteamBulkStats {
    bool active;
    bool usingRelay;
    bool isGns;
    uint32_t bufFrames;
    uint32_t nonBufFrames;
    uint32_t smallAckFrames;
    uint32_t bpWaits;
    ULONGLONG bpWaitMs;
    int32_t peakSendQ;
    int32_t lastPingMs;
    int32_t lastOutRateBps;
    uint32_t pumpCalls;
    uint32_t pumpFrames;
    uint32_t pumpCapHits;
    uint32_t oversizedDrops;
};

struct SteamBulkSummaryEmit {
    bool emit;
    unsigned short port;
    SteamBulkStats stats;
};

struct SteamSocketSlot {
    bool inUse;
    bool connected;
    bool remoteFin;
    bool localClosed;
    bool bulkMode;
    bool lowLatency;
    bool isGns;
    bool gnsUsingRelay;
    bool cvInitialized;
    uint32_t gen;
    uint64_t remoteSteamId;
    unsigned short port;
    uint32_t connId;
    steam_gns::HSteamNetConnection gnsConn;
    int32_t gnsLastState;
    int32_t gnsEndReason;
    char gnsEndDebug[128];
    DWORD ioTimeoutMs;
    ULONGLONG lastActivityTick;
    CONDITION_VARIABLE slotCv;
    SteamBulkStats bulkStats;
    ByteRingBuffer recvBuf;
};

struct GnsListenEntry {
    unsigned short port;
    steam_gns::HSteamListenSocket listenSock;
};

struct PendingGnsConn {
    steam_gns::HSteamNetConnection hConn;
    uint64_t remoteSteamId;
    unsigned short port;
    ULONGLONG createdTick;
    bool connected;
    bool usingRelay;
};

static SteamSocketSlot s_slots[MAX_STEAM_SOCKETS] = {};
static std::deque<PendingSyn> s_pendingSyns;
static std::vector<GnsListenEntry> s_gnsListenSockets;
static std::deque<PendingGnsConn> s_pendingGnsConns;
static const int s_activeChannels[] = { 5555, SAVE_SYNC_PORT, LOCKSTEP_PORT };

static std::vector<uint8_t>& GetTlsSendScratch()
{
    static thread_local std::vector<uint8_t> t_sendScratch;
    return t_sendScratch;
}

static std::vector<uint8_t>& GetTlsRecvScratch()
{
    static thread_local std::vector<uint8_t> t_recvScratch;
    return t_recvScratch;
}

static void EnsureSlotCvLocked(SteamSocketSlot& slot)
{
    if (!slot.cvInitialized) {
        InitializeConditionVariable(&slot.slotCv);
        slot.cvInitialized = true;
    }
}

static void WakeSlotLocked(SteamSocketSlot& slot)
{
    EnsureSlotCvLocked(slot);
    WakeAllConditionVariable(&slot.slotCv);
}

static void WakeAllSlotsLocked()
{
    for (int i = 0; i < MAX_STEAM_SOCKETS; ++i) {
        if (s_slots[i].cvInitialized) {
            WakeAllConditionVariable(&s_slots[i].slotCv);
        }
    }
}

bool SteamP2P_IsSteamSocket(SOCKET s)
{
    if (s == INVALID_SOCKET) return false;
    return (((uint64_t)s) & STEAM_SOCKET_MASK) == STEAM_SOCKET_TAG;
}

static bool IsGnsInterfaceLiveLocked(const void* iface)
{
    if (!iface || s_shuttingDown || s_steamApiShutDown.load(std::memory_order_acquire)) {
        return false;
    }
    if (s_gnsMockMode) {
        const void* vtbl = nullptr;
        return SafeReadPod(iface, &vtbl) && vtbl != nullptr;
    }
    if (QuerySteamClientModule() == nullptr) {
        return false;
    }
    if (!pSteamAPI_GetHSteamUser || pSteamAPI_GetHSteamUser() == 0) {
        return false;
    }
    return SteamP2P_IsInterfaceVtableMapped(iface);
}

static bool IsGnsReadyLocked()
{
    if (!s_gnsAvailable || !IsGnsInterfaceLiveLocked(s_pSteamNetSockets) ||
        !IsGnsInterfaceLiveLocked(s_pSteamNetUtils)) {
        return false;
    }
    return s_gnsMockMode || VerifyActiveSteamModuleLocked();
}

static bool SetGnsGlobalInt32Raw(void* utilsIface, steam_gns::ESteamNetworkingConfigValue key, int32_t val)
{
    return steam_gns::Utils_SetConfigValue(
        utilsIface, key, steam_gns::kConfigScope_Global, 0,
        steam_gns::kConfigType_Int32, &val);
}

static bool SetGnsGlobalStringRaw(void* utilsIface, steam_gns::ESteamNetworkingConfigValue key, const char* val)
{
    return steam_gns::Utils_SetConfigValue(
        utilsIface, key, steam_gns::kConfigScope_Global, 0,
        steam_gns::kConfigType_String, val);
}

static bool ConfigureGnsProbeRaw(void* socketsIface, void* utilsIface,
                                 steam_gns::FnConnStatusChanged cbFn,
                                 int32_t* outReadbackRateMax)
{
    __try {
        if (!socketsIface || !utilsIface) return false;
        if (steam_gns::Utils_GetLocalTimestamp(utilsIface) <= 0) return false;
        steam_gns::Utils_CheckPingDataUpToDate(utilsIface, 1e10f);

        SetGnsGlobalInt32Raw(utilsIface, steam_gns::kConfig_SendBufferSize, 16 * 1024 * 1024);
        SetGnsGlobalInt32Raw(utilsIface, steam_gns::kConfig_RecvBufferSize, 16 * 1024 * 1024);
        SetGnsGlobalInt32Raw(utilsIface, steam_gns::kConfig_RecvBufferMessages, 4096);
        SetGnsGlobalInt32Raw(utilsIface, steam_gns::kConfig_RecvMaxMessageSize, steam_gns::kMaxRecvMessageSizeBytes);
        SetGnsGlobalInt32Raw(utilsIface, steam_gns::kConfig_SendRateMin, 512 * 1024);
        SetGnsGlobalInt32Raw(utilsIface, steam_gns::kConfig_SendRateMax, 64 * 1024 * 1024);
        SetGnsGlobalInt32Raw(utilsIface, steam_gns::kConfig_NagleTime, 0);
        SetGnsGlobalStringRaw(utilsIface, steam_gns::kConfig_P2P_STUN_ServerList, steam_gns::kDefaultStunServerList);
        SetGnsGlobalInt32Raw(utilsIface, steam_gns::kConfig_P2P_Transport_ICE_Enable, steam_gns::kIceEnable_All);
        SetGnsGlobalInt32Raw(utilsIface, steam_gns::kConfig_P2P_Transport_ICE_Penalty, 0);
        SetGnsGlobalInt32Raw(utilsIface, steam_gns::kConfig_P2P_Transport_SDR_Penalty, steam_gns::kDefaultSdrPenaltyMs);
        SetGnsGlobalInt32Raw(utilsIface, steam_gns::kConfig_TimeoutInitial, 15000);
        SetGnsGlobalInt32Raw(utilsIface, steam_gns::kConfig_TimeoutConnected, 20000);

        void* fnPtr = reinterpret_cast<void*>(cbFn);
        if (!steam_gns::Utils_SetConfigValue(
                utilsIface,
                steam_gns::kConfig_Callback_ConnectionStatusChanged,
                steam_gns::kConfigScope_Global, 0,
                steam_gns::kConfigType_Ptr, &fnPtr)) {
            return false;
        }

        int32_t readVal = 0;
        steam_gns::ESteamNetworkingConfigDataType outType = steam_gns::kConfigType_Int32;
        size_t sz = sizeof(readVal);
        steam_gns::Utils_GetConfigValue(
            utilsIface, steam_gns::kConfig_SendRateMax,
            steam_gns::kConfigScope_Global, 0,
            &outType, &readVal, &sz);
        if (outReadbackRateMax) *outReadbackRateMax = readVal;
        if (readVal <= 0) return false;
        steam_gns::Sockets_RunCallbacks(socketsIface);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void InitGnsLocked(HSteamUser hUser)
{
    s_gnsAvailable = false;
    s_gnsCallbackInstalled = false;
    s_pSteamNetSockets = nullptr;
    s_pSteamNetUtils = nullptr;
    if (!pSteamInternal_FindOrCreateUserInterface || hUser == 0) return;

    void* utilsIface = pSteamInternal_FindOrCreateUserInterface(0, steam_gns::kUtilsInterfaceVersion);
    if (!utilsIface) {
        utilsIface = pSteamInternal_FindOrCreateUserInterface(hUser, steam_gns::kUtilsInterfaceVersion);
    }
    void* socketsIface = pSteamInternal_FindOrCreateUserInterface(hUser, steam_gns::kSocketsInterfaceVersion);
    if (!utilsIface || !socketsIface) return;

    int32_t readbackRate = 0;
    if (!ConfigureGnsProbeRaw(socketsIface, utilsIface, &OnGnsConnectionStatusChanged, &readbackRate)) {
        void* nullFn = nullptr;
        steam_gns::Utils_SetConfigValue(
            utilsIface, steam_gns::kConfig_Callback_ConnectionStatusChanged,
            steam_gns::kConfigScope_Global, 0, steam_gns::kConfigType_Ptr, &nullFn);
        return;
    }

    s_pSteamNetUtils = utilsIface;
    s_pSteamNetSockets = socketsIface;
    s_gnsCallbackInstalled = true;
    s_gnsAvailable = true;
}

static void ShutdownGnsLocked(bool clearRemoteCallback)
{
    const bool utilsLive = clearRemoteCallback && IsGnsInterfaceLiveLocked(s_pSteamNetUtils);
    const bool socketsLive = clearRemoteCallback && IsGnsInterfaceLiveLocked(s_pSteamNetSockets);
    if (utilsLive && s_gnsCallbackInstalled) {
        void* nullFn = nullptr;
        steam_gns::Utils_SetConfigValue(
            s_pSteamNetUtils,
            steam_gns::kConfig_Callback_ConnectionStatusChanged,
            steam_gns::kConfigScope_Global, 0,
            steam_gns::kConfigType_Ptr, &nullFn);
    }
    if (socketsLive) {
        for (const auto& pc : s_pendingGnsConns) {
            if (pc.hConn != steam_gns::kInvalidConnection) {
                steam_gns::Sockets_CloseConnection(s_pSteamNetSockets, pc.hConn, 0, "shutdown", false);
            }
        }
        for (const auto& le : s_gnsListenSockets) {
            if (le.listenSock != steam_gns::kInvalidListenSocket) {
                steam_gns::Sockets_CloseListenSocket(s_pSteamNetSockets, le.listenSock);
            }
        }
    }
    s_pendingGnsConns.clear();
    s_gnsListenSockets.clear();
    for (int i = 0; i < MAX_STEAM_SOCKETS; ++i) {
        if (s_slots[i].inUse && s_slots[i].isGns) {
            if (socketsLive && s_slots[i].gnsConn != steam_gns::kInvalidConnection) {
                steam_gns::Sockets_CloseConnection(s_pSteamNetSockets, s_slots[i].gnsConn, 0, "shutdown", false);
            }
            s_slots[i].gnsConn = steam_gns::kInvalidConnection;
            s_slots[i].remoteFin = true;
            WakeSlotLocked(s_slots[i]);
        }
    }
    s_gnsAvailable = false;
    s_gnsCallbackInstalled = false;
    s_pSteamNetSockets = nullptr;
    s_pSteamNetUtils = nullptr;
}

static unsigned short FindGnsListenPortLocked(steam_gns::HSteamListenSocket listenSock)
{
    for (const auto& le : s_gnsListenSockets) {
        if (le.listenSock == listenSock) return le.port;
    }
    return 0;
}

static void EnsureGnsListenSocketLocked(unsigned short port)
{
    if (!IsGnsReadyLocked() || port == 5555) return;
    for (const auto& le : s_gnsListenSockets) {
        if (le.port == port && le.listenSock != steam_gns::kInvalidListenSocket) {
            return;
        }
    }
    if (s_gnsListenSockets.size() >= 16u) return;
    const steam_gns::HSteamListenSocket ls =
        steam_gns::Sockets_CreateListenSocketP2P(s_pSteamNetSockets, static_cast<int>(port), 0, nullptr);
    if (ls != steam_gns::kInvalidListenSocket) {
        s_gnsListenSockets.push_back({ port, ls });
    }
}

void SteamP2P_CloseListenSocket(unsigned short port)
{
    if (port == 0) return;
    EnsureLock();
    EnterCriticalSection(&s_lock);
    const bool gnsReady = IsGnsReadyLocked();
    for (auto it = s_gnsListenSockets.begin(); it != s_gnsListenSockets.end(); ) {
        if (it->port == port) {
            if (gnsReady && it->listenSock != steam_gns::kInvalidListenSocket) {
                steam_gns::Sockets_CloseListenSocket(s_pSteamNetSockets, it->listenSock);
            }
            it = s_gnsListenSockets.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = s_pendingGnsConns.begin(); it != s_pendingGnsConns.end(); ) {
        if (it->port == port) {
            if (gnsReady && it->hConn != steam_gns::kInvalidConnection) {
                steam_gns::Sockets_CloseConnection(s_pSteamNetSockets, it->hConn, 0, "listen_closed", false);
            }
            it = s_pendingGnsConns.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = s_pendingSyns.begin(); it != s_pendingSyns.end(); ) {
        if (it->port == port) {
            it = s_pendingSyns.erase(it);
        } else {
            ++it;
        }
    }
    LeaveCriticalSection(&s_lock);
}

static void PruneStalePendingGnsConnsLocked(ULONGLONG now, unsigned short portFilter)
{
    for (auto it = s_pendingGnsConns.begin(); it != s_pendingGnsConns.end(); ) {
        if ((portFilter == 0 || it->port == portFilter) && (now - it->createdTick) > 120000ULL) {
            if (IsGnsReadyLocked() && it->hConn != steam_gns::kInvalidConnection) {
                steam_gns::Sockets_CloseConnection(s_pSteamNetSockets, it->hConn, 0, "stale_pending", false);
            }
            it = s_pendingGnsConns.erase(it);
        } else {
            ++it;
        }
    }
}

static void EnqueuePendingGnsConnLocked(steam_gns::HSteamNetConnection hConn, uint64_t remoteId,
                                        unsigned short port, ULONGLONG now, bool relayed)
{
    for (auto& pc : s_pendingGnsConns) {
        if (pc.hConn == hConn) {
            pc.createdTick = now;
            pc.usingRelay = relayed;
            return;
        }
    }
    if (s_pendingGnsConns.size() >= kMaxPendingSyns) {
        const PendingGnsConn& oldest = s_pendingGnsConns.front();
        if (IsGnsReadyLocked() && oldest.hConn != steam_gns::kInvalidConnection) {
            steam_gns::Sockets_CloseConnection(s_pSteamNetSockets, oldest.hConn, 0, "queue_full", false);
        }
        s_pendingGnsConns.pop_front();
    }
    s_pendingGnsConns.push_back({ hConn, remoteId, port, now, false, relayed });
}

static void MarkGnsConnectedLocked(steam_gns::HSteamNetConnection hConn, bool relayed, ULONGLONG now)
{
    for (auto& pc : s_pendingGnsConns) {
        if (pc.hConn == hConn) {
            pc.connected = true;
            pc.usingRelay = relayed;
            return;
        }
    }
    for (int i = 0; i < MAX_STEAM_SOCKETS; ++i) {
        SteamSocketSlot& sl = s_slots[i];
        if (sl.inUse && !sl.localClosed && sl.isGns && sl.gnsConn == hConn) {
            sl.connected = true;
            sl.gnsLastState = steam_gns::kConnState_Connected;
            sl.gnsUsingRelay = relayed;
            sl.lastActivityTick = now;
            if (sl.bulkMode && relayed) sl.bulkStats.usingRelay = true;
            WakeSlotLocked(sl);
            return;
        }
    }
}

static void MarkGnsClosedLocked(steam_gns::HSteamNetConnection hConn, int32_t newState,
                                int32_t endReason, const char* endDebug)
{
    for (auto it = s_pendingGnsConns.begin(); it != s_pendingGnsConns.end(); ++it) {
        if (it->hConn == hConn) {
            if (IsGnsReadyLocked()) {
                steam_gns::Sockets_CloseConnection(s_pSteamNetSockets, hConn, 0, nullptr, false);
            }
            s_pendingGnsConns.erase(it);
            return;
        }
    }
    for (int i = 0; i < MAX_STEAM_SOCKETS; ++i) {
        SteamSocketSlot& sl = s_slots[i];
        if (sl.inUse && sl.isGns && sl.gnsConn == hConn) {
            sl.remoteFin = true;
            sl.gnsLastState = newState;
            sl.gnsEndReason = endReason;
            if (endDebug) {
                strncpy_s(sl.gnsEndDebug, sizeof(sl.gnsEndDebug), endDebug, _TRUNCATE);
            }
            if (IsGnsReadyLocked()) {
                steam_gns::Sockets_CloseConnection(s_pSteamNetSockets, hConn, 0, nullptr, false);
            }
            sl.gnsConn = steam_gns::kInvalidConnection;
            WakeSlotLocked(sl);
            return;
        }
    }
}

static void OnGnsConnectionStatusChanged(steam_gns::SteamNetConnectionStatusChangedCallback_t* pInfo)
{
    if (!pInfo) return;
    EnsureLock();
    EnterCriticalSection(&s_lock);
    if (!IsGnsReadyLocked()) {
        LeaveCriticalSection(&s_lock);
        return;
    }
    const steam_gns::HSteamNetConnection hConn = pInfo->m_hConn;
    const int32_t newState = pInfo->m_info.m_eState;
    const uint64_t remoteId = pInfo->m_info.m_identityRemote.GetSteamID64();
    const bool relayed = (pInfo->m_info.m_idPOPRelay != 0u) ||
                         ((pInfo->m_info.m_nFlags & steam_gns::kConnInfoFlag_Relayed) != 0);
    const ULONGLONG now = GetTickCount64();

    if (newState == steam_gns::kConnState_Connecting &&
        pInfo->m_info.m_hListenSocket != steam_gns::kInvalidListenSocket) {
        const unsigned short port = FindGnsListenPortLocked(pInfo->m_info.m_hListenSocket);
        if (port == 0 || steam_gns::Sockets_AcceptConnection(s_pSteamNetSockets, hConn) != steam_gns::kEResultOK) {
            steam_gns::Sockets_CloseConnection(s_pSteamNetSockets, hConn, 0, "accept_reject", false);
        } else {
            EnqueuePendingGnsConnLocked(hConn, remoteId, port, now, relayed);
        }
    } else if (newState == steam_gns::kConnState_Connected) {
        MarkGnsConnectedLocked(hConn, relayed, now);
    } else if (newState == steam_gns::kConnState_ClosedByPeer ||
               newState == steam_gns::kConnState_ProblemDetectedLocally) {
        MarkGnsClosedLocked(hConn, newState, pInfo->m_info.m_eEndReason, pInfo->m_info.m_szEndDebug);
    }
    LeaveCriticalSection(&s_lock);
}

static void RunGnsCallbacksLocked()
{
    if (!IsGnsReadyLocked()) return;
    steam_gns::Sockets_RunCallbacks(s_pSteamNetSockets);
}

static void DrainGnsSlotMessagesLocked(SteamSocketSlot& slot)
{
    if (!slot.inUse || slot.localClosed || !slot.isGns ||
        slot.gnsConn == steam_gns::kInvalidConnection || !IsGnsReadyLocked()) {
        return;
    }
    static constexpr int kMaxMsgsPerBatch = 64;
    static constexpr int kMaxBatchesPerPump = 8;
    static constexpr size_t kMaxMsgBytes = static_cast<size_t>(steam_gns::kMaxRecvMessageSizeBytes);
    steam_gns::SteamNetworkingMessage_t* msgs[kMaxMsgsPerBatch] = {};
    int totalMsgs = 0;
    int batches = 0;
    bool anyReceived = false;
    for (; batches < kMaxBatchesPerPump; ++batches) {
        const size_t used = slot.recvBuf.Size();
        if (used >= kMaxSlotRecvBufBytes) break;
        const size_t freeSpace = kMaxSlotRecvBufBytes - used;
        if (freeSpace < kMaxMsgBytes) break;
        const int safeMaxMsgs = static_cast<int>(
            std::min<size_t>(static_cast<size_t>(kMaxMsgsPerBatch), freeSpace / kMaxMsgBytes));
        const int n = steam_gns::Sockets_ReceiveMessagesOnConnection(
            s_pSteamNetSockets, slot.gnsConn, msgs, safeMaxMsgs);
        if (n <= 0) break;
        totalMsgs += n;
        for (int i = 0; i < n; ++i) {
            steam_gns::SteamNetworkingMessage_t* m = msgs[i];
            if (!m) continue;
            if (m->m_cbSize > 0 && m->m_pData != nullptr) {
                if (!slot.recvBuf.Push(static_cast<const uint8_t*>(m->m_pData),
                                       static_cast<size_t>(m->m_cbSize))) {
                    slot.remoteFin = true;
                } else {
                    slot.lastActivityTick = GetTickCount64();
                    anyReceived = true;
                }
            }
            m->Release();
        }
        if (n < safeMaxMsgs) break;
    }
    if (slot.bulkMode) {
        ++slot.bulkStats.pumpCalls;
        slot.bulkStats.pumpFrames += static_cast<uint32_t>(totalMsgs);
        if (batches >= kMaxBatchesPerPump) ++slot.bulkStats.pumpCapHits;
    }
    if (anyReceived || slot.remoteFin) {
        WakeSlotLocked(slot);
    }
}

static void PumpGnsForSlotLocked(SteamSocketSlot* slot)
{
    if (!IsGnsReadyLocked()) return;
    RunGnsCallbacksLocked();
    if (slot && slot->inUse && !slot->localClosed && slot->isGns) {
        DrainGnsSlotMessagesLocked(*slot);
    }
}

static void PumpNonBulkGnsLocked()
{
    if (!IsGnsReadyLocked()) return;
    RunGnsCallbacksLocked();
    for (int i = 0; i < MAX_STEAM_SOCKETS; ++i) {
        if (s_slots[i].inUse && !s_slots[i].localClosed && s_slots[i].isGns && !s_slots[i].bulkMode) {
            DrainGnsSlotMessagesLocked(s_slots[i]);
        }
    }
}

static bool IsGnsConnDead(int32_t state)
{
    return state == steam_gns::kConnState_None ||
           state == steam_gns::kConnState_ClosedByPeer ||
           state == steam_gns::kConnState_ProblemDetectedLocally;
}

static bool IsGnsRelayedInfo(const steam_gns::SteamNetConnectionInfo_t& info)
{
    return (info.m_idPOPRelay != 0u) || ((info.m_nFlags & steam_gns::kConnInfoFlag_Relayed) != 0);
}

static void ReadGnsConnectionDescLocked(steam_gns::HSteamNetConnection hConn, char* outDesc, size_t outCap)
{
    if (!outDesc || outCap == 0) return;
    outDesc[0] = '\0';
    if (hConn == steam_gns::kInvalidConnection || !IsGnsReadyLocked()) return;
    steam_gns::SteamNetConnectionInfo_t info = {};
    if (steam_gns::Sockets_GetConnectionInfo(s_pSteamNetSockets, hConn, &info)) {
        strncpy_s(outDesc, outCap, info.m_szConnectionDescription, _TRUNCATE);
    }
}

static void RefreshGnsRelayFlagLocked(SteamSocketSlot& slot)
{
    if (!slot.isGns || slot.gnsConn == steam_gns::kInvalidConnection || !IsGnsReadyLocked()) {
        return;
    }
    steam_gns::SteamNetConnectionInfo_t info = {};
    if (steam_gns::Sockets_GetConnectionInfo(s_pSteamNetSockets, slot.gnsConn, &info)) {
        slot.gnsUsingRelay = IsGnsRelayedInfo(info);
        if (slot.bulkMode) {
            slot.bulkStats.usingRelay = slot.gnsUsingRelay;
        }
    }
}

static bool IsGnsRemoteGoneLocked(const SteamSocketSlot& slot)
{
    if (slot.remoteFin) return true;
    if (slot.gnsConn == steam_gns::kInvalidConnection) return true;
    if (!IsGnsReadyLocked()) return false;
    steam_gns::SteamNetConnectionInfo_t info = {};
    if (!steam_gns::Sockets_GetConnectionInfo(s_pSteamNetSockets, slot.gnsConn, &info)) {
        return true;
    }
    return IsGnsConnDead(info.m_eState);
}

static void CloseGnsSlotHandleLocked(SteamSocketSlot& slot, bool allowLinger)
{
    if (!slot.isGns || slot.gnsConn == steam_gns::kInvalidConnection) return;
    if (IsGnsReadyLocked()) {
        const bool linger = allowLinger && !slot.remoteFin;
        steam_gns::Sockets_CloseConnection(s_pSteamNetSockets, slot.gnsConn, 0, "local_close", linger);
    }
    slot.gnsConn = steam_gns::kInvalidConnection;
}

static bool DecodeSteamSocket(SOCKET s, int* outIdx, uint32_t* outGen)
{
    if (!SteamP2P_IsSteamSocket(s)) return false;
    const uint64_t raw = static_cast<uint64_t>(s);
    const int idx = static_cast<int>(raw & 0xFFFFULL);
    const uint32_t gen = static_cast<uint32_t>((raw >> 16) & 0xFFFFFFULL);
    if (idx < 0 || idx >= MAX_STEAM_SOCKETS || gen == 0u) return false;
    if (outIdx) *outIdx = idx;
    if (outGen) *outGen = gen;
    return true;
}

static SOCKET MakeSteamSocket(int idx, uint32_t gen)
{
    return static_cast<SOCKET>(
        STEAM_SOCKET_TAG |
        (static_cast<uint64_t>(gen & 0xFFFFFFu) << 16) |
        static_cast<uint64_t>(idx & 0xFFFF));
}

static SteamSocketSlot* ResolveSlotLocked(SOCKET s)
{
    int idx = -1;
    uint32_t expectedGen = 0u;
    if (!DecodeSteamSocket(s, &idx, &expectedGen)) return nullptr;
    SteamSocketSlot& slot = s_slots[idx];
    if (!slot.inUse || slot.gen != expectedGen) return nullptr;
    return &slot;
}

bool SteamP2P_IsGnsSocket(SOCKET s)
{
    if (!DecodeSteamSocket(s, nullptr, nullptr)) return false;
    EnsureLock();
    EnterCriticalSection(&s_lock);
    const SteamSocketSlot* slot = ResolveSlotLocked(s);
    const bool isGns = (slot != nullptr && !slot->localClosed && slot->isGns);
    LeaveCriticalSection(&s_lock);
    return isGns;
}

static int AllocateSteamSlotLocked(uint64_t remoteSteamId, unsigned short port,
                                   uint32_t connId, DWORD ioTimeoutMs,
                                   bool connected, bool releaseRecvBuf)
{
    for (int i = 0; i < MAX_STEAM_SOCKETS; ++i) {
        if (!s_slots[i].inUse) {
            SteamSocketSlot& slot = s_slots[i];
            uint32_t nextGen = (slot.gen + 1u) & 0xFFFFFFu;
            if (nextGen == 0u) nextGen = 1u;
            slot.gen = nextGen;
            slot.inUse = true;
            slot.connected = connected;
            slot.remoteFin = false;
            slot.localClosed = false;
            slot.bulkMode = false;
            slot.lowLatency = (port == static_cast<unsigned short>(LOCKSTEP_PORT));
            slot.isGns = false;
            slot.gnsUsingRelay = false;
            slot.gnsConn = steam_gns::kInvalidConnection;
            slot.gnsLastState = -1;
            slot.gnsEndReason = 0;
            slot.gnsEndDebug[0] = '\0';
            slot.bulkStats = {};
            slot.remoteSteamId = remoteSteamId;
            slot.port = port;
            slot.connId = connId;
            slot.ioTimeoutMs = ioTimeoutMs;
            slot.lastActivityTick = GetTickCount64();
            EnsureSlotCvLocked(slot);
            if (releaseRecvBuf) {
                slot.recvBuf.Release();
            } else {
                slot.recvBuf.Clear();
            }
            SyncHighResTimerLocked();
            return i;
        }
    }
    return -1;
}

static bool BuildFrameIntoTlsSendScratch(unsigned short port, uint8_t type,
                                         uint32_t connId, const void* payload,
                                         uint32_t payloadLen, size_t* outTotalLen)
{
    const size_t totalLen = sizeof(P2PFrameHeader) + static_cast<size_t>(payloadLen);
    if (totalLen > static_cast<size_t>(UINT32_MAX)) return false;
    if (payloadLen > 0 && !payload) return false;
    std::vector<uint8_t>& sendScratch = GetTlsSendScratch();
    if (sendScratch.size() < totalLen) {
        sendScratch.resize(totalLen);
    }
    P2PFrameHeader* hdr = reinterpret_cast<P2PFrameHeader*>(sendScratch.data());
    hdr->magic = P2P_FRAME_MAGIC;
    hdr->type = type;
    hdr->port = port;
    hdr->connId = connId;
    hdr->payloadLen = payloadLen;
    if (payloadLen > 0) {
        memcpy(sendScratch.data() + sizeof(P2PFrameHeader), payload, payloadLen);
    }
    if (outTotalLen) *outTotalLen = totalLen;
    return true;
}

static bool SendFrameWithKindLocked(uint64_t remoteSteamId, unsigned short port, uint8_t type,
                                    uint32_t connId, const void* payload, uint32_t payloadLen, int sendType)
{
    if (s_shuttingDown || !s_available || !s_pSteamNetworking) return false;
    if (!VerifyActiveSteamModuleLocked() || !pISteamNetworking_SendP2PPacket) {
        return false;
    }
    size_t totalLen = 0;
    if (!BuildFrameIntoTlsSendScratch(port, type, connId, payload, payloadLen, &totalLen)) {
        return false;
    }
    return pISteamNetworking_SendP2PPacket(
        s_pSteamNetworking,
        remoteSteamId,
        GetTlsSendScratch().data(),
        static_cast<uint32_t>(totalLen),
        sendType,
        static_cast<int>(port));
}

static bool SendFrameLocked(uint64_t remoteSteamId, unsigned short port, uint8_t type,
                            uint32_t connId, const void* payload, uint32_t payloadLen)
{
    return SendFrameWithKindLocked(remoteSteamId, port, type, connId, payload, payloadLen, k_EP2PSendReliable);
}

static bool SendUnreliableFrameLocked(uint64_t remoteSteamId, unsigned short port, uint8_t type,
                                      uint32_t connId, const void* payload, uint32_t payloadLen)
{
    return SendFrameWithKindLocked(remoteSteamId, port, type, connId, payload, payloadLen, k_EP2PSendUnreliable);
}

static void PruneStalePendingSynsLocked(ULONGLONG now, unsigned short portFilter)
{
    for (auto it = s_pendingSyns.begin(); it != s_pendingSyns.end(); ) {
        if ((portFilter == 0 || it->port == portFilter) && (now - it->receivedTick) > 2000ULL) {
            it = s_pendingSyns.erase(it);
        } else {
            ++it;
        }
    }
}

static void HandleSynFrameLocked(uint64_t sender, const P2PFrameHeader* hdr, ULONGLONG now)
{
    for (int i = 0; i < MAX_STEAM_SOCKETS; ++i) {
        if (s_slots[i].inUse && !s_slots[i].localClosed &&
            s_slots[i].remoteSteamId == sender &&
            s_slots[i].port == hdr->port &&
            s_slots[i].connId == hdr->connId) {
            SendFrameLocked(sender, hdr->port, P2P_FRAME_SYN_ACK, hdr->connId, nullptr, 0);
            return;
        }
    }
    for (auto& syn : s_pendingSyns) {
        if (syn.remoteSteamId == sender && syn.port == hdr->port && syn.connId == hdr->connId) {
            syn.receivedTick = now;
            return;
        }
    }
    if (s_pendingSyns.size() >= kMaxPendingSyns) {
        s_pendingSyns.pop_front();
    }
    PendingSyn syn = { sender, hdr->port, hdr->connId, now };
    s_pendingSyns.push_back(syn);
}

static void HandleSlotFrameLocked(uint64_t sender, const P2PFrameHeader* hdr,
                                  const uint8_t* payload, ULONGLONG now)
{
    if (hdr->type == P2P_FRAME_FIN) {
        for (auto it = s_pendingSyns.begin(); it != s_pendingSyns.end(); ) {
            if (it->remoteSteamId == sender && it->port == hdr->port && it->connId == hdr->connId) {
                it = s_pendingSyns.erase(it);
            } else {
                ++it;
            }
        }
    }

    for (int i = 0; i < MAX_STEAM_SOCKETS; ++i) {
        SteamSocketSlot& slot = s_slots[i];
        if (!slot.inUse || slot.localClosed) continue;
        if (slot.remoteSteamId != sender || slot.port != hdr->port || slot.connId != hdr->connId) continue;

        slot.lastActivityTick = now;
        bool shouldWake = false;
        if (hdr->type == P2P_FRAME_SYN_ACK) {
            slot.connected = true;
            shouldWake = true;
        } else if (hdr->type == P2P_FRAME_DATA) {
            if (hdr->payloadLen > 0) {
                if (!slot.recvBuf.Push(payload, hdr->payloadLen)) {
                    Logf("republicmp  STEAM_P2P: recvBuf overflow (>%zu bytes) on channel %u, closing slot",
                         kMaxSlotRecvBufBytes, (unsigned)slot.port);
                    slot.remoteFin = true;
                }
                shouldWake = true;
            }
        } else if (hdr->type == P2P_FRAME_FIN) {
            slot.remoteFin = true;
            shouldWake = true;
        }
        if (shouldWake) {
            WakeSlotLocked(slot);
        }
        break;
    }
}

static uint8_t* AcquireTlsRecvScratch(uint32_t needed)
{
    if (needed == 0) return nullptr;
    std::vector<uint8_t>& recvScratch = GetTlsRecvScratch();
    if (recvScratch.size() < needed) {
        recvScratch.resize(needed);
    }
    return recvScratch.data();
}

static bool DispatchHeaderAndPayloadLocked(uint64_t sender, const P2PFrameHeader* hdr,
                                           const uint8_t* payload, ULONGLONG now)
{
    if (hdr->type == P2P_FRAME_HOST_PING) {
        FriendHostProbe* fp = FindOrCreateHostProbeLocked(sender);
        if (fp) {
            fp->probedUs = true;
            fp->lastProbedUsTick = now;
        }
        const uint8_t pongPayload[3] = {
            static_cast<uint8_t>(s_isHostingOpen ? 1u : 0u),
            s_hostingCurPlayers,
            s_hostingMaxPlayers
        };
        SendUnreliableFrameLocked(sender, hdr->port, P2P_FRAME_HOST_PONG, 0,
                                  pongPayload, sizeof(pongPayload));
        return s_available;
    }

    if (hdr->type == P2P_FRAME_HOST_PONG) {
        const bool isOpen = (hdr->payloadLen >= 1 && payload != nullptr && payload[0] != 0);
        const bool hasPlayers = (hdr->payloadLen >= 3 && payload != nullptr);
        const uint8_t curP = hasPlayers ? payload[1] : 0u;
        const uint8_t maxP = hasPlayers ? payload[2] : 0u;
        FriendHostProbe* fp = FindOrCreateHostProbeLocked(sender);
        if (fp) {
            if (!fp->hasPong || fp->isOpen != isOpen ||
                fp->hasPongPlayers != hasPlayers ||
                fp->pongCurPlayers != curP || fp->pongMaxPlayers != maxP) {
                s_hostProbeDirty = true;
            }
            fp->hasPong = true;
            fp->isOpen = isOpen;
            fp->hasPongPlayers = hasPlayers;
            fp->pongCurPlayers = curP;
            fp->pongMaxPlayers = maxP;
            fp->lastPongRecvTick = now;
        }
        return true;
    }

    if (hdr->type == P2P_FRAME_SYN) {
        HandleSynFrameLocked(sender, hdr, now);
        return s_available;
    }

    HandleSlotFrameLocked(sender, hdr, payload, now);
    return true;
}

static bool DispatchDecodedFrameLocked(uint64_t sender, const uint8_t* buf, uint32_t readBytes, ULONGLONG now)
{
    if (!buf || readBytes < sizeof(P2PFrameHeader)) return true;
    const P2PFrameHeader* hdr = reinterpret_cast<const P2PFrameHeader*>(buf);
    if (hdr->magic != P2P_FRAME_MAGIC) return true;
    if (static_cast<size_t>(sizeof(P2PFrameHeader)) + static_cast<size_t>(hdr->payloadLen) > static_cast<size_t>(readBytes)) {
        return true;
    }
    return DispatchHeaderAndPayloadLocked(sender, hdr, buf + sizeof(P2PFrameHeader), now);
}

static bool ChannelHasBulkSlotLocked(int channel)
{
    if (channel == LOCKSTEP_PORT) return false;
    for (int i = 0; i < MAX_STEAM_SOCKETS; ++i) {
        if (s_slots[i].inUse && !s_slots[i].localClosed && s_slots[i].bulkMode &&
            !s_slots[i].lowLatency &&
            static_cast<int>(s_slots[i].port) == channel) {
            return true;
        }
    }
    return false;
}

static void TakeBulkSummaryLocked(SteamSocketSlot& slot, SteamBulkSummaryEmit* out)
{
    if (!slot.bulkMode) return;
    RefreshGnsRelayFlagLocked(slot);
    slot.bulkMode = false;
    if (out != nullptr && slot.bulkStats.active) {
        out->emit = true;
        out->port = slot.port;
        out->stats = slot.bulkStats;
    }
    slot.bulkStats = {};
}

static void LogBulkSummary(const SteamBulkSummaryEmit& s)
{
    if (!s.emit) return;
    Logf("republicmp  [NET_BULK] steam_p2p_summary ch=%u relay=%d bufFrames=%u nonBufFrames=%u smallAckFrames=%u bpWaits=%u(%llums) peakSendQ=%d pumpCalls=%u pumpFrames=%u pumpCapHits=%u oversizedDrops=%u mode=%s pingMs=%d rateKbps=%d",
         static_cast<unsigned>(s.port),
         s.stats.usingRelay ? 1 : 0,
         s.stats.bufFrames,
         s.stats.nonBufFrames,
         s.stats.smallAckFrames,
         s.stats.bpWaits,
         static_cast<unsigned long long>(s.stats.bpWaitMs),
         static_cast<int>(s.stats.peakSendQ),
         s.stats.pumpCalls,
         s.stats.pumpFrames,
         s.stats.pumpCapHits,
         s.stats.oversizedDrops,
         s.stats.isGns ? "gns" : "legacy",
         static_cast<int>(s.stats.lastPingMs),
         static_cast<int>(s.stats.lastOutRateBps / 1024));
}

static void PumpChannelLocked(int channel)
{
    if (s_shuttingDown || !s_available || !s_pSteamNetworking) return;
    if (!VerifyActiveSteamModuleLocked() || !pISteamNetworking_IsP2PPacketAvailable || !pISteamNetworking_ReadP2PPacket) {
        return;
    }
    const bool isBulkCh = ChannelHasBulkSlotLocked(channel);
    const int maxFrames = isBulkCh ? kMaxPumpFramesBulk : kMaxPumpFramesPerCall;
    uint32_t msgSize = 0;
    int pumped = 0;
    bool sawOversized = false;
    for (;
         pumped < maxFrames && pISteamNetworking_IsP2PPacketAvailable(s_pSteamNetworking, &msgSize, channel);
         ++pumped) {
        if (msgSize == 0 || msgSize > (1024u * 1024u)) {
            sawOversized = true;
            uint32_t discardCap = (msgSize == 0) ? 1u : std::min<uint32_t>(msgSize, kMaxDiscardScratchBytes);
            uint8_t* discard = AcquireTlsRecvScratch(discardCap);
            uint32_t readBytes = 0;
            uint64_t sender = 0;
            if (discard) {
                pISteamNetworking_ReadP2PPacket(s_pSteamNetworking, discard, discardCap, &readBytes, &sender, channel);
            }
            break;
        }
        uint8_t* buf = AcquireTlsRecvScratch(msgSize);
        if (!buf) break;
        uint32_t readBytes = 0;
        uint64_t sender = 0;
        if (!pISteamNetworking_ReadP2PPacket(s_pSteamNetworking, buf, msgSize, &readBytes, &sender, channel)) {
            break;
        }
        if (readBytes > msgSize) continue;
        if (!DispatchDecodedFrameLocked(sender, buf, readBytes, GetTickCount64())) {
            break;
        }
    }
    if (isBulkCh) {
        for (int i = 0; i < MAX_STEAM_SOCKETS; ++i) {
            SteamSocketSlot& sl = s_slots[i];
            if (sl.inUse && !sl.localClosed && sl.bulkMode && static_cast<int>(sl.port) == channel) {
                ++sl.bulkStats.pumpCalls;
                sl.bulkStats.pumpFrames += static_cast<uint32_t>(pumped);
                if (pumped >= maxFrames) ++sl.bulkStats.pumpCapHits;
                if (sawOversized) ++sl.bulkStats.oversizedDrops;
            }
        }
    }
    PruneStalePendingSynsLocked(GetTickCount64(), 0);
}

static bool HasOtherActiveLegacySlotLocked(uint64_t remoteId, const SteamSocketSlot* excludeSlot)
{
    for (int i = 0; i < MAX_STEAM_SOCKETS; ++i) {
        const SteamSocketSlot& sl = s_slots[i];
        if (&sl == excludeSlot) continue;
        if (sl.inUse && !sl.localClosed && !sl.isGns && sl.remoteSteamId == remoteId) {
            return true;
        }
    }
    return false;
}

static void RecordLegacySessionConnectFailLocked(uint64_t remoteId, bool* outHasActiveLegacySlot)
{
    const bool hasActive = HasOtherActiveLegacySlotLocked(remoteId, nullptr);
    if (outHasActiveLegacySlot) {
        *outHasActiveLegacySlot = hasActive;
    }
    if (remoteId != 0 && !hasActive) {
        FriendHostProbe* fp = FindOrCreateHostProbeLocked(remoteId);
        if (fp) {
            fp->lastFailTick = GetTickCount64();
        }
    }
}

static bool ScanActiveSlotsLocked(bool* outLegacy, bool* outNonBulkGns)
{
    bool any = false;
    bool legacy = false;
    bool nonBulkGns = false;
    for (int i = 0; i < MAX_STEAM_SOCKETS; ++i) {
        const SteamSocketSlot& sl = s_slots[i];
        if (!sl.inUse || sl.localClosed) continue;
        any = true;
        if (!sl.isGns) legacy = true;
        else if (!sl.bulkMode) nonBulkGns = true;
    }
    if (outLegacy) *outLegacy = legacy;
    if (outNonBulkGns) *outNonBulkGns = nonBulkGns;
    return any;
}

static void ClearAllSlotBulkModesLocked()
{
    for (int i = 0; i < MAX_STEAM_SOCKETS; ++i) {
        s_slots[i].bulkMode = false;
        s_slots[i].bulkStats = {};
    }
}

static void PumpAllLocked()
{
    if (!s_available) return;
    for (int ch : s_activeChannels) {
        PumpChannelLocked(ch);
    }
}

static void TickHostingPresenceSyncLocked(ULONGLONG now, bool activeSocket)
{
    static ULONGLONG s_lastPresenceSyncTick = 0;
    const ULONGLONG intervalMs = (activeSocket && !s_hostingPresenceDirty) ? 15000ULL : 3000ULL;
    if (s_hostingPresenceDirty ||
        (s_isHostingOpen && (s_lastPresenceSyncTick == 0 || (now - s_lastPresenceSyncTick) >= intervalMs))) {
        s_hostingPresenceDirty = false;
        s_lastPresenceSyncTick = now;
        SyncHostingPresenceLocked(s_isHostingOpen);
    }
}

void SteamP2P_FrameTick()
{
    LatchSteamMainThreadIfUnset();
    EnsureLock();
    EnterCriticalSection(&s_lock);
    if (IsSteamMainThread()) {
        (void)DrainPendingCallbackUnregisterLocked();
    }
    LeaveCriticalSection(&s_lock);
    const bool legacyAvail = SteamP2P_IsAvailable();
    if (!legacyAvail && !s_gnsMockMode) return;
    EnsureLock();
    EnterCriticalSection(&s_lock);
    const bool legacyReady = legacyAvail && VerifyActiveSteamModuleLocked() && IsSteamP2PReadyLocked();
    const bool gnsReady = IsGnsReadyLocked();
    if (!legacyReady && !gnsReady) {
        LeaveCriticalSection(&s_lock);
        return;
    }
    const ULONGLONG now = GetTickCount64();
    bool hasLegacySock = false;
    bool hasNonBulkGnsSlot = false;
    const bool activeSocket = ScanActiveSlotsLocked(&hasLegacySock, &hasNonBulkGnsSlot);
    SyncHighResTimerLocked();
    if (!activeSocket) {
        static ULONGLONG s_lastIdlePumpTick = 0;
        if (s_lastIdlePumpTick != 0 && (now - s_lastIdlePumpTick) < 50) {
            PruneStalePendingSynsLocked(now, 0);
            PruneStalePendingGnsConnsLocked(now, 0);
            LeaveCriticalSection(&s_lock);
            return;
        }
        s_lastIdlePumpTick = now;
        if (legacyReady) {
            pSteamAPI_RunCallbacks();
            TickHostingPresenceSyncLocked(now, false);
            PumpChannelLocked(5555);
            if (s_isHostingOpen) {
                PumpChannelLocked(5556);
            }
        }
        if (gnsReady) {
            RunGnsCallbacksLocked();
        }
        PruneStalePendingSynsLocked(now, 0);
        PruneStalePendingGnsConnsLocked(now, 0);
        LeaveCriticalSection(&s_lock);
        return;
    }
    const bool hasNonBulkGns = gnsReady && hasNonBulkGnsSlot;
    static ULONGLONG s_lastGnsModeBgPumpTick = 0;
    const bool runBgPump = (s_lastGnsModeBgPumpTick == 0 || (now - s_lastGnsModeBgPumpTick) >= 100ULL);
    if (runBgPump) {
        s_lastGnsModeBgPumpTick = now;
    }
    if (legacyReady) {
        if (hasLegacySock) {
            pSteamAPI_RunCallbacks();
            TickHostingPresenceSyncLocked(now, true);
            PumpAllLocked();
        } else if (runBgPump) {
            pSteamAPI_RunCallbacks();
            TickHostingPresenceSyncLocked(now, true);
            PumpChannelLocked(5555);
            if (s_isHostingOpen) {
                PumpChannelLocked(SAVE_SYNC_PORT);
            }
        }
    }
    if (gnsReady) {
        if (hasNonBulkGns) {
            PumpNonBulkGnsLocked();
        } else if (runBgPump) {
            RunGnsCallbacksLocked();
        }
    }
    if (runBgPump) {
        PruneStalePendingSynsLocked(now, 0);
        PruneStalePendingGnsConnsLocked(now, 0);
    }
    LeaveCriticalSection(&s_lock);
}

void SteamP2P_PrepareAccept(unsigned short port)
{
    const bool legacyAvail = SteamP2P_IsAvailable();
    if (!legacyAvail && !s_gnsMockMode) return;
    EnsureLock();
    EnterCriticalSection(&s_lock);
    const bool gnsReady = IsGnsReadyLocked();
    if (gnsReady) {
        EnsureGnsListenSocketLocked(port);
        RunGnsCallbacksLocked();
        PruneStalePendingGnsConnsLocked(GetTickCount64(), port);
    }
    if (legacyAvail && VerifyActiveSteamModuleLocked() && IsSteamP2PReadyLocked()) {
        pSteamAPI_RunCallbacks();
        PumpChannelLocked((int)port);
        // Prune stale SYNs older than 2s on this port (active clients re-send SYN every 400ms)
        PruneStalePendingSynsLocked(GetTickCount64(), port);
    }
    LeaveCriticalSection(&s_lock);
}

SOCKET SteamP2P_TryAcceptOne(unsigned short port, DWORD ioTimeoutMs)
{
    const bool legacyAvail = SteamP2P_IsAvailable();
    if (!legacyAvail && !s_gnsMockMode) return INVALID_SOCKET;
    SOCKET result = INVALID_SOCKET;

    EnsureLock();
    EnterCriticalSection(&s_lock);
    const bool gnsReady = IsGnsReadyLocked();
    if (gnsReady) {
        EnsureGnsListenSocketLocked(port);
        RunGnsCallbacksLocked();
        PruneStalePendingGnsConnsLocked(GetTickCount64(), port);
        for (auto it = s_pendingGnsConns.begin(); it != s_pendingGnsConns.end(); ++it) {
            if (it->port != port) continue;
            PendingGnsConn pc = *it;
            s_pendingGnsConns.erase(it);
            const int slotIdx = AllocateSteamSlotLocked(
                pc.remoteSteamId, port, pc.hConn, ioTimeoutMs, true, false);
            if (slotIdx < 0) {
                steam_gns::Sockets_CloseConnection(s_pSteamNetSockets, pc.hConn, 0, "slots_full", false);
                break;
            }
            SteamSocketSlot& slot = s_slots[slotIdx];
            slot.isGns = true;
            slot.gnsConn = pc.hConn;
            slot.gnsUsingRelay = pc.usingRelay;
            RefreshGnsRelayFlagLocked(slot);
            const bool acceptedRelay = slot.gnsUsingRelay;
            char desc[128] = {};
            ReadGnsConnectionDescLocked(slot.gnsConn, desc, sizeof(desc));
            result = MakeSteamSocket(slotIdx, slot.gen);
            LeaveCriticalSection(&s_lock);
            Logf("republicmp  STEAM_P2P: accepted GNS client SteamID %llu on channel %u (hConn=%u, relay=%d, desc='%s')",
                 (unsigned long long)pc.remoteSteamId, (unsigned)port,
                 (unsigned)pc.hConn, acceptedRelay ? 1 : 0, desc);
            return result;
        }
    }

    if (!legacyAvail || !VerifyActiveSteamModuleLocked() || !IsSteamP2PReadyLocked()) {
        LeaveCriticalSection(&s_lock);
        return INVALID_SOCKET;
    }
    PumpChannelLocked((int)port);
    if (!IsSteamP2PReadyLocked()) {
        LeaveCriticalSection(&s_lock);
        return INVALID_SOCKET;
    }

    PruneStalePendingSynsLocked(GetTickCount64(), port);

    for (auto it = s_pendingSyns.begin(); it != s_pendingSyns.end(); ++it) {
        if (it->port != port) continue;
        PendingSyn syn = *it;
        s_pendingSyns.erase(it);

        const int slotIdx = AllocateSteamSlotLocked(
            syn.remoteSteamId, port, syn.connId, ioTimeoutMs, true, false);
        if (slotIdx < 0) break;

        pISteamNetworking_AcceptP2PSessionWithUser(s_pSteamNetworking, syn.remoteSteamId);
        SendFrameLocked(syn.remoteSteamId, port, P2P_FRAME_SYN_ACK, syn.connId, nullptr, 0);

        result = MakeSteamSocket(slotIdx, s_slots[slotIdx].gen);
        Logf("republicmp  STEAM_P2P: accepted client SteamID %llu on channel %u (connId=%08X)",
             (unsigned long long)syn.remoteSteamId, (unsigned)port, syn.connId);
        break;
    }

    LeaveCriticalSection(&s_lock);
    return result;
}

struct SteamP2PConnectResultInfo {
    int32_t gnsState;
    int32_t endReason;
    bool relay;
    bool ok;
};

static void LogSteamP2PConnectResult(uint64_t remoteSteamId, unsigned short port,
                                     const char* path, const SteamP2PConnectResultInfo& info,
                                     ULONGLONG elapsedMs)
{
    Logf("republicmp  [STEAM_P2P] connect_result target=steam:%llu port=%u path=%s gnsState=%d endReason=%d ms=%llu relay=%d ok=%d",
         (unsigned long long)remoteSteamId,
         static_cast<unsigned>(port),
         path ? path : "unknown",
         static_cast<int>(info.gnsState),
         static_cast<int>(info.endReason),
         static_cast<unsigned long long>(elapsedMs),
         info.relay ? 1 : 0,
         info.ok ? 1 : 0);
}

static void WaitSlotDataCvMs(SOCKET s, DWORD waitMs, bool stopIfConnected)
{
    if (waitMs == 0) return;
    EnterCriticalSection(&s_lock);
    SteamSocketSlot* slot = ResolveSlotLocked(s);
    if (slot && !slot->localClosed && !slot->remoteFin && (!stopIfConnected || !slot->connected)) {
        EnsureSlotCvLocked(*slot);
        SleepConditionVariableCS(&slot->slotCv, &s_lock, waitMs);
    }
    LeaveCriticalSection(&s_lock);
}

static DWORD ComputeAdaptivePollWaitMs(int emptyPolls, bool isBulk, bool hasTransport, DWORD maxMs)
{
    if (maxMs == 0) return 0;
    if (!hasTransport) return maxMs;
    DWORD step = 1u;
    if (isBulk) {
        step = (emptyPolls < 3) ? 1u : ((emptyPolls < 8) ? 2u : 4u);
    } else {
        step = (emptyPolls < 2) ? 1u : ((emptyPolls < 6) ? 4u : 8u);
    }
    return (step < maxMs) ? step : maxMs;
}

static SOCKET ConnectGns(uint64_t remoteSteamId, unsigned short port,
                         DWORD connectTimeoutMs, DWORD ioTimeoutMs,
                         volatile bool* cancelFlag, bool* outRemoteReject = nullptr,
                         SteamP2PConnectResultInfo* outInfo = nullptr)
{
    if (outRemoteReject) *outRemoteReject = false;
    if (outInfo) *outInfo = { -1, 0, false, false };
    EnsureLock();
    EnterCriticalSection(&s_lock);
    if (!IsGnsReadyLocked()) {
        LeaveCriticalSection(&s_lock);
        return INVALID_SOCKET;
    }
    const int slotIdx = AllocateSteamSlotLocked(remoteSteamId, port, 0u, ioTimeoutMs, false, false);
    if (slotIdx < 0) {
        LeaveCriticalSection(&s_lock);
        return INVALID_SOCKET;
    }
    steam_gns::SteamNetworkingIdentity remoteId = {};
    remoteId.SetSteamID64(remoteSteamId);
    const steam_gns::HSteamNetConnection hConn =
        steam_gns::Sockets_ConnectP2P(s_pSteamNetSockets, remoteId, static_cast<int>(port), 0, nullptr);
    if (hConn == steam_gns::kInvalidConnection) {
        s_slots[slotIdx].inUse = false;
        SyncHighResTimerLocked();
        LeaveCriticalSection(&s_lock);
        return INVALID_SOCKET;
    }
    SteamSocketSlot& slot = s_slots[slotIdx];
    slot.isGns = true;
    slot.gnsConn = hConn;
    slot.gnsLastState = steam_gns::kConnState_Connecting;
    slot.connId = hConn;
    const SOCKET sock = MakeSteamSocket(slotIdx, slot.gen);
    LeaveCriticalSection(&s_lock);

    Logf("republicmp  STEAM_P2P: connecting GNS to SteamID %llu on channel %u (hConn=%u, timeout=%u ms)...",
         (unsigned long long)remoteSteamId, (unsigned)port, (unsigned)hConn, connectTimeoutMs);

    const ULONGLONG startTick = GetTickCount64();
    int32_t lastState = steam_gns::kConnState_Connecting;
    int32_t lastEndReason = 0;
    bool lastRelayed = false;
    for (;;) {
        if (cancelFlag != nullptr && *cancelFlag) {
            if (outInfo) *outInfo = { lastState, lastEndReason, lastRelayed, false };
            SteamP2P_CloseSocket(sock);
            return INVALID_SOCKET;
        }
        EnterCriticalSection(&s_lock);
        RunGnsCallbacksLocked();
        SteamSocketSlot* activeSlot = ResolveSlotLocked(sock);
        bool connected = (activeSlot != nullptr) ? activeSlot->connected : false;
        bool closed = !activeSlot || activeSlot->localClosed || activeSlot->remoteFin;
        bool relayed = (activeSlot != nullptr) ? activeSlot->gnsUsingRelay : false;
        int32_t pingMs = 0;
        int32_t gnsState = (activeSlot != nullptr) ? activeSlot->gnsLastState : -1;
        int32_t endReason = (activeSlot != nullptr) ? activeSlot->gnsEndReason : 0;
        char endDebug[128] = {};
        char desc[128] = {};
        if (activeSlot && activeSlot->gnsEndDebug[0]) {
            strncpy_s(endDebug, sizeof(endDebug), activeSlot->gnsEndDebug, _TRUNCATE);
        }
        if (activeSlot && !closed && activeSlot->gnsConn != steam_gns::kInvalidConnection && IsGnsReadyLocked()) {
            steam_gns::SteamNetConnectionInfo_t info = {};
            if (steam_gns::Sockets_GetConnectionInfo(s_pSteamNetSockets, activeSlot->gnsConn, &info)) {
                gnsState = info.m_eState;
                activeSlot->gnsLastState = gnsState;
                if (info.m_eState == steam_gns::kConnState_Connected) {
                    activeSlot->connected = true;
                    connected = true;
                    relayed = IsGnsRelayedInfo(info);
                    activeSlot->gnsUsingRelay = relayed;
                } else if (IsGnsConnDead(info.m_eState)) {
                    closed = true;
                    endReason = info.m_eEndReason;
                    activeSlot->gnsEndReason = endReason;
                    strncpy_s(endDebug, sizeof(endDebug), info.m_szEndDebug, _TRUNCATE);
                }
                strncpy_s(desc, sizeof(desc), info.m_szConnectionDescription, _TRUNCATE);
            }
            if (connected) {
                steam_gns::SteamNetConnectionRealTimeStatus_t rt = {};
                if (steam_gns::Sockets_GetConnectionRealTimeStatus(s_pSteamNetSockets, activeSlot->gnsConn, &rt, 0, nullptr) == steam_gns::kEResultOK) {
                    pingMs = rt.m_nPing;
                }
            }
        }
        LeaveCriticalSection(&s_lock);
        lastState = gnsState;
        lastEndReason = endReason;
        lastRelayed = relayed;

        if (connected) {
            if (outInfo) *outInfo = { gnsState, 0, relayed, true };
            Logf("republicmp  STEAM_P2P: connected GNS to SteamID %llu on channel %u (hConn=%u, relay=%d, ping=%dms, desc='%s')",
                 (unsigned long long)remoteSteamId, (unsigned)port, (unsigned)hConn,
                 relayed ? 1 : 0, (int)pingMs, desc);
            return sock;
        }
        if (closed) {
            if (outInfo) *outInfo = { gnsState, endReason, relayed, false };
            Logf("republicmp  STEAM_P2P: GNS connect closed on channel %u (endReason=%d, debug='%s')",
                 (unsigned)port, (int)endReason, endDebug);
            if (outRemoteReject) *outRemoteReject = true;
            SteamP2P_CloseSocket(sock);
            return INVALID_SOCKET;
        }
        if (connectTimeoutMs != 0 && (GetTickCount64() - startTick) >= connectTimeoutMs) {
            if (outInfo) *outInfo = { gnsState, endReason, relayed, false };
            Logf("republicmp  STEAM_P2P: GNS connect timeout after %u ms on channel %u",
                 connectTimeoutMs, (unsigned)port);
            SteamP2P_CloseSocket(sock);
            return INVALID_SOCKET;
        }
        WaitSlotDataCvMs(sock, 10u, true);
    }
}

static SOCKET ConnectLegacy(uint64_t remoteSteamId, unsigned short port,
                            DWORD connectTimeoutMs, DWORD ioTimeoutMs,
                            volatile bool* cancelFlag,
                            SteamP2PConnectResultInfo* outInfo = nullptr)
{
    if (outInfo) {
        outInfo->relay = false;
        outInfo->ok = false;
    }
    if (!SteamP2P_IsAvailable() || !remoteSteamId) return INVALID_SOCKET;

    EnsureLock();
    EnterCriticalSection(&s_lock);
    if (!VerifyActiveSteamModuleLocked() || !IsSteamP2PReadyLocked()) {
        LeaveCriticalSection(&s_lock);
        return INVALID_SOCKET;
    }
    const int slotIdx = AllocateSteamSlotLocked(remoteSteamId, port, 0u, ioTimeoutMs, false, false);
    if (slotIdx < 0) {
        LeaveCriticalSection(&s_lock);
        Logf("republicmp  STEAM_P2P: no free virtual socket slots");
        return INVALID_SOCKET;
    }

    uint32_t connId = (uint32_t)(GetTickCount64() ^ ((uint64_t)port << 16) ^ (uint64_t)(slotIdx + 1) * 0x9E3779B9U);
    if (connId == 0) connId = 1;

    SteamSocketSlot& slot = s_slots[slotIdx];
    slot.connId = connId;
    const SOCKET sock = MakeSteamSocket(slotIdx, slot.gen);

    pISteamNetworking_AcceptP2PSessionWithUser(s_pSteamNetworking, remoteSteamId);
    SendFrameLocked(remoteSteamId, port, P2P_FRAME_SYN, connId, nullptr, 0);
    LeaveCriticalSection(&s_lock);

    Logf("republicmp  STEAM_P2P: connecting legacy to SteamID %llu on channel %u (connId=%08X, timeout=%u ms)...",
         (unsigned long long)remoteSteamId, (unsigned)port, connId, connectTimeoutMs);

    ULONGLONG startTick = GetTickCount64();
    ULONGLONG lastSynSent = startTick;

    for (;;) {
        if (cancelFlag && *cancelFlag) {
            SteamP2P_CloseSocket(sock);
            return INVALID_SOCKET;
        }

        EnterCriticalSection(&s_lock);
        PumpChannelLocked((int)port);
        SteamSocketSlot* activeSlot = ResolveSlotLocked(sock);
        bool connected = activeSlot ? activeSlot->connected : false;
        bool closed = !activeSlot || activeSlot->localClosed || activeSlot->remoteFin;
        bool relayed = false;
        if (connected && VerifyActiveSteamModuleLocked() && IsSteamP2PReadyLocked() &&
            pISteamNetworking_GetP2PSessionState != nullptr) {
            P2PSessionState_t sessState = {};
            if (pISteamNetworking_GetP2PSessionState(s_pSteamNetworking, remoteSteamId, &sessState)) {
                relayed = (sessState.m_bUsingRelay != 0);
            }
        }
        ULONGLONG now = GetTickCount64();
        if (!connected && !closed && now - lastSynSent >= 400) {
            SendFrameLocked(remoteSteamId, port, P2P_FRAME_SYN, connId, nullptr, 0);
            lastSynSent = now;
        }
        LeaveCriticalSection(&s_lock);

        if (connected) {
            if (outInfo) {
                outInfo->relay = relayed;
                outInfo->ok = true;
            }
            Logf("republicmp  STEAM_P2P: connected legacy to SteamID %llu on channel %u",
                 (unsigned long long)remoteSteamId, (unsigned)port);
            return sock;
        }
        if (closed) {
            SteamP2P_CloseSocket(sock);
            return INVALID_SOCKET;
        }
        if (connectTimeoutMs != 0 && (GetTickCount64() - startTick) >= connectTimeoutMs) {
            Logf("republicmp  STEAM_P2P: TIMEOUT connecting to SteamID %llu on channel %u",
                 (unsigned long long)remoteSteamId, (unsigned)port);
            SteamP2P_CloseSocket(sock);
            return INVALID_SOCKET;
        }
        WaitSlotDataCvMs(sock, 20u, true);
    }
}

DWORD SteamP2P_ComputeGnsConnectBudgetMs(DWORD connectTimeoutMs, bool legacyAvail, bool sdrReady)
{
    const DWORD capMs = sdrReady ? 14000u : 20000u;
    if (connectTimeoutMs == 0) {
        return legacyAvail ? capMs : 0u;
    }
    if (!legacyAvail || connectTimeoutMs <= 4000u) {
        return connectTimeoutMs;
    }
    const DWORD legacyReserveMs = (connectTimeoutMs >= 15000u) ? 4000u : 2000u;
    const DWORD maxForGns = (connectTimeoutMs > legacyReserveMs) ? (connectTimeoutMs - legacyReserveMs) : connectTimeoutMs;
    return std::min<DWORD>(maxForGns, capMs);
}

SOCKET SteamP2P_Connect(uint64_t remoteSteamId, unsigned short port,
                        DWORD connectTimeoutMs, DWORD ioTimeoutMs,
                        volatile bool* cancelFlag)
{
    if (!remoteSteamId) return INVALID_SOCKET;
    const bool legacyAvail = SteamP2P_IsAvailable();
    EnsureLock();
    EnterCriticalSection(&s_lock);
    const bool gnsReady = IsGnsReadyLocked();
    bool sdrReady = false;
    if (gnsReady) {
        steam_gns::SteamRelayNetworkStatus_t relayStatus = {};
        sdrReady = (steam_gns::Utils_GetRelayNetworkStatus(s_pSteamNetUtils, &relayStatus) == steam_gns::kAvail_Current);
    }
    LeaveCriticalSection(&s_lock);

    const ULONGLONG tStart = GetTickCount64();
    SteamP2PConnectResultInfo gnsInfo = { -1, 0, false, false };
    if (gnsReady) {
        const DWORD gnsBudgetMs = SteamP2P_ComputeGnsConnectBudgetMs(connectTimeoutMs, legacyAvail, sdrReady);
        static constexpr DWORD kGnsRetryBackoffMs = 250u;
        for (;;) {
            const ULONGLONG elapsed = GetTickCount64() - tStart;
            DWORD attemptBudgetMs = gnsBudgetMs;
            if (gnsBudgetMs != 0) {
                if (elapsed >= gnsBudgetMs) break;
                attemptBudgetMs = static_cast<DWORD>(gnsBudgetMs - elapsed);
            }
            bool remoteReject = false;
            const SOCKET gnsSock = ConnectGns(
                remoteSteamId, port, attemptBudgetMs, ioTimeoutMs, cancelFlag, &remoteReject, &gnsInfo);
            if (gnsSock != INVALID_SOCKET) {
                LogSteamP2PConnectResult(remoteSteamId, port, "gns", gnsInfo, GetTickCount64() - tStart);
                return gnsSock;
            }
            if (cancelFlag != nullptr && *cancelFlag) {
                LogSteamP2PConnectResult(remoteSteamId, port, "gns", gnsInfo, GetTickCount64() - tStart);
                return INVALID_SOCKET;
            }
            if (!remoteReject) {
                break;
            }
            const ULONGLONG afterAttempt = GetTickCount64() - tStart;
            if (gnsBudgetMs != 0 && (afterAttempt + kGnsRetryBackoffMs) >= gnsBudgetMs) {
                break;
            }
            if (!NetworkSleepCancelableMs(kGnsRetryBackoffMs, cancelFlag)) {
                LogSteamP2PConnectResult(remoteSteamId, port, "gns", gnsInfo, GetTickCount64() - tStart);
                return INVALID_SOCKET;
            }
        }
        LogSteamP2PConnectResult(remoteSteamId, port, "gns", gnsInfo, GetTickCount64() - tStart);
        if (!legacyAvail) {
            return INVALID_SOCKET;
        }
        Logf("republicmp  STEAM_P2P: falling back to legacy ISteamNetworking005 on channel %u",
             (unsigned)port);
    }
    if (!legacyAvail) return INVALID_SOCKET;

    DWORD legacyBudgetMs = connectTimeoutMs;
    if (connectTimeoutMs != 0) {
        const ULONGLONG elapsed = GetTickCount64() - tStart;
        const DWORD rem = (connectTimeoutMs > elapsed) ? static_cast<DWORD>(connectTimeoutMs - elapsed) : 0u;
        legacyBudgetMs = std::max<DWORD>(2000u, rem);
    }
    const ULONGLONG legacyStart = GetTickCount64();
    SteamP2PConnectResultInfo legacyInfo = { gnsInfo.gnsState, gnsInfo.endReason, false, false };
    const SOCKET legacySock = ConnectLegacy(
        remoteSteamId, port, legacyBudgetMs, ioTimeoutMs, cancelFlag, &legacyInfo);
    LogSteamP2PConnectResult(remoteSteamId, port, "legacy", legacyInfo, GetTickCount64() - legacyStart);
    return legacySock;
}

static void ResolveSendPolicyForSlot(const SteamSocketSlot& slot, uint32_t payloadBytes,
                                     uint32_t* outChunk, int32_t* outQueueCap, int* outSendType)
{
    (void)payloadBytes;
    const bool useBulk = slot.bulkMode && !slot.lowLatency &&
                         (slot.port != static_cast<unsigned short>(LOCKSTEP_PORT));
    if (slot.isGns) {
        if (outChunk)    *outChunk    = useBulk ? P2P_GNS_BULK_CHUNK : P2P_GNS_MAX_CHUNK;
        if (outQueueCap) *outQueueCap = useBulk ? P2P_GNS_BULK_SEND_QUEUE_CAP : P2P_GNS_SEND_QUEUE_CAP;
        if (outSendType) *outSendType = steam_gns::kSend_ReliableNoNagle;
        return;
    }
    if (outChunk)    *outChunk    = P2P_MAX_CHUNK;
    if (outQueueCap) *outQueueCap = useBulk ? P2P_LEGACY_BULK_SEND_QUEUE_CAP : P2P_SEND_QUEUE_CAP;
    if (outSendType) *outSendType = k_EP2PSendReliable;
}

void SteamP2P_SetBulkMode(SOCKET s, bool enabled)
{
    if (!DecodeSteamSocket(s, nullptr, nullptr)) return;
    SteamBulkSummaryEmit summary = {};
    EnsureLock();
    EnterCriticalSection(&s_lock);
    SteamSocketSlot* slot = ResolveSlotLocked(s);
    if (slot && !slot->localClosed && !slot->lowLatency &&
        slot->port != static_cast<unsigned short>(LOCKSTEP_PORT)) {
        if (enabled) {
            if (!slot->bulkMode) {
                slot->bulkMode = true;
                slot->bulkStats = {};
                slot->bulkStats.active = true;
                slot->bulkStats.isGns = slot->isGns;
                slot->bulkStats.usingRelay = slot->gnsUsingRelay;
            }
        } else {
            TakeBulkSummaryLocked(*slot, &summary);
        }
    }
    LeaveCriticalSection(&s_lock);
    LogBulkSummary(summary);
}

void SteamP2P_MarkSocketLowLatency(SOCKET s)
{
    if (!DecodeSteamSocket(s, nullptr, nullptr)) return;
    SteamBulkSummaryEmit summary = {};
    EnsureLock();
    EnterCriticalSection(&s_lock);
    SteamSocketSlot* slot = ResolveSlotLocked(s);
    if (slot && !slot->localClosed) {
        TakeBulkSummaryLocked(*slot, &summary);
        slot->lowLatency = true;
        slot->ioTimeoutMs = 0u;
    }
    LeaveCriticalSection(&s_lock);
    LogBulkSummary(summary);
}

static bool SendGnsExact(SOCKET s, const uint8_t* bytes, size_t size)
{
    size_t sent = 0;
    EnsureLock();
    while (sent < size) {
        ULONGLONG stallStart = GetTickCount64();
        int32_t minQueuedSeen = INT32_MAX;
        uint32_t sentChunk = 0;
        ULONGLONG pendingBpMs = 0;

        for (;;) {
            EnterCriticalSection(&s_lock);
            SteamSocketSlot* slot = ResolveSlotLocked(s);
            if (!slot || slot->localClosed || slot->remoteFin || !slot->isGns ||
                slot->gnsConn == steam_gns::kInvalidConnection || !IsGnsReadyLocked()) {
                LeaveCriticalSection(&s_lock);
                return false;
            }
            if (pendingBpMs > 0 && slot->bulkMode) {
                slot->bulkStats.bpWaitMs += pendingBpMs;
                pendingBpMs = 0;
            }
            const unsigned short port = slot->port;
            PumpGnsForSlotLocked(slot);
            slot = ResolveSlotLocked(s);
            if (!slot || slot->localClosed || slot->remoteFin || !slot->isGns ||
                slot->gnsConn == steam_gns::kInvalidConnection || !IsGnsReadyLocked()) {
                LeaveCriticalSection(&s_lock);
                return false;
            }

            uint32_t maxChunk = P2P_GNS_MAX_CHUNK;
            int32_t queueCap = P2P_GNS_SEND_QUEUE_CAP;
            int sendType = steam_gns::kSend_ReliableNoNagle;
            ResolveSendPolicyForSlot(*slot, static_cast<uint32_t>(std::min<size_t>(size - sent, P2P_GNS_BULK_CHUNK)),
                                     &maxChunk, &queueCap, &sendType);
            const uint32_t chunk = static_cast<uint32_t>(std::min(size - sent, static_cast<size_t>(maxChunk)));
            const bool wasBulk = slot->bulkMode;

            steam_gns::SteamNetConnectionRealTimeStatus_t rt = {};
            const int32_t rtRes = steam_gns::Sockets_GetConnectionRealTimeStatus(
                s_pSteamNetSockets, slot->gnsConn, &rt, 0, nullptr);
            int32_t pendingReliable = 0;
            if (rtRes == steam_gns::kEResultOK) {
                pendingReliable = rt.m_cbPendingReliable;
                if (IsGnsConnDead(rt.m_eState)) {
                    slot->remoteFin = true;
                    LeaveCriticalSection(&s_lock);
                    return false;
                }
                if (wasBulk) {
                    if (pendingReliable > slot->bulkStats.peakSendQ) slot->bulkStats.peakSendQ = pendingReliable;
                    if (rt.m_nPing > 0) slot->bulkStats.lastPingMs = rt.m_nPing;
                    if (rt.m_nSendRateBytesPerSecond > 0) slot->bulkStats.lastOutRateBps = rt.m_nSendRateBytesPerSecond;
                    if ((slot->bulkStats.nonBufFrames & 15u) == 0u) {
                        RefreshGnsRelayFlagLocked(*slot);
                    }
                    if (slot->gnsUsingRelay) slot->bulkStats.usingRelay = true;
                }
            }

            bool limitHit = false;
            if (pendingReliable <= queueCap) {
                const int32_t sendRes = steam_gns::Sockets_SendMessageToConnection(
                    s_pSteamNetSockets, slot->gnsConn, bytes + sent, chunk, sendType, nullptr);
                if (sendRes == steam_gns::kEResultOK) {
                    if (!wasBulk || chunk < kP2PBulkBufferingMinBytes) {
                        steam_gns::Sockets_FlushMessagesOnConnection(s_pSteamNetSockets, slot->gnsConn);
                    }
                    if (wasBulk) {
                        ++slot->bulkStats.nonBufFrames;
                        if (chunk < kP2PBulkBufferingMinBytes) {
                            ++slot->bulkStats.smallAckFrames;
                        }
                    }
                    LeaveCriticalSection(&s_lock);
                    sentChunk = chunk;
                    break;
                }
                if (sendRes != steam_gns::kEResultLimitExceeded) {
                    LeaveCriticalSection(&s_lock);
                    Logf("republicmp  STEAM_P2P: GNS SendMessage failed on channel %u (res=%d, queued=%d, sent=%zu/%zu, chunk=%u)",
                         (unsigned)port, (int)sendRes, (int)pendingReliable, sent, size, (unsigned)chunk);
                    return false;
                }
                limitHit = true;
            }
            if (wasBulk) {
                ++slot->bulkStats.bpWaits;
            }

            const int32_t trackQueued = limitHit ? std::max<int32_t>(pendingReliable, 1) : pendingReliable;
            if (trackQueued < minQueuedSeen) {
                minQueuedSeen = trackQueued;
                stallStart = GetTickCount64();
            } else if ((GetTickCount64() - stallStart) > 30000ULL) {
                LeaveCriticalSection(&s_lock);
                Logf("republicmp  STEAM_P2P: GNS SendExact backpressure timeout on channel %u (queued=%d, sent=%zu/%zu)",
                     (unsigned)port, (int)pendingReliable, sent, size);
                return false;
            }
            const ULONGLONG bpStart = GetTickCount64();
            EnsureSlotCvLocked(*slot);
            SleepConditionVariableCS(&slot->slotCv, &s_lock, 2);
            pendingBpMs += (GetTickCount64() - bpStart);
            LeaveCriticalSection(&s_lock);
        }
        sent += sentChunk;
    }
    return true;
}

static bool SendLegacyExact(SOCKET s, const uint8_t* bytes, size_t size)
{
    size_t sent = 0;
    EnsureLock();
    while (sent < size) {
        ULONGLONG stallStart = GetTickCount64();
        int32_t minQueuedSeen = INT32_MAX;
        uint32_t sentChunk = 0;
        ULONGLONG pendingBpMs = 0;

        for (;;) {
            EnterCriticalSection(&s_lock);
            SteamSocketSlot* slot = ResolveSlotLocked(s);
            if (!slot || slot->localClosed || slot->remoteFin) {
                LeaveCriticalSection(&s_lock);
                return false;
            }
            if (pendingBpMs > 0 && slot->bulkMode) {
                slot->bulkStats.bpWaitMs += pendingBpMs;
                pendingBpMs = 0;
            }
            unsigned short port = slot->port;
            PumpChannelLocked((int)port);
            slot = ResolveSlotLocked(s);
            if (!slot || slot->localClosed || slot->remoteFin) {
                LeaveCriticalSection(&s_lock);
                return false;
            }

            uint32_t maxChunk = P2P_MAX_CHUNK;
            int32_t queueCap = P2P_SEND_QUEUE_CAP;
            int sendType = k_EP2PSendReliable;
            const uint32_t pendingChunk = static_cast<uint32_t>(std::min<size_t>(size - sent, static_cast<size_t>(P2P_MAX_CHUNK)));
            ResolveSendPolicyForSlot(*slot, pendingChunk, &maxChunk, &queueCap, &sendType);
            const uint32_t chunk = (uint32_t)std::min(size - sent, (size_t)maxChunk);
            const bool wasBulk = slot->bulkMode;

            int32_t queuedBytes = 0;
            uint8_t sessionErr = 0;
            bool usingRelay = false;
            if (VerifyActiveSteamModuleLocked() && IsSteamP2PReadyLocked()) {
                P2PSessionState_t state = {};
                if (pISteamNetworking_GetP2PSessionState(s_pSteamNetworking, slot->remoteSteamId, &state)) {
                    queuedBytes = state.m_nBytesQueuedForSend;
                    sessionErr = state.m_eP2PSessionError;
                    usingRelay = (state.m_bUsingRelay != 0);
                }
            }
            if (wasBulk) {
                if (usingRelay) slot->bulkStats.usingRelay = true;
                if (queuedBytes > slot->bulkStats.peakSendQ) slot->bulkStats.peakSendQ = queuedBytes;
            }
            if (sessionErr != 0) {
                LeaveCriticalSection(&s_lock);
                Logf("republicmp  STEAM_P2P: SendExact aborted, P2P session error=%u on channel %u",
                     (unsigned)sessionErr, (unsigned)port);
                return false;
            }
            if (queuedBytes <= queueCap) {
                bool ok = SendFrameWithKindLocked(slot->remoteSteamId, port, P2P_FRAME_DATA,
                                                  slot->connId, bytes + sent, chunk, sendType);
                if (ok && wasBulk) {
                    if (sendType == k_EP2PSendReliableWithBuffering) {
                        ++slot->bulkStats.bufFrames;
                    } else {
                        ++slot->bulkStats.nonBufFrames;
                    }
                    if (chunk < kP2PBulkBufferingMinBytes) {
                        ++slot->bulkStats.smallAckFrames;
                    }
                }
                LeaveCriticalSection(&s_lock);
                if (!ok) {
                    Logf("republicmp  STEAM_P2P: SendP2PPacket failed on channel %u (queued=%d, sent=%zu/%zu, chunk=%u, sendType=%d, bulk=%d, relay=%d)",
                         (unsigned)port, (int)queuedBytes, sent, size,
                         (unsigned)chunk, sendType, wasBulk ? 1 : 0, usingRelay ? 1 : 0);
                    return false;
                }
                sentChunk = chunk;
                break;
            }
            if (wasBulk) {
                ++slot->bulkStats.bpWaits;
            }

            if (queuedBytes < minQueuedSeen) {
                minQueuedSeen = queuedBytes;
                stallStart = GetTickCount64();
            } else if (GetTickCount64() - stallStart > 30000) {
                LeaveCriticalSection(&s_lock);
                Logf("republicmp  STEAM_P2P: SendExact backpressure timeout on channel %u (queued=%d, sent=%zu/%zu)",
                     (unsigned)port, (int)queuedBytes, sent, size);
                return false;
            }
            const ULONGLONG bpStart = GetTickCount64();
            EnsureSlotCvLocked(*slot);
            SleepConditionVariableCS(&slot->slotCv, &s_lock, 2);
            pendingBpMs += (GetTickCount64() - bpStart);
            LeaveCriticalSection(&s_lock);
        }
        sent += sentChunk;
    }
    return true;
}

bool SteamP2P_SendExact(SOCKET s, const void* data, size_t size)
{
    if (!data && size > 0) return false;
    if (!DecodeSteamSocket(s, nullptr, nullptr)) return false;
    EnsureLock();
    EnterCriticalSection(&s_lock);
    const SteamSocketSlot* slot = ResolveSlotLocked(s);
    if (!slot || slot->localClosed || slot->remoteFin) {
        LeaveCriticalSection(&s_lock);
        return false;
    }
    const bool isGns = slot->isGns;
    LeaveCriticalSection(&s_lock);
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    return isGns ? SendGnsExact(s, bytes, size) : SendLegacyExact(s, bytes, size);
}

static void PumpSlotLocked(SteamSocketSlot* slot)
{
    if (!slot) return;
    if (slot->isGns) {
        PumpGnsForSlotLocked(slot);
    } else {
        PumpChannelLocked(static_cast<int>(slot->port));
    }
}

bool SteamP2P_FlushSend(SOCKET s, DWORD timeoutMs)
{
    if (!DecodeSteamSocket(s, nullptr, nullptr)) return false;

    ULONGLONG stallStart = GetTickCount64();
    int32_t minQueuedSeen = INT32_MAX;
    EnsureLock();

    for (;;) {
        EnterCriticalSection(&s_lock);
        SteamSocketSlot* slot = ResolveSlotLocked(s);
        if (!slot || slot->localClosed || slot->remoteFin) {
            LeaveCriticalSection(&s_lock);
            return false;
        }
        const unsigned short port = slot->port;
        PumpSlotLocked(slot);
        slot = ResolveSlotLocked(s);
        if (!slot || slot->localClosed || slot->remoteFin) {
            LeaveCriticalSection(&s_lock);
            return false;
        }

        int32_t queuedBytes = 0;
        uint8_t sessionErr = 0;
        if (slot->isGns) {
            if (slot->gnsConn != steam_gns::kInvalidConnection && IsGnsReadyLocked()) {
                steam_gns::Sockets_FlushMessagesOnConnection(s_pSteamNetSockets, slot->gnsConn);
                steam_gns::SteamNetConnectionRealTimeStatus_t rt = {};
                if (steam_gns::Sockets_GetConnectionRealTimeStatus(s_pSteamNetSockets, slot->gnsConn, &rt, 0, nullptr) == steam_gns::kEResultOK) {
                    queuedBytes = rt.m_cbPendingReliable;
                    if (IsGnsConnDead(rt.m_eState)) sessionErr = 1;
                }
            }
        } else if (VerifyActiveSteamModuleLocked() && IsSteamP2PReadyLocked()) {
            P2PSessionState_t state = {};
            if (pISteamNetworking_GetP2PSessionState(s_pSteamNetworking, slot->remoteSteamId, &state)) {
                queuedBytes = state.m_nBytesQueuedForSend;
                sessionErr = state.m_eP2PSessionError;
            }
        }
        LeaveCriticalSection(&s_lock);

        if (sessionErr != 0) {
            Logf("republicmp  STEAM_P2P: FlushSend aborted, P2P session error=%u on channel %u",
                 (unsigned)sessionErr, (unsigned)port);
            return false;
        }
        SaveSync_OnP2PFlushProgress((int)queuedBytes, queuedBytes <= 0);
        if (queuedBytes <= 0) {
            return true;
        }
        if (queuedBytes < minQueuedSeen) {
            minQueuedSeen = queuedBytes;
            stallStart = GetTickCount64();
        } else if (timeoutMs != 0 && (GetTickCount64() - stallStart) >= timeoutMs) {
            Logf("republicmp  STEAM_P2P: FlushSend timeout on channel %u (queued=%d)",
                 (unsigned)port, (int)queuedBytes);
            return false;
        }
        WaitSlotDataCvMs(s, 2u, false);
    }
}

static bool IsSlotEofLocked(const SteamSocketSlot& slot, ULONGLONG waitStart, bool checkIdleDisconnect)
{
    if (slot.remoteFin) return true;
    const ULONGLONG elapsed = GetTickCount64() - waitStart;
    if (slot.isGns) {
        if (slot.gnsConn == steam_gns::kInvalidConnection) return true;
        if (elapsed > 2500ULL) return IsGnsRemoteGoneLocked(slot);
        return false;
    }
    if (elapsed > 2500ULL && VerifyActiveSteamModuleLocked() && IsSteamP2PReadyLocked()) {
        P2PSessionState_t state = {};
        if (pISteamNetworking_GetP2PSessionState(s_pSteamNetworking, slot.remoteSteamId, &state)) {
            if (state.m_eP2PSessionError != 0) {
                return true;
            }
            if (checkIdleDisconnect && !state.m_bConnectionActive && !state.m_bConnecting && elapsed > 10000ULL) {
                return true;
            }
        }
    }
    return false;
}

static int SteamP2P_RecvImpl(SOCKET s, void* data, size_t size, bool waitExact, volatile bool* cancelFlag)
{
    if (!data && size > 0) return -1;
    if (!DecodeSteamSocket(s, nullptr, nullptr)) return -1;
    if (size == 0) return waitExact ? 0 : -1;

    const size_t targetSize = (!waitExact && size > static_cast<size_t>(INT_MAX))
        ? static_cast<size_t>(INT_MAX) : size;
    uint8_t* out = (uint8_t*)data;
    size_t received = 0;
    ULONGLONG waitStart = GetTickCount64();
    int emptyPolls = 0;
    EnsureLock();

    while (received < targetSize) {
        if (cancelFlag != nullptr && *cancelFlag) return -1;
        EnterCriticalSection(&s_lock);
        SteamSocketSlot* slot = ResolveSlotLocked(s);
        if (!slot || slot->localClosed) {
            LeaveCriticalSection(&s_lock);
            return -1;
        }
        const size_t need = waitExact ? (targetSize - received) : 1u;
        if (slot->recvBuf.Size() < need) {
            PumpSlotLocked(slot);
            slot = ResolveSlotLocked(s);
            if (!slot || slot->localClosed) {
                LeaveCriticalSection(&s_lock);
                return -1;
            }
        }

        const size_t avail = slot->recvBuf.Size();
        if (avail > 0) {
            const size_t take = slot->recvBuf.Pop(out + received, targetSize - received);
            received += take;
            LeaveCriticalSection(&s_lock);
            if (!waitExact) {
                return static_cast<int>(received);
            }
            waitStart = GetTickCount64();
            emptyPolls = 0;
            continue;
        }

        const bool eof = IsSlotEofLocked(*slot, waitStart, true);
        const DWORD timeoutMs = slot->ioTimeoutMs;
        if (eof) {
            LeaveCriticalSection(&s_lock);
            return -1;
        }
        const ULONGLONG elapsed = GetTickCount64() - waitStart;
        if (timeoutMs != 0 && elapsed >= timeoutMs) {
            LeaveCriticalSection(&s_lock);
            Logf("republicmp  STEAM_P2P: %s timeout after %u ms",
                 waitExact ? "RecvExact" : "RecvSome", timeoutMs);
            return -1;
        }
        if (cancelFlag != nullptr && *cancelFlag) {
            LeaveCriticalSection(&s_lock);
            return -1;
        }
        const bool hasTransport = slot->isGns || (s_available && s_pSteamNetworking != nullptr);
        const DWORD maxStep = hasTransport ? 8u : 10u;
        DWORD clampedMax = maxStep;
        if (timeoutMs != 0) {
            const DWORD rem = static_cast<DWORD>(timeoutMs - elapsed);
            if (rem < clampedMax) clampedMax = rem;
        }
        const DWORD waitMs = ComputeAdaptivePollWaitMs(emptyPolls, slot->bulkMode, hasTransport, clampedMax);
        ++emptyPolls;
        EnsureSlotCvLocked(*slot);
        SleepConditionVariableCS(&slot->slotCv, &s_lock, waitMs);
        LeaveCriticalSection(&s_lock);
    }
    return static_cast<int>(received);
}

bool SteamP2P_RecvExact(SOCKET s, void* data, size_t size, volatile bool* cancelFlag)
{
    if (size == 0) {
        return DecodeSteamSocket(s, nullptr, nullptr);
    }
    const size_t maxAllowed = static_cast<size_t>(INT_MAX);
    uint8_t* out = (uint8_t*)data;
    size_t rem = size;
    while (rem > 0) {
        const size_t step = (rem > maxAllowed) ? maxAllowed : rem;
        if (SteamP2P_RecvImpl(s, out, step, true, cancelFlag) != static_cast<int>(step)) {
            return false;
        }
        out += step;
        rem -= step;
    }
    return true;
}

int SteamP2P_RecvSome(SOCKET s, void* data, size_t maxBytes, volatile bool* cancelFlag)
{
    return SteamP2P_RecvImpl(s, data, maxBytes, false, cancelFlag);
}

int SteamP2P_PollReadable(SOCKET s, DWORD timeoutMs, size_t minBytes)
{
    if (!DecodeSteamSocket(s, nullptr, nullptr)) return -1;

    const size_t wantBytes = (minBytes > 0) ? minBytes : 1u;
    const ULONGLONG start = GetTickCount64();
    int emptyPolls = 0;
    EnsureLock();

    for (;;) {
        EnterCriticalSection(&s_lock);
        SteamSocketSlot* slot = ResolveSlotLocked(s);
        if (!slot || slot->localClosed) {
            LeaveCriticalSection(&s_lock);
            return -1;
        }
        if (slot->recvBuf.Size() >= wantBytes) {
            LeaveCriticalSection(&s_lock);
            return 1;
        }
        PumpSlotLocked(slot);
        slot = ResolveSlotLocked(s);
        if (!slot || slot->localClosed) {
            LeaveCriticalSection(&s_lock);
            return -1;
        }
        if (slot->recvBuf.Size() >= wantBytes) {
            LeaveCriticalSection(&s_lock);
            return 1;
        }
        if (IsSlotEofLocked(*slot, start, false)) {
            LeaveCriticalSection(&s_lock);
            return -1;
        }
        const ULONGLONG elapsed = GetTickCount64() - start;
        if (timeoutMs == 0 || elapsed >= timeoutMs) {
            LeaveCriticalSection(&s_lock);
            return 0;
        }
        const DWORD rem = static_cast<DWORD>(timeoutMs - elapsed);
        const bool hasTransport = slot->isGns || (s_available && s_pSteamNetworking != nullptr);
        const DWORD waitMs = ComputeAdaptivePollWaitMs(emptyPolls, slot->bulkMode, hasTransport, rem);
        ++emptyPolls;
        EnsureSlotCvLocked(*slot);
        SleepConditionVariableCS(&slot->slotCv, &s_lock, waitMs);
        LeaveCriticalSection(&s_lock);
    }
}

bool SteamP2P_PeerGone(SOCKET s)
{
    if (!DecodeSteamSocket(s, nullptr, nullptr)) return true;

    EnsureLock();
    EnterCriticalSection(&s_lock);
    SteamSocketSlot* slot = ResolveSlotLocked(s);
    if (!slot || slot->localClosed) {
        LeaveCriticalSection(&s_lock);
        return true;
    }
    PumpSlotLocked(slot);
    slot = ResolveSlotLocked(s);
    if (!slot || slot->localClosed) {
        LeaveCriticalSection(&s_lock);
        return true;
    }
    if (!slot->recvBuf.Empty()) {
        LeaveCriticalSection(&s_lock);
        return false;
    }
    bool gone = slot->remoteFin;
    if (!gone && slot->isGns) {
        gone = IsGnsRemoteGoneLocked(*slot);
    } else if (!gone && VerifyActiveSteamModuleLocked() && IsSteamP2PReadyLocked()) {
        P2PSessionState_t state = {};
        if (pISteamNetworking_GetP2PSessionState(s_pSteamNetworking, slot->remoteSteamId, &state)) {
            if (state.m_eP2PSessionError != 0) gone = true;
        }
    }
    LeaveCriticalSection(&s_lock);
    return gone;
}

void SteamP2P_ShutdownSocket(SOCKET s)
{
    if (!DecodeSteamSocket(s, nullptr, nullptr)) return;

    SteamBulkSummaryEmit summary = {};
    EnsureLock();
    EnterCriticalSection(&s_lock);
    SteamSocketSlot* slot = ResolveSlotLocked(s);
    if (slot && !slot->localClosed) {
        if (slot->isGns) {
            CloseGnsSlotHandleLocked(*slot, true);
        } else {
            SendFrameLocked(slot->remoteSteamId, slot->port, P2P_FRAME_FIN, slot->connId, nullptr, 0);
        }
        slot->localClosed = true;
        TakeBulkSummaryLocked(*slot, &summary);
        SyncHighResTimerLocked();
        WakeSlotLocked(*slot);
    }
    LeaveCriticalSection(&s_lock);
    LogBulkSummary(summary);
}

void SteamP2P_CloseSocket(SOCKET s)
{
    if (!DecodeSteamSocket(s, nullptr, nullptr)) return;

    SteamBulkSummaryEmit summary = {};
    EnsureLock();
    EnterCriticalSection(&s_lock);
    SteamSocketSlot* slot = ResolveSlotLocked(s);
    if (slot) {
        const bool wasGns = slot->isGns;
        const bool wasConnected = slot->connected;
        const uint64_t remoteId = slot->remoteSteamId;
        if (slot->isGns) {
            CloseGnsSlotHandleLocked(*slot, !slot->localClosed);
        } else if (!slot->localClosed) {
            SendFrameLocked(slot->remoteSteamId, slot->port, P2P_FRAME_FIN, slot->connId, nullptr, 0);
        }
        slot->inUse = false;
        slot->connected = false;
        slot->localClosed = true;
        slot->remoteFin = true;
        slot->isGns = false;
        slot->gnsConn = steam_gns::kInvalidConnection;
        TakeBulkSummaryLocked(*slot, &summary);
        slot->recvBuf.Release();
        if (!wasGns && !wasConnected && remoteId != 0 &&
            VerifyActiveSteamModuleLocked() && IsSteamP2PReadyLocked() &&
            pISteamNetworking_CloseP2PSessionWithUser != nullptr &&
            !HasOtherActiveLegacySlotLocked(remoteId, slot)) {
            pISteamNetworking_CloseP2PSessionWithUser(s_pSteamNetworking, remoteId);
        }
        SyncHighResTimerLocked();
        WakeSlotLocked(*slot);
    }
    LeaveCriticalSection(&s_lock);
    LogBulkSummary(summary);
}

void SteamP2P_GetPeerName(SOCKET s, char* out, size_t outSize)
{
    if (!out || outSize == 0) return;
    out[0] = 0;
    if (!DecodeSteamSocket(s, nullptr, nullptr)) return;

    EnsureLock();
    EnterCriticalSection(&s_lock);
    SteamSocketSlot* slot = ResolveSlotLocked(s);
    uint64_t remoteId = slot ? slot->remoteSteamId : 0;
    if (!remoteId) {
        LeaveCriticalSection(&s_lock);
        return;
    }
    const char* persona = nullptr;
    if (VerifyActiveSteamModuleLocked() && IsSteamP2PReadyLocked()) {
        persona = pISteamFriends_GetFriendPersonaName(s_pSteamFriends, remoteId);
    }
    if (persona && persona[0]) {
        _snprintf_s(out, outSize, _TRUNCATE, "Steam:%s (%llu)", persona, (unsigned long long)remoteId);
    } else {
        _snprintf_s(out, outSize, _TRUNCATE, "steam:%llu", (unsigned long long)remoteId);
    }
    LeaveCriticalSection(&s_lock);
}

static bool QuerySlotPerfStatsLocked(const SteamSocketSlot& slot, bool* outConnected,
                                     bool* outUsingRelay, int32_t* outQueuedBytes,
                                     int32_t* outPingMs)
{
    if (!slot.inUse || slot.localClosed || slot.remoteFin) {
        return false;
    }
    if (slot.isGns) {
        if (slot.gnsConn == steam_gns::kInvalidConnection || !IsGnsReadyLocked()) {
            return false;
        }
        bool connected = slot.connected;
        bool relay = slot.gnsUsingRelay;
        steam_gns::SteamNetConnectionInfo_t info = {};
        if (steam_gns::Sockets_GetConnectionInfo(s_pSteamNetSockets, slot.gnsConn, &info)) {
            connected = (info.m_eState == steam_gns::kConnState_Connected);
            relay = IsGnsRelayedInfo(info);
        }
        int32_t queued = 0;
        int32_t pingMs = -1;
        steam_gns::SteamNetConnectionRealTimeStatus_t rt = {};
        if (steam_gns::Sockets_GetConnectionRealTimeStatus(s_pSteamNetSockets, slot.gnsConn, &rt, 0, nullptr) == steam_gns::kEResultOK) {
            queued = rt.m_cbPendingReliable;
            pingMs = rt.m_nPing;
            if (IsGnsConnDead(rt.m_eState)) {
                connected = false;
            }
        }
        if (outConnected) *outConnected = connected;
        if (outUsingRelay) *outUsingRelay = relay;
        if (outQueuedBytes) *outQueuedBytes = queued;
        if (outPingMs) *outPingMs = pingMs;
        return true;
    }
    if (slot.remoteSteamId == 0 || !VerifyActiveSteamModuleLocked() || !IsSteamP2PReadyLocked() ||
        pISteamNetworking_GetP2PSessionState == nullptr) {
        return false;
    }
    P2PSessionState_t state = {};
    if (!pISteamNetworking_GetP2PSessionState(s_pSteamNetworking, slot.remoteSteamId, &state)) {
        return false;
    }
    if (outConnected) *outConnected = (state.m_bConnectionActive != 0);
    if (outUsingRelay) *outUsingRelay = (state.m_bUsingRelay != 0);
    if (outQueuedBytes) *outQueuedBytes = state.m_nBytesQueuedForSend;
    if (outPingMs) *outPingMs = -1;
    return true;
}

bool SteamP2P_GetSocketPerfStats(SOCKET s, bool* outConnected, bool* outUsingRelay,
                                 int32_t* outQueuedBytes, int32_t* outPingMs)
{
    if (outConnected) *outConnected = false;
    if (outUsingRelay) *outUsingRelay = false;
    if (outQueuedBytes) *outQueuedBytes = 0;
    if (outPingMs) *outPingMs = -1;
    if (!DecodeSteamSocket(s, nullptr, nullptr)) return false;

    EnsureLock();
    EnterCriticalSection(&s_lock);
    const SteamSocketSlot* slot = ResolveSlotLocked(s);
    const bool ok = (slot != nullptr) &&
        QuerySlotPerfStatsLocked(*slot, outConnected, outUsingRelay, outQueuedBytes, outPingMs);
    LeaveCriticalSection(&s_lock);
    return ok;
}

void SteamP2P_GetPerfStats(bool* outConnected, bool* outUsingRelay, int32_t* outQueuedBytes)
{
    if (outConnected) *outConnected = false;
    if (outUsingRelay) *outUsingRelay = false;
    if (outQueuedBytes) *outQueuedBytes = 0;

    EnsureLock();
    EnterCriticalSection(&s_lock);
    const SteamSocketSlot* chosen = nullptr;
    for (int i = 0; i < MAX_STEAM_SOCKETS; ++i) {
        const SteamSocketSlot& slot = s_slots[i];
        if (!slot.inUse || slot.localClosed || slot.remoteFin || slot.remoteSteamId == 0) continue;
        chosen = &slot;
        if (slot.lowLatency || slot.port == static_cast<unsigned short>(LOCKSTEP_PORT)) break;
    }
    if (chosen != nullptr) {
        (void)QuerySlotPerfStatsLocked(*chosen, outConnected, outUsingRelay, outQueuedBytes, nullptr);
    }
    LeaveCriticalSection(&s_lock);
}

static void FormatGnsSocketDiagLocked(const SteamSocketSlot& slot, char* out, size_t outCap)
{
    int32_t state = 0;
    int relay = slot.gnsUsingRelay ? 1 : 0;
    int32_t pingMs = -1;
    float qLoc = 0.0f;
    float qRem = 0.0f;
    int32_t pendRel = 0;
    int32_t unackedRel = 0;
    int32_t outRate = 0;
    long long queueUs = 0;
    int32_t endReason = slot.gnsEndReason;
    char desc[128] = {};

    if (slot.gnsConn != steam_gns::kInvalidConnection && IsGnsReadyLocked()) {
        steam_gns::SteamNetConnectionInfo_t info = {};
        if (steam_gns::Sockets_GetConnectionInfo(s_pSteamNetSockets, slot.gnsConn, &info)) {
            state = info.m_eState;
            relay = IsGnsRelayedInfo(info) ? 1 : 0;
            endReason = info.m_eEndReason;
            strncpy_s(desc, sizeof(desc), info.m_szConnectionDescription, _TRUNCATE);
        }
        steam_gns::SteamNetConnectionRealTimeStatus_t rt = {};
        if (steam_gns::Sockets_GetConnectionRealTimeStatus(s_pSteamNetSockets, slot.gnsConn, &rt, 0, nullptr) == steam_gns::kEResultOK) {
            pingMs = rt.m_nPing;
            qLoc = rt.m_flConnectionQualityLocal;
            qRem = rt.m_flConnectionQualityRemote;
            pendRel = rt.m_cbPendingReliable;
            unackedRel = rt.m_cbSentUnackedReliable;
            outRate = rt.m_nSendRateBytesPerSecond;
            queueUs = static_cast<long long>(rt.m_usecQueueTime);
        }
    }

    _snprintf_s(out, outCap, _TRUNCATE,
                "mode=gns ch=%u state=%d relay=%d ping=%dms qLoc=%.2f qRem=%.2f "
                "pendRel=%d unackedRel=%d outRate=%d queueUs=%lld endReason=%d desc='%s'",
                static_cast<unsigned>(slot.port),
                static_cast<int>(state),
                relay,
                static_cast<int>(pingMs),
                static_cast<double>(qLoc),
                static_cast<double>(qRem),
                static_cast<int>(pendRel),
                static_cast<int>(unackedRel),
                static_cast<int>(outRate),
                queueUs,
                static_cast<int>(endReason),
                desc);
}

static void FormatLegacySocketDiagLocked(const SteamSocketSlot& slot, char* out, size_t outCap)
{
    P2PSessionState_t state = {};
    if (VerifyActiveSteamModuleLocked() && IsSteamP2PReadyLocked() &&
        pISteamNetworking_GetP2PSessionState != nullptr) {
        P2PSessionState_t queried = {};
        if (pISteamNetworking_GetP2PSessionState(s_pSteamNetworking, slot.remoteSteamId, &queried)) {
            state = queried;
        }
    }
    _snprintf_s(out, outCap, _TRUNCATE,
                "mode=legacy ch=%u active=%d relay=%d queued=%d err=%u",
                static_cast<unsigned>(slot.port),
                state.m_bConnectionActive ? 1 : 0,
                state.m_bUsingRelay ? 1 : 0,
                static_cast<int>(state.m_nBytesQueuedForSend),
                static_cast<unsigned>(state.m_eP2PSessionError));
}

bool SteamP2P_FormatSocketDiag(SOCKET s, char* out, size_t outCap)
{
    if (!out || outCap == 0) return false;
    out[0] = '\0';
    if (!DecodeSteamSocket(s, nullptr, nullptr)) return false;

    EnsureLock();
    EnterCriticalSection(&s_lock);
    const SteamSocketSlot* slot = ResolveSlotLocked(s);
    if (!slot || !slot->inUse) {
        LeaveCriticalSection(&s_lock);
        return false;
    }
    if (slot->isGns) {
        FormatGnsSocketDiagLocked(*slot, out, outCap);
    } else {
        FormatLegacySocketDiagLocked(*slot, out, outCap);
    }
    LeaveCriticalSection(&s_lock);
    return true;
}

SOCKET SteamP2P_CreateTestSocketForTest(uint64_t remoteSteamId, unsigned short port,
                                        uint32_t connId, DWORD ioTimeoutMs, bool connected)
{
    EnsureLock();
    EnterCriticalSection(&s_lock);
    const int slotIdx = AllocateSteamSlotLocked(
        remoteSteamId, port, connId, ioTimeoutMs, connected, true);
    if (slotIdx < 0) {
        LeaveCriticalSection(&s_lock);
        return INVALID_SOCKET;
    }
    SOCKET sock = MakeSteamSocket(slotIdx, s_slots[slotIdx].gen);
    LeaveCriticalSection(&s_lock);
    return sock;
}

void SteamP2P_InjectTestFrameForTest(uint64_t senderSteamId, uint8_t frameType,
                                     unsigned short port, uint32_t connId,
                                     const void* payload, uint32_t payloadLen)
{
    EnsureLock();
    EnterCriticalSection(&s_lock);
    P2PFrameHeader hdr = {};
    hdr.magic = P2P_FRAME_MAGIC;
    hdr.type = frameType;
    hdr.port = port;
    hdr.connId = connId;
    hdr.payloadLen = payloadLen;
    (void)DispatchHeaderAndPayloadLocked(senderSteamId, &hdr, static_cast<const uint8_t*>(payload), GetTickCount64());
    LeaveCriticalSection(&s_lock);
}

bool SteamP2P_GetSlotBufferStatsForTest(SOCKET s, size_t* outSize, size_t* outCap, size_t* outHead)
{
    if (outSize) *outSize = 0;
    if (outCap) *outCap = 0;
    if (outHead) *outHead = 0;
    if (!DecodeSteamSocket(s, nullptr, nullptr)) return false;
    EnsureLock();
    EnterCriticalSection(&s_lock);
    const SteamSocketSlot* slot = ResolveSlotLocked(s);
    if (!slot) {
        LeaveCriticalSection(&s_lock);
        return false;
    }
    if (outSize) *outSize = slot->recvBuf.Size();
    if (outCap) *outCap = slot->recvBuf.cap;
    if (outHead) *outHead = slot->recvBuf.head;
    LeaveCriticalSection(&s_lock);
    return true;
}

bool SteamP2P_TestScratchAndDispatchForTest(SOCKET s, const void* payload, uint32_t payloadLen,
                                            uint32_t oversizedMsgSize,
                                            const void** outSendPtr, size_t* outSendCap,
                                            const void** outRecvPtr, size_t* outRecvCap)
{
    if (!DecodeSteamSocket(s, nullptr, nullptr)) return false;
    EnsureLock();
    EnterCriticalSection(&s_lock);
    const SteamSocketSlot* slot = ResolveSlotLocked(s);
    if (!slot || slot->localClosed) {
        LeaveCriticalSection(&s_lock);
        return false;
    }
    const uint64_t sender = slot->remoteSteamId;
    const unsigned short port = slot->port;
    const uint32_t connId = slot->connId;

    if (oversizedMsgSize > 0) {
        const uint32_t discardCap = std::min<uint32_t>(oversizedMsgSize, kMaxDiscardScratchBytes);
        uint8_t* discard = AcquireTlsRecvScratch(discardCap);
        if (!discard) {
            LeaveCriticalSection(&s_lock);
            return false;
        }
        discard[0] = 0xAAu;
    }

    size_t totalLen = 0;
    if (!BuildFrameIntoTlsSendScratch(port, P2P_FRAME_DATA, connId, payload, payloadLen, &totalLen) ||
        totalLen > static_cast<size_t>(UINT32_MAX)) {
        LeaveCriticalSection(&s_lock);
        return false;
    }
    uint8_t* recvBufPtr = AcquireTlsRecvScratch(static_cast<uint32_t>(totalLen));
    if (!recvBufPtr) {
        LeaveCriticalSection(&s_lock);
        return false;
    }
    std::vector<uint8_t>& sendScratch = GetTlsSendScratch();
    std::vector<uint8_t>& recvScratch = GetTlsRecvScratch();
    memcpy(recvBufPtr, sendScratch.data(), totalLen);
    DispatchDecodedFrameLocked(sender, recvBufPtr, static_cast<uint32_t>(totalLen), GetTickCount64());

    if (outSendPtr) *outSendPtr = sendScratch.data();
    if (outSendCap) *outSendCap = sendScratch.capacity();
    if (outRecvPtr) *outRecvPtr = recvScratch.data();
    if (outRecvCap) *outRecvCap = recvScratch.capacity();
    LeaveCriticalSection(&s_lock);
    return true;
}

bool SteamP2P_GetEffectiveSendPolicyForTest(SOCKET s, uint32_t* outChunk,
                                            int32_t* outQueueCap, int* outSendType,
                                            uint32_t payloadBytes, int* outPumpMaxFrames)
{
    if (!DecodeSteamSocket(s, nullptr, nullptr)) return false;
    EnsureLock();
    EnterCriticalSection(&s_lock);
    const SteamSocketSlot* slot = ResolveSlotLocked(s);
    if (!slot || slot->localClosed) {
        LeaveCriticalSection(&s_lock);
        return false;
    }
    ResolveSendPolicyForSlot(*slot, payloadBytes, outChunk, outQueueCap, outSendType);
    if (outPumpMaxFrames) {
        *outPumpMaxFrames = ChannelHasBulkSlotLocked(static_cast<int>(slot->port))
            ? kMaxPumpFramesBulk
            : kMaxPumpFramesPerCall;
    }
    LeaveCriticalSection(&s_lock);
    return true;
}

void SteamP2P_SimulateShutdownBulkClearForTest()
{
    const bool prevShuttingDown = s_shuttingDown;
    SteamP2P_Shutdown();
    EnsureLock();
    EnterCriticalSection(&s_lock);
    s_shuttingDown = prevShuttingDown;
    SyncHighResTimerLocked();
    LeaveCriticalSection(&s_lock);
}

void SteamP2P_SetMockGnsForTest(void* socketsIface, void* utilsIface)
{
    EnsureLock();
    EnterCriticalSection(&s_lock);
    if (socketsIface != nullptr && utilsIface != nullptr) {
        s_steamApiShutDown.store(false, std::memory_order_release);
        ShutdownGnsLocked(false);
        s_gnsMockMode = true;
        int32_t readbackRate = 0;
        if (ConfigureGnsProbeRaw(socketsIface, utilsIface, &OnGnsConnectionStatusChanged, &readbackRate)) {
            s_pSteamNetSockets = socketsIface;
            s_pSteamNetUtils = utilsIface;
            s_gnsCallbackInstalled = true;
            s_gnsAvailable = true;
        } else {
            s_gnsMockMode = false;
            s_pSteamNetSockets = nullptr;
            s_pSteamNetUtils = nullptr;
            s_gnsCallbackInstalled = false;
            s_gnsAvailable = false;
        }
    } else {
        ShutdownGnsLocked(s_gnsAvailable);
        s_gnsMockMode = false;
    }
    LeaveCriticalSection(&s_lock);
}

SOCKET SteamP2P_CreateTestGnsSocketForTest(uint64_t remoteSteamId, unsigned short port,
                                           uint32_t gnsConn, DWORD ioTimeoutMs, bool connected)
{
    EnsureLock();
    EnterCriticalSection(&s_lock);
    const int slotIdx = AllocateSteamSlotLocked(
        remoteSteamId, port, gnsConn, ioTimeoutMs, connected, true);
    if (slotIdx < 0) {
        LeaveCriticalSection(&s_lock);
        return INVALID_SOCKET;
    }
    SteamSocketSlot& slot = s_slots[slotIdx];
    slot.isGns = true;
    slot.gnsConn = gnsConn;
    SOCKET sock = MakeSteamSocket(slotIdx, slot.gen);
    LeaveCriticalSection(&s_lock);
    return sock;
}

void SteamP2P_InvokeGnsStatusCbForTest(const void* statusChangedCb)
{
    OnGnsConnectionStatusChanged(
        const_cast<steam_gns::SteamNetConnectionStatusChangedCallback_t*>(
            reinterpret_cast<const steam_gns::SteamNetConnectionStatusChangedCallback_t*>(statusChangedCb)));
}

void SteamP2P_InvokeLegacyConnectFailForTest(uint64_t remoteSteamId, uint8_t errCode,
                                             bool* outHasActiveSlot, bool* outClosedSession,
                                             unsigned long* outCooldownMs)
{
    HandleLegacyConnectFail(remoteSteamId, static_cast<unsigned>(errCode),
                            false, outHasActiveSlot, outClosedSession, outCooldownMs);
}

void SteamP2P_SimulatePostSteamApiShutdownForTest(bool shutDown)
{
    EnsureLock();
    EnterCriticalSection(&s_lock);
    s_steamApiShutDown.store(shutDown, std::memory_order_release);
    LeaveCriticalSection(&s_lock);
}

bool SteamP2P_IsInterfaceVtableMappedForTest(const void* iface)
{
    return SteamP2P_IsInterfaceVtableMapped(iface);
}

namespace {

void NoopSteamTestLog(const char*, ...) {}

DWORD WINAPI BgEmulatorProbeWorkerForTest(LPVOID)
{
    for (int i = 0; i < 10; ++i) {
        (void)SteamP2P_Init();
        (void)SteamP2P_IsAvailable();
        SteamP2P_SetHostingPresence((i & 1) == 0, 2, 4, 0);
    }
    return 0;
}

bool RunBgSteamProbeThreadForTest()
{
    HANDLE hThread = CreateThread(nullptr, 0, &BgEmulatorProbeWorkerForTest, nullptr, 0, nullptr);
    if (!hThread) return false;
    const DWORD wr = WaitForSingleObject(hThread, 5000u);
    CloseHandle(hThread);
    return wr == WAIT_OBJECT_0;
}

} // namespace

bool SteamP2P_TestEmulatorNoSteamClientIdempotency()
{
    EnsureLock();
    const TsmHost* prevHost = H;
    TsmHost fallbackHost = {};
    if (!prevHost || !prevHost->log) {
        fallbackHost.structSize = sizeof(fallbackHost);
        fallbackHost.log = &NoopSteamTestLog;
        H = &fallbackHost;
    }
    const DWORD prevMainTid = g_mainThreadId.load(std::memory_order_acquire);
    const bool prevShuttingDown = s_shuttingDown;
    const bool prevApiShutDown = s_steamApiShutDown.load(std::memory_order_acquire);
    const bool prevHostingOpen = s_isHostingOpen;
    const bool prevHostingDirty = s_hostingPresenceDirty;

    g_mainThreadId.store(GetCurrentThreadId(), std::memory_order_release);
    s_shuttingDown = false;
    s_steamApiShutDown.store(false, std::memory_order_release);

    EnterCriticalSection(&s_lock);
    ResetSteamBindingsLocked();
    s_initAttempted = false;
    s_loggedMissingSteamClient = false;
    const HMODULE fakeSteamApi = reinterpret_cast<HMODULE>(static_cast<uintptr_t>(0x71010000ULL));
    const HMODULE fakeSteamClient = reinterpret_cast<HMODULE>(static_cast<uintptr_t>(0x72020000ULL));
    s_apiMock = {};
    s_apiMock.active = true;
    s_apiMock.hSteamApi = fakeSteamApi;
    s_apiMock.hSteamClient = nullptr;
    LeaveCriticalSection(&s_lock);

    bool ok = false;
    do {
        // 1. Goldberg / emulator scenario: steam_api64 present, steamclient64 == nullptr.
        for (int i = 0; i < 10; ++i) {
            if (SteamP2P_Init() || SteamP2P_IsAvailable() || SteamP2P_IsLoggedOn()) {
                break;
            }
            SteamP2P_SetHostingPresence(true, 1, 4, 0);
            SteamP2P_FrameTick();
        }
        if (!RunBgSteamProbeThreadForTest()) break;
        if (s_apiMock.registerCount != 0u ||
            s_apiMock.unregisterCount != 0u ||
            s_apiMock.clearRpCount != 0u ||
            s_apiMock.setRpCount != 0u ||
            s_callbacksRegistered) {
            break;
        }

        // 2. Real Steam scenario: off-thread calls must NEVER register callbacks or mutate Rich Presence.
        EnterCriticalSection(&s_lock);
        s_apiMock.hSteamClient = fakeSteamClient;
        LeaveCriticalSection(&s_lock);

        if (!RunBgSteamProbeThreadForTest()) break;
        if (s_apiMock.registerCount != 0u ||
            s_apiMock.clearRpCount != 0u ||
            s_apiMock.setRpCount != 0u ||
            s_callbacksRegistered) {
            break;
        }

        // 3. Main-thread init across 10 calls: registers 3 callbacks once, never overwrites in place.
        bool mainInitOk = true;
        for (int i = 0; i < 10; ++i) {
            if (!SteamP2P_Init() || !SteamP2P_IsAvailable()) {
                mainInitOk = false;
                break;
            }
        }
        if (!mainInitOk ||
            s_apiMock.registerCount != 3u ||
            s_apiMock.unregisterCount != 0u ||
            !s_callbacksRegistered ||
            s_cbP2PRequest.vtable != s_callbackVtable ||
            (s_cbP2PRequest.flags & kSteamCallbackFlagRegistered) == 0u) {
            break;
        }

        // 4. If steamclient64 disappears while bound steam_api64 remains, ResetSteamBindingsLocked
        // MUST still call UnregisterCallback x3 (never gating unregister on steamclient64!).
        EnterCriticalSection(&s_lock);
        s_apiMock.hSteamClient = nullptr;
        LeaveCriticalSection(&s_lock);

        if (SteamP2P_IsAvailable() ||
            s_callbacksRegistered ||
            s_apiMock.unregisterCount != 3u ||
            (s_cbP2PRequest.flags & kSteamCallbackFlagRegistered) != 0u) {
            break;
        }

        ok = true;
    } while (false);

    EnterCriticalSection(&s_lock);
    (void)DrainPendingCallbackUnregisterLocked();
    ResetSteamBindingsLocked();
    s_apiMock = {};
    s_initAttempted = false;
    s_loggedMissingSteamClient = false;
    s_isHostingOpen = prevHostingOpen;
    s_hostingPresenceDirty = prevHostingDirty;
    LeaveCriticalSection(&s_lock);

    s_steamApiShutDown.store(prevApiShutDown, std::memory_order_release);
    s_shuttingDown = prevShuttingDown;
    g_mainThreadId.store(prevMainTid, std::memory_order_release);
    H = prevHost;
    return ok;
}
