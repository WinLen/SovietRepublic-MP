// SPDX-License-Identifier: GPL-3.0-only
// Host-Authoritative Steam Workshop Mod Synchronization for RepublicMP Co-op:
// - Inspects save header.bin / headerE.bin to find Workshop items used in a save.
// - Pre-save handshake executes before world save: Host transmits required Workshop
//   manifest, Client checks disk. If missing mods exist, Client starts non-blocking
//   batch ISteamUGC download, Host stays in SESSION_HOST_LISTENING without saving/packing.
// - In-game Soviet UI confirmation & progress modal displays missing mods before
//   subscribing, tracks real aggregate Steam UGC download status with stall detection,
//   and at 100% offers one-click game restart (ModSync_RestartGameNow).
// - Strict Dual-Layer Ban:
//     * Layer 1: In-place partition & sort of SOVIET_WORKSHOP_MANAGER vector (WORKSHOP_MGR_PTR_RVA 0xA2C368),
//       keeping allowed IDs + pure text localization (WORKSHOP_ITEMTYPE_TEXT = 0),
//       excluding disabled/DLC-incompatible items, and restoring on session end.
//     * Layer 2: Action hook guards in local_builds.cpp, build_sync.cpp, purchase.cpp,
//       cargo_settings.cpp, line_accept.cpp, and world_refs.cpp rejecting
//       uninstalled/DLC-incompatible Workshop items with 1500ms debounced localized red toasts.
#pragma once

#include "tesmio_plugin.h"
#include "../core/version.h"
#include "../transport/network.h"
#include <stdint.h>
#include <stddef.h>
#include <vector>

// RPMPMOD4 wire protocol limits and capability flags
static constexpr uint32_t MODSYNC_MAX_MOD_COUNT              = 4096u;
static constexpr uint32_t MODSYNC_MAX_PLUGIN_COUNT           = 32u;
static constexpr uint32_t MODSYNC_MAX_PLUGIN_INI_BYTES       = 65536u;
static constexpr uint32_t MODSYNC_MAX_TOTAL_PLUGIN_INI_BYTES = 512u * 1024u;

static constexpr uint32_t MODSYNC_PLUGIN_CAP_COOP_SYNC = (1u << 0); // bit 0: uses TSM_SERVICE_COOP_SYNC
static constexpr uint32_t MODSYNC_PLUGIN_CAP_VALID_SIG = (1u << 1); // bit 1: has valid Tesmio .dll.sig

// WireModManifestHeader::packMode bitfield encoding (preserves 276-byte RPMPMOD4 header size):
//   bits  0..7 : ModPackMode (0..2)
//   bits  8..30: Host's installed DLC bitmask (when bit 31 is set)
//   bit  31    : 1 when Host's installed DLC bitmask is encoded in bits 8..30
static constexpr uint32_t MODSYNC_WIRE_PACKMODE_MASK         = 0xFFu;
static constexpr unsigned MODSYNC_WIRE_HOST_DLC_SHIFT        = 8u;
static constexpr uint32_t MODSYNC_WIRE_HOST_DLC_VALUE_MASK   = 0x007FFFFFu;
static constexpr uint32_t MODSYNC_WIRE_PACKMODE_HAS_HOST_DLC = (1u << 31);

#pragma pack(push, 1)
struct WireModManifestHeader {
    char     magic[8];       // "RPMPMOD4"
    uint32_t packMode;       // ModPackMode (0=HostOnly, 1=SaveOnly, 2=VanillaOnly)
    uint32_t modCount;       // Number of WireModEntry records from Host (<= 4096)
    uint32_t pluginCount;    // Number of WirePluginEntryV4 records from Host (<= 32)
    char     enabledPluginsCsv[256];
};

struct WireModEntry {
    uint64_t id;
    uint8_t  isWip;
    uint8_t  itemType;
    char     title[64];
};

