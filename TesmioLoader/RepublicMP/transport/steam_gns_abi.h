// SPDX-License-Identifier: GPL-3.0-only
// Minimal binary-compatible Win64 ABI definitions and vtable dispatch helpers for
// SteamNetworkingSockets012 and SteamNetworkingUtils004 (Steamworks SDK v1.57-v1.60).
// Resolved dynamically via steam_api64.dll's SteamInternal_FindOrCreateUserInterface
// without requiring any external Steamworks SDK headers or import libs.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace steam_gns {

static constexpr const char* kSocketsInterfaceVersion = "SteamNetworkingSockets012";
static constexpr const char* kUtilsInterfaceVersion = "SteamNetworkingUtils004";

using HSteamNetConnection = uint32_t;
using HSteamListenSocket = uint32_t;
using SteamNetworkingPOPID = uint32_t;
using SteamNetworkingMicroseconds = int64_t;

static constexpr HSteamNetConnection kInvalidConnection = 0u;
static constexpr HSteamListenSocket kInvalidListenSocket = 0u;

static constexpr int32_t kEResultOK = 1;
static constexpr int32_t kEResultLimitExceeded = 25;

enum ESteamNetworkingIdentityType : int32_t {
    kIdentityType_Invalid = 0,
    kIdentityType_SteamID = 16,
};

enum ESteamNetworkingConnectionState : int32_t {
    kConnState_None = 0,
    kConnState_Connecting = 1,
    kConnState_FindingRoute = 2,
    kConnState_Connected = 3,
    kConnState_ClosedByPeer = 4,
    kConnState_ProblemDetectedLocally = 5,
};

enum ESteamNetworkingAvailability : int32_t {
    kAvail_CannotTry = -102,
    kAvail_Failed = -101,
    kAvail_Previously = -100,
    kAvail_Retrying = -10,
    kAvail_NeverTried = 1,
    kAvail_Waiting = 2,
    kAvail_Attempting = 3,
    kAvail_Current = 100,
};

enum ESteamNetworkingConfigScope : int32_t {
    kConfigScope_Global = 1,
    kConfigScope_SocketsInterface = 2,
    kConfigScope_ListenSocket = 3,
    kConfigScope_Connection = 4,
};

enum ESteamNetworkingConfigDataType : int32_t {
    kConfigType_Int32 = 1,
    kConfigType_Int64 = 2,
    kConfigType_Float = 3,
    kConfigType_String = 4,
    kConfigType_Ptr = 5,
};

enum ESteamNetworkingConfigValue : int32_t {
    kConfig_SendBufferSize = 9,
    kConfig_SendRateMin = 10,
    kConfig_SendRateMax = 11,
    kConfig_NagleTime = 12,
    kConfig_TimeoutInitial = 24,
    kConfig_TimeoutConnected = 25,
    kConfig_RecvBufferSize = 47,
    kConfig_RecvBufferMessages = 48,
    kConfig_RecvMaxMessageSize = 49,
    kConfig_P2P_STUN_ServerList = 103,
    kConfig_P2P_Transport_ICE_Enable = 104,
    kConfig_P2P_Transport_ICE_Penalty = 105,
    kConfig_P2P_Transport_SDR_Penalty = 106,
    kConfig_Callback_ConnectionStatusChanged = 201,
};

static constexpr int32_t kIceEnable_All = 0x7fffffff;
static constexpr int32_t kDefaultSdrPenaltyMs = 50;
static constexpr int32_t kMaxRecvMessageSizeBytes = 1024 * 1024;
static constexpr const char* kDefaultStunServerList =
    "155.133.252.40:3478,stun.l.google.com:19302,stun1.l.google.com:19302,stun.cloudflare.com:3478";

static constexpr int kSend_Unreliable = 0;
static constexpr int kSend_NoNagle = 1;
static constexpr int kSend_NoDelay = 4;
static constexpr int kSend_Reliable = 8;
static constexpr int kSend_ReliableNoNagle = kSend_Reliable | kSend_NoNagle;
static constexpr int kMaxMessageSizeSend = 512 * 1024;

