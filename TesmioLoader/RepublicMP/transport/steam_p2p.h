// SPDX-License-Identifier: GPL-3.0-only
// Steamworks P2P transport & Friends/Rich-Presence integration for RepublicMP.
// Dynamically binds to the game's already-loaded steam_api64.dll so no external
// Steamworks SDK .lib is required at build time.
#pragma once

#include "tesmio_plugin.h"
#include <winsock2.h>
#include <stdint.h>
#include <stddef.h>
#include <string>
#include <vector>

struct SteamFriendEntry {
    uint64_t steamId;
    char name[64];
    bool inThisGame;
    bool isHosting;
    int personaState; // 0=Offline, 1=Online, 2=Busy, 3=Away, 4=Snooze, ...
    char connectString[128];
    uint8_t curPlayers = 0;
    uint8_t maxPlayers = 0;
    uint8_t twoStatesMode = 0;
};

void SteamP2P_Bind(const TsmHost* host);

// Initializes dynamic bindings to steam_api64.dll and registers P2P / Join callbacks.
bool SteamP2P_Init();

// True if steam_api64.dll is loaded, running, and the user is logged into Steam.
bool SteamP2P_IsLoggedOn();

// True if steam_api64.dll is loaded, P2P bindings are initialized, and the user is logged into Steam.
bool SteamP2P_IsAvailable();

// Local player's 64-bit SteamID (e.g. 76561198000000000) and persona name.
uint64_t SteamP2P_GetLocalSteamId();
const char* SteamP2P_GetLocalPersonaName();
std::string SteamP2P_GetLocalPersonaNameCopy();

// Refreshes and returns the list of Steam friends currently playing W&R (AppID 784150)
// and actively hosting an open Co-op server.
void SteamP2P_GetOnlineFriends(std::vector<SteamFriendEntry>& outFriends);

// Returns true (and clears the flag) if a P2P host probe reply arrived since the last check.
bool SteamP2P_ConsumeHostProbeDirty();

// Resets cached P2P friend host probe replies so fresh pings are sent cleanly.
void SteamP2P_ResetHostProbes();

// Pure decision helper: true only when Rich Presence indicates the friend is hosting,
// the per-peer probe interval has elapsed, and no recent legacy error=4 cooldown is active.
bool SteamP2P_ShouldProbeFriendHost(bool rpHosting, ULONGLONG nowMs,
                                    ULONGLONG lastPingSentMs, ULONGLONG lastFailMs);

// Pure decision helper combining Steam Rich Presence with recent P2P probe PONG replies.
bool SteamP2P_ResolveFriendHostingState(bool rpHosting, bool hasPong, bool pongIsOpen,
                                        ULONGLONG pongAgeMs, ULONGLONG pingSentTick,
                                        ULONGLONG pongRecvTick);

// Sends a Steam game invite to a friend.
bool SteamP2P_InviteFriend(uint64_t friendSteamId);

// Updates Steam Rich Presence so friends can click "Join Game" in the Steam overlay.
void SteamP2P_SetHostingPresence(bool hosting, uint8_t curPlayers = 1,
                                 uint8_t maxPlayers = 2, uint8_t twoStatesMode = 0);

// Checks if the user clicked "Join Game" in Steam Friends / accepted an invite.
// If true, writes "steam:<SteamID64>" into outTarget and clears the pending flag.
bool SteamP2P_ConsumePendingJoin(char* outTarget, size_t outSize);
void SteamP2P_SetPendingJoinForTest(const char* target);

// Parses a target string ("steam:7656119...", or raw 17-digit SteamID64 "7656119...")
// and returns the 64-bit SteamID, or 0 if the string is a regular IPv4 address.
uint64_t SteamP2P_ParseTargetSteamId(const char* target);

// Virtual SOCKET helpers used by transport/network.cpp.
bool SteamP2P_IsSteamSocket(SOCKET s);
bool SteamP2P_IsGnsSocket(SOCKET s);

// Polls once (non-blocking) for an incoming Steam P2P connection on `port`.
// Returns a virtual SOCKET on success, or INVALID_SOCKET if none is ready yet.
SOCKET SteamP2P_TryAcceptOne(unsigned short port, DWORD ioTimeoutMs);

// Pre-accepts P2P sessions from online friends and flushes stale packets on `port`.
void SteamP2P_PrepareAccept(unsigned short port);

// Closes and removes any GNS listen socket bound to `port` (e.g. when server hits maxPlayers).
void SteamP2P_CloseListenSocket(unsigned short port);

// Connects to `remoteSteamId` on channel `port` over Steam P2P.
SOCKET SteamP2P_Connect(uint64_t remoteSteamId, unsigned short port,
                        DWORD connectTimeoutMs, DWORD ioTimeoutMs,
                        volatile bool* cancelFlag);

// Pure helper computing how much of connectTimeoutMs is allocated to GNS before
// falling back to legacy ISteamNetworking005 (accounting for cold SDR warmup).
DWORD SteamP2P_ComputeGnsConnectBudgetMs(DWORD connectTimeoutMs, bool legacyAvail, bool sdrReady);