struct WirePluginEntryV4 {
    char     id[48];
    uint8_t  dllSha256[32];
    uint64_t workshopFileId;   // 0 if local/non-Workshop; resolved if plugin DLL matches installed Workshop folder
    uint32_t tesmioApiVersion;
    uint32_t capabilityFlags;  // bit 0: uses TSM_SERVICE_COOP_SYNC, bit 1: has valid Tesmio .dll.sig
    uint32_t riskFlags;        // TSM_PLUGIN_RISK_* from TSM_SERVICE_PLUGINS_V2
    uint32_t iniByteSize;      // <= 65536, normalized LF/raw bytes up to 64 KB
};

enum ModSyncStatus : uint32_t {
    MOD_SYNC_STATUS_OK      = 0,
    MOD_SYNC_STATUS_MISSING = 1,
    MOD_SYNC_STATUS_ERROR   = 2,
};

struct WireModSyncResponse {
    char     magic[8];       // "RPMPRESP"
    uint32_t status;         // ModSyncStatus
    uint32_t missingCount;   // N missing mods
    char     details[64];
};
#pragma pack(pop)

static_assert(sizeof(WireModManifestHeader) == 276, "WireModManifestHeader size contract");
static_assert(sizeof(WireModEntry) == 74, "WireModEntry size contract");
static_assert(sizeof(WirePluginEntryV4) == 104, "WirePluginEntryV4 size contract");
static_assert(sizeof(WireModSyncResponse) == 80, "WireModSyncResponse size contract");

struct ModSyncPluginManifestItem {
    WirePluginEntryV4    entry;
    std::vector<uint8_t> iniBytes;
};

struct SessionModManifestSnapshot {
    bool     valid = false;
    uint32_t commonDlcMask = 0xFFFFFFFFu;
    bool     dlcFiltered = false;
    WireModManifestHeader header = {};
    std::vector<WireModEntry> mods;
    std::vector<ModSyncPluginManifestItem> plugins;
    std::vector<uint64_t> activeModIds;
};

// Engine SOVIET_WORKSHOP_ITEM::itemType (+0x0004), verified in v1.2.0.9 (0x88114B..0x881224).
enum WorkshopItemType {
    WORKSHOP_ITEMTYPE_TEXT                   = 0,
    WORKSHOP_ITEMTYPE_VEHICLESKIN            = 1,
    WORKSHOP_ITEMTYPE_VEHICLE                = 2,
    WORKSHOP_ITEMTYPE_BUILDING               = 3,
    WORKSHOP_ITEMTYPE_LANDSCAPE              = 4,
    WORKSHOP_ITEMTYPE_BUILDINGSKIN           = 5,
    WORKSHOP_ITEMTYPE_BUILDINGEDITOR_ELEMENT = 6,
    WORKSHOP_ITEMTYPE_SCRIPT                 = 7,
    WORKSHOP_ITEMTYPE_UNKNOWN                = 8,
};

enum ModPackMode {
    MOD_PACK_HOST_ONLY    = 0, // Subscribed gameplay mods of Host (+ mods in save)
    MOD_PACK_SAVE_ONLY    = 1, // Only mods referenced by the active save/world
    MOD_PACK_VANILLA_ONLY = 2, // Vanilla: 0 Workshop gameplay mods (only TEXT localization kept)
};

enum ModSyncHostResult {
    MOD_SYNC_HOST_OK = 0,
    MOD_SYNC_HOST_CLIENT_MISSING = 1,
    MOD_SYNC_HOST_ERROR = 2,
};

enum ModSyncClientResult {
    MOD_SYNC_CLIENT_OK = 0,
    MOD_SYNC_CLIENT_MISSING = 1,
    MOD_SYNC_CLIENT_ERROR = 2,
};

struct ModDownloadProgress {
    bool     active;
    bool     awaitingConsent;
    bool     allCompleted;
    bool     hasFailures;
    int      completedCount;
    int      failedCount;
    int      totalCount;
    int      unavailableCount;
    float    aggregateFraction;
    char     currentTitle[128];
    char     previewList[512];
    char     failedList[512];
    uint64_t currentBytesDownloaded;
    uint64_t currentBytesTotal;
    uint64_t totalBytesDownloaded;
    uint64_t totalBytesTotal;
};