static constexpr int kConnInfoFlag_Relayed = 16;

#pragma pack(push, 1)
struct SteamNetworkingIPAddr {
    uint8_t m_ipv6[16];
    uint16_t m_port;
};

struct SteamNetworkingIdentity {
    ESteamNetworkingIdentityType m_eType;
    int32_t m_cbSize;
    union {
        uint64_t m_steamID64;
        SteamNetworkingIPAddr m_ip;
        uint32_t m_reserved[32];
    };

    void SetSteamID64(uint64_t steamId)
    {
        memset(this, 0, sizeof(*this));
        m_eType = kIdentityType_SteamID;
        m_cbSize = static_cast<int32_t>(sizeof(m_steamID64));
        m_steamID64 = steamId;
    }

    uint64_t GetSteamID64() const
    {
        return (m_eType == kIdentityType_SteamID && m_cbSize == static_cast<int32_t>(sizeof(m_steamID64)))
            ? m_steamID64
            : 0ULL;
    }
};
#pragma pack(pop)

static_assert(sizeof(SteamNetworkingIPAddr) == 18, "SteamNetworkingIPAddr size mismatch");
static_assert(sizeof(SteamNetworkingIdentity) == 136, "SteamNetworkingIdentity size mismatch");

#pragma pack(push, 8)
struct SteamNetConnectionInfo_t {
    SteamNetworkingIdentity m_identityRemote;
    int64_t m_nUserData;
    HSteamListenSocket m_hListenSocket;
    SteamNetworkingIPAddr m_addrRemote;
    uint16_t m__pad1;
    SteamNetworkingPOPID m_idPOPRemote;
    SteamNetworkingPOPID m_idPOPRelay;
    int32_t m_eState;
    int32_t m_eEndReason;
    char m_szEndDebug[128];
    char m_szConnectionDescription[128];
    int32_t m_nFlags;
    uint32_t reserved[63];
};

struct SteamNetConnectionRealTimeStatus_t {
    int32_t m_eState;
    int32_t m_nPing;
    float m_flConnectionQualityLocal;
    float m_flConnectionQualityRemote;
    float m_flOutPacketsPerSec;
    float m_flOutBytesPerSec;
    float m_flInPacketsPerSec;
    float m_flInBytesPerSec;
    int32_t m_nSendRateBytesPerSecond;
    int32_t m_cbPendingUnreliable;
    int32_t m_cbPendingReliable;
    int32_t m_cbSentUnackedReliable;
    SteamNetworkingMicroseconds m_usecQueueTime;
    uint32_t reserved[16];
};

struct SteamNetConnectionStatusChangedCallback_t {
    HSteamNetConnection m_hConn;
    SteamNetConnectionInfo_t m_info;
    int32_t m_eOldState;
};

struct SteamRelayNetworkStatus_t {
    int32_t m_eAvail;
    int32_t m_bPingMeasurementInProgress;
    int32_t m_eAvailNetworkConfig;
    int32_t m_eAvailAnyRelay;
    char m_debugMsg[256];
};
#pragma pack(pop)

struct SteamNetworkingMessage_t {
    void* m_pData;
    int32_t m_cbSize;
    HSteamNetConnection m_conn;
    SteamNetworkingIdentity m_identityPeer;
    int64_t m_nConnUserData;
    SteamNetworkingMicroseconds m_usecTimeReceived;
    int64_t m_nMessageNumber;
    void (*m_pfnFreeData)(SteamNetworkingMessage_t* pMsg);
    void (*m_pfnRelease)(SteamNetworkingMessage_t* pMsg);
    int32_t m_nChannel;
    int32_t m_nFlags;
    int64_t m_nUserData;
    uint16_t m_idxLane;
    uint16_t _pad1__;

