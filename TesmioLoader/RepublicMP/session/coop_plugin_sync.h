// SPDX-License-Identifier: GPL-3.0-only
// Tier-2 Co-op Plugin SDK Runtime (TSM_SERVICE_COOP_SYNC):
// - Deterministic plugin registry sorted canonically by 64-bit FNV-1a pluginIdHash
// - Singleplayer immediate command execution vs Co-op LS_CMD_PLUGIN_OPAQUE lockstep routing
// - TwoStates (Mode=1) HOST_ONLY, CHECK_TERRITORY, and CHARGE_TREASURY boundary enforcement
// - RPMPPLG1 (tesmio_plugins_state.bin) save/load persistence with IEEE CRC32 & net-version checks
// - Combined & per-plugin StateHash + DESYNC_DUMP[plugin:<id>] attribution
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <vector>
#include "tesmio_plugin.h"
#include "tesmio_coop_api.h"
#include "../lockstep/commands.h"

#define COOP_PLUGIN_STATE_FILENAME "tesmio_plugins_state.bin"
#define COOP_PLUGIN_STATE_MAGIC    "RPMPPLG1"
#define COOP_PLUGIN_STATE_VERSION  1u
#define COOP_PLUGIN_ID_CAP         48u
#define COOP_PLUGIN_MAX_REGISTERED 64u

#pragma pack(push, 1)
struct CoopPluginStateFileHeader {
    char     magic[8];          // "RPMPPLG1"
    uint32_t formatVersion;     // COOP_PLUGIN_STATE_VERSION (1)
    uint32_t chunkCount;        // number of CoopPluginStateChunkHeader + payload blocks
};
static_assert(sizeof(CoopPluginStateFileHeader) == 16, "CoopPluginStateFileHeader must be 16 bytes");

struct CoopPluginStateChunkHeader {
    char     pluginId[48];      // NUL-padded canonical lowercase ASCII pluginId
    uint32_t pluginNetVersion;  // plugin's pluginNetVersion at save time
    uint32_t byteLen;           // <= TSM_COOP_MAX_STATE_BYTES (256 KB)
    uint32_t crc32;             // IEEE CRC32 of payload[0..byteLen)
};
static_assert(sizeof(CoopPluginStateChunkHeader) == 60, "CoopPluginStateChunkHeader must be 60 bytes");

struct CoopPluginPeerHashEntry {
    char     pluginId[48];
    uint32_t pluginNetVersion;
    uint64_t stateHash;
};
static_assert(sizeof(CoopPluginPeerHashEntry) == 60, "CoopPluginPeerHashEntry must be 60 bytes");
#pragma pack(pop)

// Binds host table and publishes TSM_SERVICE_COOP_SYNC via host->provide in TsmPluginInit.
void CoopPluginSync_Bind(const TsmHost* host);
bool CoopPluginSync_ProvideService(const TsmHost* host);
const TsmCoopSyncApi_v1* CoopPluginSync_GetApi(void);

// Canonical lowercase ASCII pluginId validation (1..47 safe stem chars) & 64-bit FNV-1a hash.
bool     CoopPluginSync_NormalizePluginId(const char* rawId, char outNorm[48]);
uint64_t CoopPluginSync_HashNormalizedId(const char* normId);
bool     CoopPluginSync_ParseAndHashPluginId(const char* rawId, char outNorm[48], uint64_t* outHash);

// Registry inspection for ModSync & quarantine.
size_t CoopPluginSync_GetRegisteredCount(void);
size_t CoopPluginSync_GetActiveRegisteredCount(void);
bool   CoopPluginSync_IsPluginRegistered(const char* pluginId);
size_t CoopPluginSync_BuildRegisteredCsv(char* outCsv, size_t maxLen);

// Session lifecycle reset (invoked deterministically from Determinism_Restart()).
void CoopPluginSync_NotifySessionReset(uint64_t seed, bool isCoop, int gameMode);

// Lockstep LS_CMD_PLUGIN_OPAQUE sanitization (anti-spoof on Host remote ordering) & tick-boundary apply.
// senderPlayerId: 1 = Host, 2..10 = Client #2..#10 (0 = fallback to packet header);
// stateOwner: 1..2 (TwoStates republic; <1 = derive legacy 2-state owner from senderPlayerId).
bool CoopPluginSync_SanitizeRemoteOpaqueCommand(void* data, size_t size, int senderPlayerId, int stateOwner = -1);
bool CoopPluginSync_ApplyOpaqueCommand(const void* data, size_t size, int senderPlayerId = 0, int stateOwner = -1);

// RPMPPLG1 (tesmio_plugins_state.bin) persistence in co-op save folders & SaveDelta zips.
bool CoopPluginSync_SerializeStateBlob(std::vector<uint8_t>& outBlob, size_t* outChunkCount = nullptr);
bool CoopPluginSync_DeserializeStateBlob(const void* data, size_t len, size_t* outLoadedCount = nullptr);
bool CoopPluginSync_HasSavedStateInDir(const char* saveDir);
bool CoopPluginSync_SaveToDir(const char* saveDir);
bool CoopPluginSync_LoadFromDir(const char* saveDir);
void CoopPluginSync_TryLoadPostWorldLoad(const uint8_t* exeBase);

// StateHash & DESYNC_DUMP[plugin:<id>] attribution.
uint64_t CoopPluginSync_ComputeCombinedStateHash(void);
void     CoopPluginSync_LogDesyncBreakdown(unsigned long long tick);
void     CoopPluginSync_AppendDesyncPeerTail(std::vector<uint8_t>& ioPacket);
void     CoopPluginSync_LogPeerDesyncComparison(unsigned long long tick, const void* tailData, size_t tailLen);

// Unit test cleanup & fault-counter seams.
void     CoopPluginSync_ResetRegistryForTest(void);
uint64_t CoopPluginSync_GetCallbackFaultCountForTest(void);