void ModSync_Bind(const TsmHost* host);
void ModSync_Init();

// Refreshes the local catalog of Workshop/WIP mods and scans the latest coop save's header.bin.
void ModSync_RefreshCatalog();
// Thread-safe catalog refresh for UI/Present threads (never mutates SOVIET_WORKSHOP_MANAGER).
void ModSync_RequestCatalogRefresh();

// Server Mod Auto-Sync Mode (persisted in republicmp_settings.ini)
ModPackMode ModSync_GetPackMode();
void        ModSync_SetPackMode(ModPackMode mode);
void        ModSync_CyclePackMode();

// Diagnostic counters
int ModSync_GetModCount();
int ModSync_GetActiveServerModCount();

// Persistence hooks called by TwoStates_LoadSettings / TwoStates_SaveSettings
void ModSync_LoadSettingsFromIni(const char* iniPath);
void ModSync_SaveSettingsToIni(const char* iniPath);

// Called on the main thread inside TwoStates_BeforeAnyWorldLoad right before o_loadWorld:
// - If isHostStart is true, auto-downloads any missing Workshop mods referenced by saveDir
//   and activates the Host's server mod filter.
// - If new mods were downloaded, refreshes SOVIET_WORKSHOP_MANAGER safely on the main thread.
void ModSync_BeforeWorldLoad(bool isHostStart, const char* saveDir);

// Pre-save handshake between Host and Client (called inside RunHostJoin / RunClientJoin
// right after DlcsMatch, before the shared world save is created).
ModSyncHostResult   ModSync_HostHandshake(SOCKET sock, const char* saveDir, char* errOut, size_t errSize);
ModSyncClientResult ModSync_ClientHandshake(SOCKET sock, char* errOut, size_t errSize);

// Immutable Host RPMPMOD4 + plugin-owned WIP snapshot built on the main thread so background
// lobby / HotJoinPreflightWorker threads serve manifests without touching live WORLD vectors.
bool              ModSync_RefreshHostManifestSnapshot(const char* saveDir = nullptr);
bool              ModSync_HasHostManifestSnapshot();
ModSyncHostResult ModSync_WriteHostManifestToSocket(SOCKET sock, char* errOut, size_t errSize,
                                                    uint32_t commonDlcMaskOverride = 0xFFFFFFFFu,
                                                    bool useDlcMaskOverride = false);

// Download consent, progress, retry, and restart controls
bool ModSync_GetDownloadProgress(ModDownloadProgress* outProgress);
bool ModSync_IsAwaitingDownloadConsent();
void ModSync_ConfirmPendingDownload();
void ModSync_DeclinePendingDownload();
void ModSync_RetryFailedDownloads();
void ModSync_TickDownloadProgress();
void ModSync_RestartGameNow();
void ModSync_RequestRestartGame();
bool ModSync_ConsumeRestartRequest();
void ModSync_CancelDownloadModal();
bool ModSync_IsDownloadActive();
bool ModSync_IsDownloadModalActive();
bool ModSync_IsDownloadModalForHost();
bool ModSync_IsRestartRequiredAfterDownload();

// SteamUGC availability & Steam-free disk fallback helpers
bool ModSync_IsSteamUgcOnline();
void ModSync_OnSteamApiShutdown(void);
bool ModSync_IsSteamApiShutDownForTest(void);
void ModSync_ResetSteamApiShutdownForTest(void);
bool ModSync_FindLocalModFolder(uint64_t workshopId, char* outPath, size_t outPathCap);
bool ModSync_FindLocalModFolderAtRoot(uint64_t workshopId, const char* exeDir, bool ugcOnline,
                                      char* outPath, size_t outPathCap);