    void Release()
    {
        if (m_pfnRelease) {
            m_pfnRelease(this);
        }
    }
};

#if defined(__clang__)
#define STEAM_GNS_OFFSETOF(st, m) __builtin_offsetof(st, m)
#else
#define STEAM_GNS_OFFSETOF(st, m) offsetof(st, m)
#endif

static_assert(STEAM_GNS_OFFSETOF(SteamNetConnectionInfo_t, m_nUserData) == 136, "ConnInfo m_nUserData offset");
static_assert(sizeof(SteamNetConnectionInfo_t) == 696, "ConnInfo size");
static_assert(STEAM_GNS_OFFSETOF(SteamNetConnectionRealTimeStatus_t, m_usecQueueTime) == 48, "RealTimeStatus m_usecQueueTime offset");
static_assert(sizeof(SteamNetConnectionRealTimeStatus_t) == 120, "RealTimeStatus size");
static_assert(STEAM_GNS_OFFSETOF(SteamNetConnectionStatusChangedCallback_t, m_info) == 8, "StatusChanged m_info offset");
static_assert(sizeof(SteamNetConnectionStatusChangedCallback_t) == 712, "StatusChanged size");
static_assert(sizeof(SteamRelayNetworkStatus_t) == 272, "RelayStatus size");
static_assert(STEAM_GNS_OFFSETOF(SteamNetworkingMessage_t, m_pfnRelease) == 184, "Message m_pfnRelease offset");
static_assert(sizeof(SteamNetworkingMessage_t) == 216, "Message size");
#undef STEAM_GNS_OFFSETOF

using FnConnStatusChanged = void (*)(SteamNetConnectionStatusChangedCallback_t* pInfo);

template <typename Fn>
inline Fn VtblFn(void* iface, size_t slot)
{
    void** vtbl = *reinterpret_cast<void***>(iface);
    return reinterpret_cast<Fn>(vtbl[slot]);
}

// ISteamNetworkingSockets012 vtable dispatchers
inline HSteamListenSocket Sockets_CreateListenSocketP2P(void* iface, int localVirtualPort, int nOptions, const void* pOptions)
{
    using Fn = HSteamListenSocket (*)(void*, int, int, const void*);
    return VtblFn<Fn>(iface, 2)(iface, localVirtualPort, nOptions, pOptions);
}

inline HSteamNetConnection Sockets_ConnectP2P(void* iface, const SteamNetworkingIdentity& remote, int remoteVirtualPort, int nOptions, const void* pOptions)
{
    using Fn = HSteamNetConnection (*)(void*, const SteamNetworkingIdentity&, int, int, const void*);
    return VtblFn<Fn>(iface, 3)(iface, remote, remoteVirtualPort, nOptions, pOptions);
}

inline int32_t Sockets_AcceptConnection(void* iface, HSteamNetConnection hConn)
{
    using Fn = int32_t (*)(void*, HSteamNetConnection);
    return VtblFn<Fn>(iface, 4)(iface, hConn);
}

inline bool Sockets_CloseConnection(void* iface, HSteamNetConnection hConn, int reason, const char* pszDebug, bool bEnableLinger)
{
    using Fn = bool (*)(void*, HSteamNetConnection, int, const char*, bool);
    return VtblFn<Fn>(iface, 5)(iface, hConn, reason, pszDebug, bEnableLinger);
}

inline bool Sockets_CloseListenSocket(void* iface, HSteamListenSocket hSock)
{
    using Fn = bool (*)(void*, HSteamListenSocket);
    return VtblFn<Fn>(iface, 6)(iface, hSock);
}

inline int32_t Sockets_SendMessageToConnection(void* iface, HSteamNetConnection hConn, const void* pData, uint32_t cbData, int nSendFlags, int64_t* pOutMsgNum)
{
    using Fn = int32_t (*)(void*, HSteamNetConnection, const void*, uint32_t, int, int64_t*);
    return VtblFn<Fn>(iface, 11)(iface, hConn, pData, cbData, nSendFlags, pOutMsgNum);
}