bool SteamP2P_SendExact(SOCKET s, const void* data, size_t size);
void SteamP2P_SetBulkMode(SOCKET s, bool enabled);
// Permanently promotes a virtual Steam P2P socket (e.g. upgraded from channel 5556)
// to low-latency Lockstep mode (disables bulk buffering, ignores future SetBulkMode(true),
// clears I/O timeout, and prioritizes per-frame callback/packet pumping).
void SteamP2P_MarkSocketLowLatency(SOCKET s);
bool SteamP2P_FlushSend(SOCKET s, DWORD timeoutMs);
bool SteamP2P_RecvExact(SOCKET s, void* data, size_t size, volatile bool* cancelFlag = nullptr);
int SteamP2P_RecvSome(SOCKET s, void* data, size_t maxBytes, volatile bool* cancelFlag = nullptr);
int SteamP2P_PollReadable(SOCKET s, DWORD timeoutMs, size_t minBytes = 1);
bool SteamP2P_PeerGone(SOCKET s);
void SteamP2P_ShutdownSocket(SOCKET s);
void SteamP2P_CloseSocket(SOCKET s);
void SteamP2P_GetPeerName(SOCKET s, char* out, size_t outSize);

// Called once per frame on the main thread to run Steam callbacks and pump packets.
void SteamP2P_FrameTick();

// Unregisters Steam P2P callbacks (1202, 1203, 337) during session teardown.
void SteamP2P_UnregisterCallbacks();

// Idempotent pre-SteamAPI_Shutdown teardown: unregisters callbacks and closes GNS handles
// while steamclient64.dll is still mapped, then permanently gates off GNS/Steam API calls.
void SteamP2P_OnBeforeSteamApiShutdown(void);
bool SteamP2P_IsSteamApiShutDown(void);
bool SteamP2P_IsInterfaceVtableMapped(const void* iface);

// Queries live P2P session state (connection active, SDR relay flag, send queue bytes).
void SteamP2P_GetPerfStats(bool* outConnected, bool* outUsingRelay, int32_t* outQueuedBytes);

// Queries real-time per-socket GNS or legacy P2P stats (connected, relay flag, queued bytes, ping ms).
bool SteamP2P_GetSocketPerfStats(SOCKET s, bool* outConnected, bool* outUsingRelay,
                                 int32_t* outQueuedBytes, int32_t* outPingMs);

// Formats live transport diagnostics (GNS or legacy P2P) for virtual socket `s`.
bool SteamP2P_FormatSocketDiag(SOCKET s, char* out, size_t outCap);

// Test-only hooks for exercising SteamSocketSlot ring buffer, TLS scratch reuse, and slotCv
// without steam_api64.dll in republicmp_tests.exe.
SOCKET SteamP2P_CreateTestSocketForTest(uint64_t remoteSteamId, unsigned short port,
                                        uint32_t connId, DWORD ioTimeoutMs, bool connected);
void SteamP2P_InjectTestFrameForTest(uint64_t senderSteamId, uint8_t frameType,
                                     unsigned short port, uint32_t connId,
                                     const void* payload, uint32_t payloadLen);
bool SteamP2P_GetSlotBufferStatsForTest(SOCKET s, size_t* outSize, size_t* outCap, size_t* outHead);
bool SteamP2P_TestScratchAndDispatchForTest(SOCKET s, const void* payload, uint32_t payloadLen,
                                            uint32_t oversizedMsgSize,
                                            const void** outSendPtr, size_t* outSendCap,
                                            const void** outRecvPtr, size_t* outRecvCap);
bool SteamP2P_GetEffectiveSendPolicyForTest(SOCKET s, uint32_t* outChunk,
                                            int32_t* outQueueCap, int* outSendType,
                                            uint32_t payloadBytes = 65536u,
                                            int* outPumpMaxFrames = nullptr);
void SteamP2P_SimulateShutdownBulkClearForTest();

// Test-only hooks for exercising SteamNetworkingSockets012 / SteamNetworkingUtils004
// with an in-process mock vtable without requiring steam_api64.dll.
void SteamP2P_SetMockGnsForTest(void* socketsIface, void* utilsIface);
SOCKET SteamP2P_CreateTestGnsSocketForTest(uint64_t remoteSteamId, unsigned short port,
                                           uint32_t gnsConn, DWORD ioTimeoutMs, bool connected);
void SteamP2P_InvokeGnsStatusCbForTest(const void* statusChangedCb);
void SteamP2P_InvokeLegacyConnectFailForTest(uint64_t remoteSteamId, uint8_t errCode,
                                             bool* outHasActiveSlot, bool* outClosedSession,
                                             unsigned long* outCooldownMs);
void SteamP2P_SimulatePostSteamApiShutdownForTest(bool shutDown);
bool SteamP2P_IsInterfaceVtableMappedForTest(const void* iface);

// Stage 2 TDD helper verifying Goldberg/emulator (steam_api64 without steamclient64)
// idempotency, main-thread callback/RichPresence guards, and clean UnregisterCallback teardown.
bool SteamP2P_TestEmulatorNoSteamClientIdempotency();