const char* ModSync_GetLastOfflineWarning();

// Layer 2 action hook query predicates
bool ModSync_IsModIdAllowedInSession(uint64_t modId);
bool ModSync_CheckBuildingTypeAllowed(const char* typeName);
bool ModSync_CheckVehicleTypeAllowed(const void* vehicleTypePtr);
uint64_t ModSync_ParseWorkshopIdFromTypeName(const char* typeName);

// Called when a Co-op session ends or returns to the main menu:
// clears the session mod filter and restores singleplayer mods & plugins.
void ModSync_EndSession();
// Called when a partner disconnects or a join attempt aborts while Host stays in
// SESSION_HOST_LISTENING: keeps Host's live co-op mod filter intact.
void ModSync_OnPartnerDisconnected();

// Executes any pending SOVIET_WORKSHOP_MANAGER filter/restore & deferred plugin overrides.
// Must only be called on the main game thread.
bool ModSync_HasPendingMainThreadWork();
void ModSync_TickMainThread();

// Testable domain helpers (used by runtime and unit test suite)
void ModSync_ExtractHeaderBinModIdsFromBuffer(const void* data, size_t size, uint64_t* outIds, int maxOut, int* ioCount);
int  ModSync_FilterAndSortWorkshopMgrForTest(void* mgrPtr, const uint64_t* allowedIds, int allowedCount, int* ioHiddenTail);
void ModSync_RestoreWorkshopMgrForTest(void* mgrPtr, int* ioHiddenTail);
void ModSync_SetTestSessionFilter(bool active, const uint64_t* allowedIds, int count);
void ModSync_SetDownloadStateForTest(int totalCount, int completedCount, bool active);
void ModSync_ParseWorkshopConfigBufferForTest(const char* text, char* titleOut, size_t titleMax, int* typeOut);
bool ModSync_ReadWorkshopMgrItemForTest(void* mgrPtr, int index, uint64_t* idOut, bool* isWipOut,
                                        bool* isDisabledOut, int* typeOut, char* titleOut, size_t titleMax);
bool ModSync_CheckItemRequiredDlcsAllowed(const uint32_t* reqDlcAppIds, int count, uint32_t commonDlcMask);
bool ModSync_IsUgcStateInstalledAndCurrent(uint32_t ugcItemState);
void ModSync_QueueDownloadConsentForTest(const uint64_t* modIds, const char* const* titles, int count,
                                         int unavailableCount, bool forHost = false);
int  ModSync_CollectLiveWorldWorkshopIdsForTest(unsigned char* exeBase, uint64_t* outIds, int maxOut);
void ModSync_InvokeWorkshopRefreshForTest(void* mgrPtr, void (__fastcall* mockRefresh)(void*, bool, bool, bool));
void ModSync_SetForceOnlineMissingConsentForTest(bool force);
void ModSync_StartMockBatchDownloadForTest(const uint64_t* modIds, const char* const* titles, const bool* dlAccepted,
                                           int count, ULONGLONG startMs);
bool ModSync_TickDownloadProgressMockForTest(ULONGLONG nowMs,
                                             uint32_t (*stateFn)(uint64_t),
                                             bool (*dlInfoFn)(uint64_t, uint64_t*, uint64_t*));
void ModSync_SetRestartRequiredForTest(bool required);
void ModSync_ResetCatalogForTest();
void ModSync_InjectCatalogModForTest(uint64_t id, bool isWip, bool isDisabled, int itemType, const char* title);
int  ModSync_BuildHostActiveModIdsForTest(const uint64_t* saveIds, int saveCount, uint64_t* outIds, int maxOut);

// Masks engine DLC ownership bytes (0x9E0838..0x9E083C, dlc1..dlc5) to the session's common DLC
// bitmask before LoadWorld builds building/vehicle catalogs, and restores original bytes when
// leaving co-op or when both sides own identical DLCs.
bool ModSync_ApplySessionDlcMask(BYTE* exeBase, uint32_t hostMask, uint32_t clientMask, bool sessionActive);
bool ModSync_ApplyLockedCommonDlcMask(BYTE* exeBase, uint32_t localOwnedMask, uint32_t lockedCommonMask,
                                      bool sessionActive = true);