inline int32_t Sockets_FlushMessagesOnConnection(void* iface, HSteamNetConnection hConn)
{
    using Fn = int32_t (*)(void*, HSteamNetConnection);
    return VtblFn<Fn>(iface, 13)(iface, hConn);
}

inline int Sockets_ReceiveMessagesOnConnection(void* iface, HSteamNetConnection hConn, SteamNetworkingMessage_t** ppOutMessages, int nMaxMessages)
{
    using Fn = int (*)(void*, HSteamNetConnection, SteamNetworkingMessage_t**, int);
    return VtblFn<Fn>(iface, 14)(iface, hConn, ppOutMessages, nMaxMessages);
}

inline bool Sockets_GetConnectionInfo(void* iface, HSteamNetConnection hConn, SteamNetConnectionInfo_t* pInfo)
{
    using Fn = bool (*)(void*, HSteamNetConnection, SteamNetConnectionInfo_t*);
    return VtblFn<Fn>(iface, 15)(iface, hConn, pInfo);
}

inline int32_t Sockets_GetConnectionRealTimeStatus(void* iface, HSteamNetConnection hConn, SteamNetConnectionRealTimeStatus_t* pStatus, int nLanes, void* pLanes)
{
    using Fn = int32_t (*)(void*, HSteamNetConnection, SteamNetConnectionRealTimeStatus_t*, int, void*);
    return VtblFn<Fn>(iface, 16)(iface, hConn, pStatus, nLanes, pLanes);
}

inline void Sockets_RunCallbacks(void* iface)
{
    using Fn = void (*)(void*);
    VtblFn<Fn>(iface, 41)(iface);
}

// ISteamNetworkingUtils004 vtable dispatchers
inline ESteamNetworkingAvailability Utils_GetRelayNetworkStatus(void* iface, SteamRelayNetworkStatus_t* pDetails)
{
    using Fn = ESteamNetworkingAvailability (*)(void*, SteamRelayNetworkStatus_t*);
    return VtblFn<Fn>(iface, 1)(iface, pDetails);
}

inline bool Utils_CheckPingDataUpToDate(void* iface, float flMaxAgeSeconds)
{
    using Fn = bool (*)(void*, float);
    return VtblFn<Fn>(iface, 7)(iface, flMaxAgeSeconds);
}

inline SteamNetworkingMicroseconds Utils_GetLocalTimestamp(void* iface)
{
    using Fn = SteamNetworkingMicroseconds (*)(void*);
    return VtblFn<Fn>(iface, 12)(iface);
}

inline bool Utils_SetConfigValue(void* iface, ESteamNetworkingConfigValue eValue, ESteamNetworkingConfigScope eScopeType, intptr_t scopeObj, ESteamNetworkingConfigDataType eDataType, const void* pArg)
{
    using Fn = bool (*)(void*, int32_t, int32_t, intptr_t, int32_t, const void*);
    return VtblFn<Fn>(iface, 16)(iface, static_cast<int32_t>(eValue), static_cast<int32_t>(eScopeType), scopeObj, static_cast<int32_t>(eDataType), pArg);
}

inline int32_t Utils_GetConfigValue(void* iface, ESteamNetworkingConfigValue eValue, ESteamNetworkingConfigScope eScopeType, intptr_t scopeObj, ESteamNetworkingConfigDataType* pOutDataType, void* pResult, size_t* cbResult)
{
    using Fn = int32_t (*)(void*, int32_t, int32_t, intptr_t, int32_t*, void*, size_t*);
    return VtblFn<Fn>(iface, 17)(iface, static_cast<int32_t>(eValue), static_cast<int32_t>(eScopeType), scopeObj, reinterpret_cast<int32_t*>(pOutDataType), pResult, cbResult);
}

} // namespace steam_gns
