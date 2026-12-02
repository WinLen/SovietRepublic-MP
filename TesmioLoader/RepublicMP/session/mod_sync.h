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
#include "../transport/network.h"
#include <stdint.h>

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
void ModSync_RestoreSessionDlcMask(BYTE* exeBase);
void ModSync_ResetDlcMaskCacheForTest();

// Clears stale New-Game Early Start year mode (WORLD + 0xD98, modes 3..6 = 1930/1940/1950/1920
// or custom > 1000) to the engine's fresh-launch default (1) before loading a save
// (TERRAIN_FLAG_DAT_RVA == 0), preventing DailyPriceUpdate (0x31A275) from re-multiplying
// saved rubPrices/usdPrices/money by 0.40/0.60/0.85/0.35 on reload.
bool ModSync_SanitizeEarlyStartYearOnSaveLoad(BYTE* exeBase);