void ModSync_RestoreSessionDlcMask(BYTE* exeBase);
void ModSync_ResetDlcMaskCacheForTest();

// Multi-peer DLC intersection (pre-game lobby) & post-load immutable session DLC lock.
uint32_t ModSync_ComputeLobbyCommonDlcMask(uint32_t hostMask, const uint32_t* readyPeerMasks,
                                           int readyPeerCount, uint32_t requiredSaveDlcMask = 0u);
void     ModSync_SetHostDlcMask(uint32_t hostMask);
uint32_t ModSync_GetHostDlcMask();
void     ModSync_SetPeerDlcMask(int playerSlot, uint32_t peerMask, bool present = true);
uint32_t ModSync_GetPeerDlcMask(int playerSlot, bool* outPresent = nullptr);
void     ModSync_SetRequiredSaveDlcMask(uint32_t requiredSaveMask);
uint32_t ModSync_GetRequiredSaveDlcMask();
uint32_t ModSync_GetActiveCommonDlcMask();
void     ModSync_LockSessionDlcMask(uint32_t commonMask);
void     ModSync_LockSessionDlcMasks(uint32_t hostMask, uint32_t commonMask);
void     ModSync_UnlockSessionDlcMask();
bool     ModSync_IsSessionDlcMaskLocked();
uint32_t ModSync_GetLockedCommonDlcMask();
uint32_t ModSync_GetLockedHostDlcMask();
uint32_t ModSync_InspectLiveWorldRequiredDlcMask(unsigned char* exeBase);
uint32_t    ModSync_EncodeWirePackMode(ModPackMode mode, uint32_t hostDlcMask);
ModPackMode ModSync_DecodeWirePackMode(uint32_t wirePackMode, uint32_t* outHostDlcMask = nullptr,
                                       bool* outHasHostDlcMask = nullptr);

// Returns true iff exeBase is the real host process PE image (SOVIET64.exe == GetModuleHandleW(nullptr)),
// distinguishing live game memory from mock VirtualAlloc/heap buffers (e.g. g_mockExeBuffer in tests).
bool ModSync_IsRealProcessExeImage(const BYTE* exeBase);

// Returns true iff addr lies in a committed executable page without PAGE_GUARD/PAGE_NOACCESS.
bool ModSync_IsExecutableCodeAddress(uintptr_t addr);

// Resolves a relative game/Workshop asset path via C3DPath_GetFullPath (IAT 0x8B13D0) under leaf-SEH
// when the IAT slot holds a valid executable code pointer. Returns false on unmapped IAT slots.
bool ModSync_TryResolveEngineFullPath(BYTE* exeBase, const char* relPath,
                                      char* outFullPath, size_t outFullPathCap);

// Returns true iff the pending/active world load targets an existing saved game
// (<folder>/header.bin exists on disk and TERRAIN_FLAG_DAT_RVA == 0), distinguishing
// saved games from procedural New Games (TERRAIN_FLAG_DAT_RVA != 0) and pre-made
// New Game landscapes (which ship headerE.bin without header.bin).
bool ModSync_IsLoadingExistingSavedGame(BYTE* exeBase);

// Clears stale New-Game Early Start year mode (WORLD + 0xD98, modes 3..6 = 1930/1940/1950/1920
// or custom > 1000) to the engine's fresh-launch default (1) before loading an existing save
// (ModSync_IsLoadingExistingSavedGame(exeBase) == true), preventing DailyPriceUpdate (0x31A275)
// from re-multiplying saved rubPrices/usdPrices/money by 0.40/0.60/0.85/0.35 on reload while
// preserving 1920-1950 start years on procedural and pre-made New Game maps.
bool ModSync_SanitizeEarlyStartYearOnSaveLoad(BYTE* exeBase);

// Validates a canonical ASCII plugin/folder identifier (1..47 chars, no path traversal,
// no leading/trailing dots, no Windows reserved device stems CON/PRN/AUX/NUL/COM1..9/LPT1..9).
bool ModSync_IsSafePluginId(const char* id);

// Verifies that an installed/downloaded Steam Workshop item folder contains <pluginId>.dll
// matching expectedSha256 bit-for-bit before accepting or staging it.
bool ModSync_VerifyWorkshopPluginDllSha256(const char* workshopFolder, const char* pluginId,
                                           const uint8_t expectedSha256[32],
                                           char* outDllPath = nullptr, size_t outDllPathCap = 0,
                                           char* errOut = nullptr, size_t errSize = 0);

// Whitelist for deterministic workshop_wip/<folderName> entries generated by synced DLL plugins
// (e.g. buildings.dll or Frontline .frontline-owned 9100000001 / 9100000002) without opening a
// general unsubscribed WIP loophole.
bool ModSync_RegisterAllowedGeneratedWipFolder(const char* folderName);
void ModSync_ClearAllowedGeneratedWipFolders(void);
bool ModSync_IsGeneratedWipFolderAllowed(const char* folderOrTypeName);

// Discovers and verifies marker-owned generated media_soviet\workshop_wip\<id> folders
// (e.g. .frontline-owned / .<pluginId>-owned + workshopconfig.ini) for active session DLL plugins.
int  ModSync_CollectPluginOwnedWipModsAtRoot(const char* gameRootDir,
                                             const char* activePluginsCsv,
                                             WireModEntry* outMods,
                                             int maxOut,
                                             bool registerAllowedWip = false);
bool ModSync_VerifyClientRequiredPluginWipModsAtRoot(const char* clientGameRootDir,
                                                     const char* activePluginsCsv,
                                                     const WireModEntry* requiredMods,
                                                     size_t requiredCount,
                                                     char* errOut,
                                                     size_t errSize,
                                                     bool registerAllowedWip = true);

// Third-party DLL status & one-click black-box quarantine (disables active plugins that do NOT
// register with TSM_SERVICE_COOP_SYNC for the remainder of the session, rolling back hooks & raw patches).
typedef void (*ModSync_CoopRegisteredCsvProviderFn)(char* outCsv, size_t maxLen);
void ModSync_SetCoopRegisteredCsvProviderForTest(ModSync_CoopRegisteredCsvProviderFn fn);
int  ModSync_GetActiveThirdPartyPluginCount(int* outNonSdkCount, uint32_t* outCombinedRiskFlags);
int  ModSync_QuarantineNonSdkSessionPlugins(void);

// Pure-function / buffer & directory test seams for RPMPMOD4 fuzzing and verification
bool ModSync_SerializeRpmpMod4PluginsForTest(uint32_t packMode,
                                             const WireModEntry* mods, uint32_t modCount,
                                             const ModSyncPluginManifestItem* plugins, uint32_t pluginCount,
                                             std::vector<uint8_t>& outFrame,
                                             char* errOut = nullptr, size_t errSize = 0);
bool ModSync_ParseAndValidateRpmpMod4PluginsForTest(const void* frameData, size_t frameLen,
                                                    WireModManifestHeader* outHdr,
                                                    std::vector<WireModEntry>* outMods,
                                                    std::vector<ModSyncPluginManifestItem>& outPlugins,
                                                    char* errOut = nullptr, size_t errSize = 0);
ModSyncClientResult ModSync_VerifyClientPluginManifestForTest(const ModSyncPluginManifestItem* plugins,
                                                              size_t pluginCount,
                                                              const char* clientBaseDir,
                                                              char* errOut, size_t errSize,
                                                              bool applySessionOverride = true);
void ModSync_GetActiveSessionPluginsCsvForTest(char* outCsv, size_t outCap);

