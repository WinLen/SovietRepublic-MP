// SPDX-License-Identifier: GPL-3.0-only
// See mod_sync.h.
#include "mod_sync.h"
#include "save_sync.h"
#include "two_states.h"
#include "../determinism/determinism.h"
#include "../lockstep/purchase.h"
#include "../save/save_zip.h"
#include "../transport/steam_p2p.h"
#include "../ui/sync_block.h"
#include "../ui/ui_log.h"
#include "../ui/lang.h"
#include "../core/diag_log.h"
#include "../core/plugin_conflict.h"
#include "../core/engine_rva.h"
#include "../core/safe_mem.h"
#include "../../src/tesmio_crypto.h"
#include "../../src/tesmio_coop_api.h"
#include "coop_plugin_sync.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <vector>
#include <string>
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <system_error>
#include <shellapi.h>
#include <tlhelp32.h>

#pragma comment(lib, "Shell32.lib")

static const BYTE kRefreshPrologue[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, // mov [rsp+10h], rbx
    0x48, 0x89, 0x74, 0x24, 0x18, // mov [rsp+18h], rsi
    0x48, 0x89, 0x7C, 0x24, 0x20, // mov [rsp+20h], rdi
    0x55                          // push rbp
};

typedef void (__fastcall* Fn_WorkshopRefresh)(void* thisPtr, bool a2, bool skipWip, bool a4);
static Fn_WorkshopRefresh o_workshopRefresh = nullptr;

// SteamUGC dynamic bindings (steam_api64.dll)
typedef int32_t HSteamUser;
typedef bool (*Fn_SteamAPI_IsSteamRunning)();
typedef HSteamUser (*Fn_SteamAPI_GetHSteamUser)();
typedef void* (*Fn_SteamInternal_FindOrCreateUserInterface)(HSteamUser hSteamUser, const char* pszVersion);
typedef uint32_t (*Fn_ISteamUGC_GetNumSubscribedItems)(void* self);
typedef uint32_t (*Fn_ISteamUGC_GetSubscribedItems)(void* self, uint64_t* pvecPublishedFileID, uint32_t cMaxEntries);
typedef uint32_t (*Fn_ISteamUGC_GetItemState)(void* self, uint64_t nPublishedFileID);
typedef bool (*Fn_ISteamUGC_GetItemInstallInfo)(void* self, uint64_t nPublishedFileID, uint64_t* punSizeOnDisk,
                                                char* pchFolder, uint32_t cchFolderSize, uint32_t* punTimeStamp);
typedef bool (*Fn_ISteamUGC_GetItemDownloadInfo)(void* self, uint64_t nPublishedFileID,
                                                 uint64_t* punBytesDownloaded, uint64_t* punBytesTotal);
typedef uint64_t (*Fn_ISteamUGC_SubscribeItem)(void* self, uint64_t nPublishedFileID);
typedef bool (*Fn_ISteamUGC_DownloadItem)(void* self, uint64_t nPublishedFileID, bool bHighPriority);

enum EItemStateBits {
    k_EItemStateNone        = 0,
    k_EItemStateSubscribed  = 1,
    k_EItemStateLegacyItem  = 2,
    k_EItemStateInstalled   = 4,
    k_EItemStateNeedsUpdate = 8,
    k_EItemStateDownloading = 16,
    k_EItemStateDownloadPending = 32,
};

static HMODULE s_hSteamUgcDll = nullptr;
static void* s_pSteamUGC = nullptr;
static std::atomic<bool> g_steamApiShutDown{ false };
static Fn_SteamAPI_GetHSteamUser pUGC_GetHSteamUser = nullptr;
static Fn_ISteamUGC_GetNumSubscribedItems pUGC_GetNumSubscribedItems = nullptr;
static Fn_ISteamUGC_GetSubscribedItems    pUGC_GetSubscribedItems    = nullptr;
static Fn_ISteamUGC_GetItemState          pUGC_GetItemState          = nullptr;
static Fn_ISteamUGC_GetItemInstallInfo    pUGC_GetItemInstallInfo    = nullptr;
static Fn_ISteamUGC_GetItemDownloadInfo   pUGC_GetItemDownloadInfo   = nullptr;
static Fn_ISteamUGC_SubscribeItem         pUGC_SubscribeItem         = nullptr;
static Fn_ISteamUGC_DownloadItem          pUGC_DownloadItem          = nullptr;

// TesmioLoader plugin manager services (v2 preferred, v1 fallback)
static const TsmPluginManagerApi*   g_pluginMgr   = nullptr;
static const TsmPluginManagerApiV2* g_pluginMgrV2 = nullptr;

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

static INIT_ONCE g_modLockOnce = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_modLock;

struct LocalModEntry {
    uint64_t id;
    bool     isWip;
    bool     isDisabled;
    bool     fromEngineMgr;
    int      itemType;
    char     title[128];
    char     folderPath[260];
};

struct InternalPluginEntry {
    char     id[48];
    char     file[64];
    char     iniPath[260];
    uint8_t  dllSha256[32];
    uint32_t apiVersion;
    uint32_t riskFlags;
    bool     hasValidSig;
    bool     localEnabled;
    bool     effectiveEnabled;
};

static constexpr int kMaxAllowedGenWipFolders = 32;
struct AllowedGenWipSnapshotPod {
    int  count;
    char names[kMaxAllowedGenWipFolders][64];
};

struct PendingWorkshopPluginVerifyEntry {
    uint64_t workshopFileId;
    char     pluginId[48];
    uint8_t  expectedSha256[32];
};

static ModPackMode g_packMode = MOD_PACK_HOST_ONLY;
static ModPackMode g_sessionPackMode = MOD_PACK_HOST_ONLY;
static bool        g_hasSessionPackMode = false;
static bool        g_engineMgrSeen = false;
static std::vector<LocalModEntry> g_mods;
static std::vector<uint64_t> g_lastSaveUsedIds;
static std::vector<InternalPluginEntry> g_plugins;
static AllowedGenWipSnapshotPod g_allowedGeneratedWipSnap = {};
static AllowedGenWipSnapshotPod g_manualAllowedGeneratedWipSnap = {};
static AllowedGenWipSnapshotPod g_autoPluginGeneratedWipSnap = {};
static std::vector<PendingWorkshopPluginVerifyEntry> g_pendingWorkshopPluginChecks;
static ModSync_CoopRegisteredCsvProviderFn g_testCoopRegisteredCsvProvider = nullptr;

// Active Co-op session filter state
enum PendingWorkshopMgrAction {
    MGR_ACTION_NONE    = 0,
    MGR_ACTION_APPLY   = 1,
    MGR_ACTION_RESTORE = 2,
};

static volatile bool g_sessionFilterActive = false;
static PendingWorkshopMgrAction g_pendingMgrAction = MGR_ACTION_NONE;
static int g_hiddenTailCount = 0;
static std::vector<uint64_t> g_sessionAllowedIds;
static char g_lastOfflineWarning[256] = {};

// Deferred main-thread plugin override state (never patch .text from network thread)
static bool        g_pendingPluginOverride = false;
static bool        g_pendingPluginClear = false;
static bool        g_sessionPluginsOverridden = false;
static bool        g_directMainThreadOverrideActive = false;
static std::string g_pendingPluginIniDir;
static std::string g_pendingPluginEnabledCsv;
static std::string g_activeSessionIniDir;
static std::string g_activeSessionPluginsCsv;
static std::string g_pendingClearSessionIniDir;
static std::atomic<bool> g_hasPendingMainThreadWork{false};
static std::atomic<bool> g_pendingJointBboxSanitizePostLoad{false};

static void UpdatePendingMainThreadWorkLocked()
{
    const bool any = (g_pendingMgrAction != MGR_ACTION_NONE) ||
                     g_pendingPluginOverride || g_pendingPluginClear;
    g_hasPendingMainThreadWork.store(any, std::memory_order_release);
}

// SOVIET64.exe v1.2.0.9 header.bin / headerE.bin section count offsets (0x4511B2..0x451BAC)
static constexpr size_t   kHeaderBinVehCountOffset    = 0x1DCu;
static constexpr size_t   kHeaderBinBldCountOffset    = 0x1E0u;
static constexpr size_t   kHeaderBinScriptCountOffset = 0x204u;
// SOVIET64.exe v1.2.0.9 WORLD running scripts vector (+0x13C70 -> script* +0xD8 -> item* +0x40F0)
static constexpr unsigned kWorldRunningScriptsOffset    = 0x13C70u;
static constexpr unsigned kRunningScriptWorkshopItemOff = 0xD8u;

// SOVIET64.exe v1.2.0.9 (0x27AFB0 CheckOwnedDLCs): 5 owned-DLC bytes (dlc1..dlc5)
// read by LoadBuildingTypes (0x790C), LoadVehicleTypes (0x41446F), and SpaceProgram (0x2AAFCD/0x305030).
static constexpr unsigned kEngineDlcOwnedFlagsRva    = 0x9E0838u;
static constexpr unsigned kEngineDlcCount            = 5u;
// SOVIET64.exe v1.2.0.9 (0x279F39 / 0x2A9FEC / 0x31A282): New-Game Starting Year Mode
// (0=1960, 1=1970 default, 2=1980, 3=1930, 4=1940, 5=1950, 6=1920, >1000=custom).
// Never saved/loaded and never cleared for modes 3..6, causing DailyPriceUpdate (0x31A275)
// to re-multiply rubPrices/usdPrices/money by 0.40/0.60/0.85/0.35 on every Month-1 save reload!
static constexpr unsigned kWorldStartYearModeOffset  = 0xD98u;
static constexpr int32_t  kDefaultStartYearMode      = 1;

static bool     g_origDlcOwnedCaptured     = false;
static BYTE     g_origDlcOwned[kEngineDlcCount] = {};
static bool     g_sessionDlcMaskApplied    = false;
static uint32_t g_lastAppliedDlcCommonMask = 0xFFFFFFFFu;

// Multi-peer DLC tracking & post-load locked session DLC mask
static uint32_t g_hostDlcMask = 0u;
static uint32_t g_peerDlcMask[REPUBLICMP_MAX_ONE_STATE_PEERS] = {};
static bool     g_peerDlcPresent[REPUBLICMP_MAX_ONE_STATE_PEERS] = {};
static uint32_t g_requiredSaveDlcMask = 0u;
static uint32_t g_activeCommonDlcMask = 0xFFFFFFFFu;
static std::atomic<bool>     g_sessionDlcMaskLocked{ false };
static std::atomic<uint32_t> g_lockedCommonDlcMaskAtomic{ 0xFFFFFFFFu };
static std::atomic<uint32_t> g_lockedHostDlcMaskAtomic{ 0u };

// Immutable main-thread Host RPMPMOD4 manifest snapshot for zero-pause worker preflights
static SessionModManifestSnapshot g_hostManifestSnapshot;
static std::vector<uint64_t>      g_snapshotBaseSaveAndLiveIds;

static void LockMods()
{
    TsmEnsureCriticalSection(&g_modLockOnce, &g_modLock);
    EnterCriticalSection(&g_modLock);
}

static void UnlockMods()
{
    LeaveCriticalSection(&g_modLock);
}

static const TsmHost* g_host = nullptr;

void ModSync_Bind(const TsmHost* host)
{
    g_host = host;
    g_pluginMgr = nullptr;
    g_pluginMgrV2 = nullptr;
    TsmBind(host);
}

static void EnsurePluginManagerServices()
{
    if (!g_host || !g_host->consume) return;
    if (!g_pluginMgrV2) {
        g_pluginMgrV2 = static_cast<const TsmPluginManagerApiV2*>(
            g_host->consume(TSM_SERVICE_PLUGINS_V2, TSM_PLUGINS_V2_VERSION));
    }
    if (!g_pluginMgr) {
        g_pluginMgr = static_cast<const TsmPluginManagerApi*>(
            g_host->consume(TSM_SERVICE_PLUGINS, TSM_PLUGINS_VERSION));
    }
}

static bool CopyTrimmedDir(const char* srcDir, char* outDir, size_t outSize)
{
    if (!srcDir || !srcDir[0] || !outDir || outSize == 0) return false;
    size_t len = strlen(srcDir);
    while (len > 0 && (srcDir[len - 1] == '\\' || srcDir[len - 1] == '/')) {
        if (len == 3 && srcDir[1] == ':') break;
        --len;
    }
    if (len == 0 || len >= outSize) return false;
    memcpy(outDir, srcDir, len);
    outDir[len] = '\0';
    return true;
}

static bool TryModuleExeDir(HMODULE mod, char* outDir, size_t outSize)
{
    char exePath[MAX_PATH] = {};
    DWORD len = GetModuleFileNameA(mod, exePath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;
    char* s1 = strrchr(exePath, '\\');
    char* s2 = strrchr(exePath, '/');
    char* lastSlash = (!s1) ? s2 : (!s2 ? s1 : (s1 > s2 ? s1 : s2));
    if (!lastSlash) return false;
    *lastSlash = '\0';
    size_t dirLen = strlen(exePath);
    if (dirLen == 0 || dirLen >= outSize) return false;
    memcpy(outDir, exePath, dirLen + 1);
    return true;
}

static bool GetExeRootDir(char* outDir, size_t outSize)
{
    if (!outDir || outSize == 0) return false;
    outDir[0] = '\0';
    if (g_exe && TryModuleExeDir(g_exe, outDir, outSize)) return true;
    if (CopyTrimmedDir(g_baseDir, outDir, outSize)) return true;
    return TryModuleExeDir(nullptr, outDir, outSize);
}

static bool ResolvePluginBaseDir(const char* baseDirOverride, char* outDir, size_t outSize)
{
    if (!outDir || outSize == 0) return false;
    outDir[0] = '\0';
    if (CopyTrimmedDir(baseDirOverride, outDir, outSize)) return true;
    if (g_host && CopyTrimmedDir(g_host->baseDir, outDir, outSize)) return true;
    if (CopyTrimmedDir(g_baseDir, outDir, outSize)) return true;
    return GetExeRootDir(outDir, outSize);
}

static bool ResolvePluginDllDir(const char* baseDirOverride, char* outPluginDir, size_t outSize)
{
    if (!outPluginDir || outSize == 0) return false;
    outPluginDir[0] = '\0';
    if (!baseDirOverride || !baseDirOverride[0]) {
        if (g_host && CopyTrimmedDir(g_host->pluginDir, outPluginDir, outSize)) {
            return true;
        }
    }
    char baseDir[MAX_PATH] = {};
    if (!ResolvePluginBaseDir(baseDirOverride, baseDir, sizeof(baseDir))) return false;
    const int n = _snprintf_s(outPluginDir, outSize, _TRUNCATE, "%s\\plugins", baseDir);
    return n > 0 && outPluginDir[0] != '\0';
}

static bool IsRegularFile(const std::filesystem::path& p)
{
    const DWORD attr = GetFileAttributesA(p.string().c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

static bool ResolveEffectiveGameRootDir(const char* baseDirOverride, char* outDir, size_t outSize)
{
    if (!outDir || outSize == 0) return false;
    outDir[0] = '\0';
    if (CopyTrimmedDir(baseDirOverride, outDir, outSize)) return true;
    return GetExeRootDir(outDir, outSize);
}

static void AppendUniquePluginDir(std::vector<std::filesystem::path>& ioDirs,
                                  const std::filesystem::path& candidate)
{
    const std::string normStr = candidate.lexically_normal().string();
    if (normStr.empty()) return;
    for (const auto& existing : ioDirs) {
        if (_stricmp(existing.string().c_str(), normStr.c_str()) == 0) return;
    }
    ioDirs.emplace_back(normStr);
}

static void CollectCandidatePluginDirs(const char* baseDirOverride,
                                       std::vector<std::filesystem::path>& outDirs)
{
    outDirs.clear();
    char primaryPluginDir[MAX_PATH] = {};
    if (ResolvePluginDllDir(baseDirOverride, primaryPluginDir, sizeof(primaryPluginDir)) &&
        primaryPluginDir[0]) {
        AppendUniquePluginDir(outDirs, std::filesystem::path(primaryPluginDir));
    }
    char gameRoot[MAX_PATH] = {};
    if (ResolveEffectiveGameRootDir(baseDirOverride, gameRoot, sizeof(gameRoot)) && gameRoot[0]) {
        const std::filesystem::path rootPath(gameRoot);
        AppendUniquePluginDir(outDirs, rootPath / "plugins");
        AppendUniquePluginDir(outDirs, rootPath / "FrontlineLoader" / "plugins");
        AppendUniquePluginDir(outDirs, rootPath / "rml" / "plugins");
    }
}

static bool FindPluginFileAcrossRoots(const char* baseDirOverride,
                                      const char* fileName,
                                      std::filesystem::path* outFoundPath)
{
    if (!fileName || !fileName[0]) return false;
    std::vector<std::filesystem::path> dirs;
    CollectCandidatePluginDirs(baseDirOverride, dirs);
    for (const auto& dir : dirs) {
        const std::filesystem::path cand = dir / fileName;
        if (IsRegularFile(cand)) {
            if (outFoundPath) *outFoundPath = cand;
            return true;
        }
    }
    return false;
}

static void ClearSteamUgcPointersLocked()
{
    s_hSteamUgcDll = nullptr;
    s_pSteamUGC = nullptr;
    pUGC_GetHSteamUser = nullptr;
    pUGC_GetNumSubscribedItems = nullptr;
    pUGC_GetSubscribedItems    = nullptr;
    pUGC_GetItemState          = nullptr;
    pUGC_GetItemInstallInfo    = nullptr;
    pUGC_GetItemDownloadInfo   = nullptr;
    pUGC_SubscribeItem         = nullptr;
    pUGC_DownloadItem          = nullptr;
}

static bool VerifySteamUgcActiveLocked()
{
    if (g_steamApiShutDown.load(std::memory_order_acquire) ||
        GetModuleHandleW(L"steamclient64.dll") == nullptr) {
        ClearSteamUgcPointersLocked();
        return false;
    }
    HMODULE hSteam = GetModuleHandleA("steam_api64.dll");
    if (!hSteam || s_hSteamUgcDll == nullptr || hSteam != s_hSteamUgcDll ||
        !pUGC_GetHSteamUser || pUGC_GetHSteamUser() == 0 ||
        !s_pSteamUGC || !SteamP2P_IsInterfaceVtableMapped(s_pSteamUGC) ||
        !pUGC_GetItemState || !pUGC_GetItemInstallInfo) {
        ClearSteamUgcPointersLocked();
        return false;
    }
    return true;
}

static bool InitSteamUGC()
{
    if (g_steamApiShutDown.load(std::memory_order_acquire)) {
        return false;
    }
    LockMods();
    if (g_steamApiShutDown.load(std::memory_order_acquire) ||
        GetModuleHandleW(L"steamclient64.dll") == nullptr) {
        ClearSteamUgcPointersLocked();
        UnlockMods();
        return false;
    }
    HMODULE hSteam = GetModuleHandleA("steam_api64.dll");
    if (!hSteam) {
        ClearSteamUgcPointersLocked();
        UnlockMods();
        return false;
    }
    if (s_hSteamUgcDll && s_hSteamUgcDll != hSteam) {
        ClearSteamUgcPointersLocked();
    }

    Fn_SteamAPI_IsSteamRunning fnIsRunning =
        (Fn_SteamAPI_IsSteamRunning)GetProcAddress(hSteam, "SteamAPI_IsSteamRunning");
    if (!fnIsRunning || !fnIsRunning()) {
        ClearSteamUgcPointersLocked();
        UnlockMods();
        return false;
    }

    Fn_SteamAPI_GetHSteamUser fnGetUser =
        (Fn_SteamAPI_GetHSteamUser)GetProcAddress(hSteam, "SteamAPI_GetHSteamUser");
    if (!fnGetUser) {
        ClearSteamUgcPointersLocked();
        UnlockMods();
        return false;
    }
    HSteamUser hUser = fnGetUser();
    if (!hUser) {
        ClearSteamUgcPointersLocked();
        UnlockMods();
        return false; // SteamAPI_Init() has not run yet
    }

    if (s_hSteamUgcDll == hSteam && s_pSteamUGC && SteamP2P_IsInterfaceVtableMapped(s_pSteamUGC) &&
        pUGC_GetItemState && pUGC_GetItemInstallInfo) {
        pUGC_GetHSteamUser = fnGetUser;
        UnlockMods();
        return true;
    }

    Fn_SteamInternal_FindOrCreateUserInterface fnFindIface =
        (Fn_SteamInternal_FindOrCreateUserInterface)GetProcAddress(hSteam, "SteamInternal_FindOrCreateUserInterface");

    pUGC_GetHSteamUser         = fnGetUser;
    pUGC_GetNumSubscribedItems = (Fn_ISteamUGC_GetNumSubscribedItems)GetProcAddress(hSteam, "SteamAPI_ISteamUGC_GetNumSubscribedItems");
    pUGC_GetSubscribedItems    = (Fn_ISteamUGC_GetSubscribedItems)GetProcAddress(hSteam, "SteamAPI_ISteamUGC_GetSubscribedItems");
    pUGC_GetItemState          = (Fn_ISteamUGC_GetItemState)GetProcAddress(hSteam, "SteamAPI_ISteamUGC_GetItemState");
    pUGC_GetItemInstallInfo    = (Fn_ISteamUGC_GetItemInstallInfo)GetProcAddress(hSteam, "SteamAPI_ISteamUGC_GetItemInstallInfo");
    pUGC_GetItemDownloadInfo   = (Fn_ISteamUGC_GetItemDownloadInfo)GetProcAddress(hSteam, "SteamAPI_ISteamUGC_GetItemDownloadInfo");
    pUGC_SubscribeItem         = (Fn_ISteamUGC_SubscribeItem)GetProcAddress(hSteam, "SteamAPI_ISteamUGC_SubscribeItem");
    pUGC_DownloadItem          = (Fn_ISteamUGC_DownloadItem)GetProcAddress(hSteam, "SteamAPI_ISteamUGC_DownloadItem");

    if (!fnFindIface || !pUGC_GetItemState || !pUGC_GetItemInstallInfo) {
        ClearSteamUgcPointersLocked();
        UnlockMods();
        return false;
    }

    // SOVIET64.exe + steam_api64.dll flat thunks are compiled against STEAMUGC_INTERFACE_VERSION012
    s_pSteamUGC = fnFindIface(hUser, "STEAMUGC_INTERFACE_VERSION012");
    if (!s_pSteamUGC || !SteamP2P_IsInterfaceVtableMapped(s_pSteamUGC)) {
        ClearSteamUgcPointersLocked();
        UnlockMods();
        return false;
    }
    s_hSteamUgcDll = hSteam;
    DiagLog_Printf("MOD_SYNC", "Bound ISteamUGC interface (STEAMUGC_INTERFACE_VERSION012, hUser=%d) at %p",
                   (int)hUser, s_pSteamUGC);
    UnlockMods();
    return true;
}

void ModSync_OnSteamApiShutdown(void)
{
    g_steamApiShutDown.store(true, std::memory_order_release);
    LockMods();
    ClearSteamUgcPointersLocked();
    UnlockMods();
}

bool ModSync_IsSteamApiShutDownForTest(void)
{
    return g_steamApiShutDown.load(std::memory_order_acquire);
}

void ModSync_ResetSteamApiShutdownForTest(void)
{
    g_steamApiShutDown.store(false, std::memory_order_release);
}

bool ModSync_IsSteamUgcOnline()
{
    return InitSteamUGC() && SteamP2P_IsLoggedOn();
}

const char* ModSync_GetLastOfflineWarning()
{
    static thread_local char tls_warn[256] = {};
    LockMods();
    strncpy_s(tls_warn, sizeof(tls_warn), g_lastOfflineWarning, _TRUNCATE);
    UnlockMods();
    return tls_warn;
}

static void SetOfflineWarningLocked(const char* msg)
{
    if (msg && msg[0]) {
        strncpy_s(g_lastOfflineWarning, sizeof(g_lastOfflineWarning), msg, _TRUNCATE);
    } else {
        g_lastOfflineWarning[0] = '\0';
    }
}

static bool ApplyEngineDlcCommonMaskImpl(BYTE* exeBase,
                                         const char* labelA, uint32_t maskA,
                                         const char* labelB, uint32_t maskB,
                                         uint32_t commonMask, bool shouldMask)
{
    if (!exeBase) return false;

    LockMods();
    if (!shouldMask) {
        if (g_sessionDlcMaskApplied && g_origDlcOwnedCaptured) {
            if (SafeMemcpyPod(exeBase + kEngineDlcOwnedFlagsRva, g_origDlcOwned, sizeof(g_origDlcOwned))) {
                Logf("republicmp  DLC_SYNC: restored engine owned-DLC flags [%u,%u,%u,%u,%u]",
                     g_origDlcOwned[0], g_origDlcOwned[1], g_origDlcOwned[2],
                     g_origDlcOwned[3], g_origDlcOwned[4]);
            }
            g_sessionDlcMaskApplied = false;
            g_lastAppliedDlcCommonMask = 0xFFFFFFFFu;
        }
        UnlockMods();
        return false;
    }

    if (!g_origDlcOwnedCaptured) {
        if (!SafeMemcpyPod(g_origDlcOwned, exeBase + kEngineDlcOwnedFlagsRva, sizeof(g_origDlcOwned))) {
            UnlockMods();
            return false;
        }
        g_origDlcOwnedCaptured = true;
    }

    BYTE masked[kEngineDlcCount] = {};
    for (unsigned i = 0; i < kEngineDlcCount; ++i) {
        masked[i] = (g_origDlcOwned[i] != 0 && ((commonMask >> i) & 1u) != 0) ? 1u : 0u;
    }
    const bool wrote = SafeMemcpyPod(exeBase + kEngineDlcOwnedFlagsRva, masked, sizeof(masked));
    if (wrote) {
        if (!g_sessionDlcMaskApplied || g_lastAppliedDlcCommonMask != commonMask) {
            Logf("republicmp  DLC_SYNC: masked engine owned-DLC flags for co-op (%s=0x%04X %s=0x%04X common=0x%04X -> [%u,%u,%u,%u,%u])",
                 labelA, maskA, labelB, maskB, commonMask,
                 masked[0], masked[1], masked[2], masked[3], masked[4]);
            DiagLog_Printf("DLC", "Engine DLC ownership masked to common=0x%04X (%s=0x%04X %s=0x%04X orig=[%u,%u,%u,%u,%u] -> active=[%u,%u,%u,%u,%u])",
                           commonMask, labelA, maskA, labelB, maskB,
                           g_origDlcOwned[0], g_origDlcOwned[1], g_origDlcOwned[2], g_origDlcOwned[3], g_origDlcOwned[4],
                           masked[0], masked[1], masked[2], masked[3], masked[4]);
        }
        g_sessionDlcMaskApplied = true;
        g_lastAppliedDlcCommonMask = commonMask;
    }
    UnlockMods();
    return wrote;
}

bool ModSync_ApplySessionDlcMask(BYTE* exeBase, uint32_t hostMask, uint32_t clientMask, bool sessionActive)
{
    const bool shouldMask = sessionActive && (hostMask != clientMask);
    return ApplyEngineDlcCommonMaskImpl(
        exeBase, "host", hostMask, "client", clientMask, hostMask & clientMask, shouldMask);
}

void ModSync_RestoreSessionDlcMask(BYTE* exeBase)
{
    (void)ApplyEngineDlcCommonMaskImpl(exeBase, "host", 0u, "client", 0u, 0u, false);
}

bool ModSync_ApplyLockedCommonDlcMask(BYTE* exeBase, uint32_t localOwnedMask, uint32_t lockedCommonMask,
                                      bool sessionActive)
{
    if (!sessionActive) {
        ModSync_RestoreSessionDlcMask(exeBase);
        return false;
    }
    const uint32_t effectiveCommon = localOwnedMask & lockedCommonMask;
    const bool shouldMask = ((localOwnedMask | lockedCommonMask) != lockedCommonMask);
    return ApplyEngineDlcCommonMaskImpl(
        exeBase, "local", localOwnedMask, "locked", lockedCommonMask, effectiveCommon, shouldMask);
}

uint32_t ModSync_ComputeLobbyCommonDlcMask(uint32_t hostMask, const uint32_t* readyPeerMasks,
                                           int readyPeerCount, uint32_t requiredSaveDlcMask)
{
    uint32_t common = hostMask;
    if (readyPeerMasks && readyPeerCount > 0) {
        for (int i = 0; i < readyPeerCount; ++i) {
            common &= readyPeerMasks[i];
        }
    }
    common |= (hostMask & requiredSaveDlcMask);
    return common;
}

static void RecomputeLobbyCommonDlcMaskLocked()
{
    if (g_sessionDlcMaskLocked.load(std::memory_order_acquire)) return;
    uint32_t peerMasks[REPUBLICMP_MAX_ONE_STATE_PEERS] = {};
    int peerCount = 0;
    for (int i = 0; i < REPUBLICMP_MAX_ONE_STATE_PEERS; ++i) {
        if (g_peerDlcPresent[i]) {
            peerMasks[peerCount++] = g_peerDlcMask[i];
        }
    }
    g_activeCommonDlcMask = ModSync_ComputeLobbyCommonDlcMask(
        g_hostDlcMask, peerMasks, peerCount, g_requiredSaveDlcMask);
}

static void ResetSessionDlcAndSnapshotLocked()
{
    g_hostDlcMask = 0u;
    memset(g_peerDlcMask, 0, sizeof(g_peerDlcMask));
    memset(g_peerDlcPresent, 0, sizeof(g_peerDlcPresent));
    g_requiredSaveDlcMask = 0u;
    g_activeCommonDlcMask = 0xFFFFFFFFu;
    g_sessionDlcMaskLocked.store(false, std::memory_order_release);
    g_lockedCommonDlcMaskAtomic.store(0xFFFFFFFFu, std::memory_order_release);
    g_lockedHostDlcMaskAtomic.store(0u, std::memory_order_release);
    g_hostManifestSnapshot = SessionModManifestSnapshot{};
    g_snapshotBaseSaveAndLiveIds.clear();
}

void ModSync_SetHostDlcMask(uint32_t hostMask)
{
    LockMods();
    g_hostDlcMask = hostMask;
    RecomputeLobbyCommonDlcMaskLocked();
    UnlockMods();
}

uint32_t ModSync_GetHostDlcMask()
{
    LockMods();
    const uint32_t m = g_hostDlcMask;
    UnlockMods();
    return m;
}

void ModSync_SetPeerDlcMask(int playerSlot, uint32_t peerMask, bool present)
{
    if (playerSlot < 2 || playerSlot > REPUBLICMP_MAX_ONE_STATE_PLAYERS) return;
    LockMods();
    const int idx = playerSlot - 2;
    g_peerDlcPresent[idx] = present;
    g_peerDlcMask[idx] = present ? peerMask : 0u;
    RecomputeLobbyCommonDlcMaskLocked();
    UnlockMods();
}

uint32_t ModSync_GetPeerDlcMask(int playerSlot, bool* outPresent)
{
    if (outPresent) *outPresent = false;
    if (playerSlot < 2 || playerSlot > REPUBLICMP_MAX_ONE_STATE_PLAYERS) return 0u;
    LockMods();
    const int idx = playerSlot - 2;
    const bool present = g_peerDlcPresent[idx];
    const uint32_t m = present ? g_peerDlcMask[idx] : 0u;
    UnlockMods();
    if (outPresent) *outPresent = present;
    return m;
}

void ModSync_SetRequiredSaveDlcMask(uint32_t requiredSaveMask)
{
    LockMods();
    g_requiredSaveDlcMask = requiredSaveMask;
    RecomputeLobbyCommonDlcMaskLocked();
    UnlockMods();
}

uint32_t ModSync_GetRequiredSaveDlcMask()
{
    LockMods();
    const uint32_t m = g_requiredSaveDlcMask;
    UnlockMods();
    return m;
}

uint32_t ModSync_GetActiveCommonDlcMask()
{
    if (g_sessionDlcMaskLocked.load(std::memory_order_acquire)) {
        return g_lockedCommonDlcMaskAtomic.load(std::memory_order_acquire);
    }
    LockMods();
    const uint32_t m = g_activeCommonDlcMask;
    UnlockMods();
    return m;
}

void ModSync_UnlockSessionDlcMask()
{
    LockMods();
    g_sessionDlcMaskLocked.store(false, std::memory_order_release);
    g_lockedHostDlcMaskAtomic.store(0u, std::memory_order_release);
    RecomputeLobbyCommonDlcMaskLocked();
    UnlockMods();
}

bool ModSync_IsSessionDlcMaskLocked()
{
    return g_sessionDlcMaskLocked.load(std::memory_order_acquire);
}

uint32_t ModSync_GetLockedCommonDlcMask()
{
    return g_lockedCommonDlcMaskAtomic.load(std::memory_order_acquire);
}

uint32_t ModSync_GetLockedHostDlcMask()
{
    return g_lockedHostDlcMaskAtomic.load(std::memory_order_acquire);
}

void ModSync_ResetDlcMaskCacheForTest()
{
    LockMods();
    g_origDlcOwnedCaptured = false;
    memset(g_origDlcOwned, 0, sizeof(g_origDlcOwned));
    g_sessionDlcMaskApplied = false;
    g_lastAppliedDlcCommonMask = 0xFFFFFFFFu;
    ResetSessionDlcAndSnapshotLocked();
    UnlockMods();
}

static void SyncEngineDlcMaskFromSession()
{
    if (!g_exeBase) return;
    const SessionState st = SaveSync_GetState();
    const bool inPeerSession = (st == SESSION_HOST_JOINING || st == SESSION_CLIENT_JOINING ||
                                st == SESSION_HOST_IN_GAME || st == SESSION_CLIENT_IN_GAME);
    uint32_t hostMask = 0, clientMask = 0, commonMask = 0;
    SaveSync_GetDlcMasks(&hostMask, &clientMask, &commonMask);
    if (ModSync_IsSessionDlcMaskLocked()) {
        const bool isHost = (st == SESSION_HOST_JOINING || st == SESSION_HOST_IN_GAME);
        const uint32_t localMask = isHost ? hostMask : clientMask;
        const uint32_t lockedMask = ModSync_GetLockedCommonDlcMask();
        if (inPeerSession && hostMask != clientMask && ((localMask | lockedMask) == lockedMask)) {
            (void)ModSync_ApplySessionDlcMask(g_exeBase, hostMask, clientMask, true);
        } else {
            (void)ModSync_ApplyLockedCommonDlcMask(g_exeBase, localMask, lockedMask, inPeerSession);
        }
        return;
    }
    (void)ModSync_ApplySessionDlcMask(g_exeBase, hostMask, clientMask, inPeerSession);
}

static bool ReadBoundedPrintableFolderPath(const BYTE* srcAddr, char* outFolder, size_t outCap)
{
    if (!outFolder || outCap == 0) return false;
    outFolder[0] = '\0';
    if (!srcAddr) return false;

    char raw[128] = {};
    const size_t maxBytes = (outCap - 1u < SAVE_NAME_FIELD_MAX_LEN)
        ? (outCap - 1u)
        : static_cast<size_t>(SAVE_NAME_FIELD_MAX_LEN);
    if (!SafeMemcpyPod(raw, srcAddr, maxBytes)) {
        return false;
    }
    raw[maxBytes] = '\0';

    size_t len = 0;
    while (len < maxBytes && raw[len] != '\0') {
        const unsigned char uch = static_cast<unsigned char>(raw[len]);
        if (uch < 0x20u || uch == 0x7Fu) {
            return false;
        }
        ++len;
    }
    while (len > 0 && (raw[len - 1] == ' ' || raw[len - 1] == '\t' ||
                       raw[len - 1] == '/' || raw[len - 1] == '\\')) {
        --len;
    }
    size_t start = 0;
    while (start < len && (raw[start] == ' ' || raw[start] == '\t')) {
        ++start;
    }
    if (start >= len) {
        return false;
    }
    const size_t cleanLen = len - start;
    memcpy(outFolder, raw + start, cleanLen);
    outFolder[cleanLen] = '\0';
    return true;
}

static bool IsEmptyOrDefaultLoadFolder(const char* folder)
{
    return !folder || !folder[0] || _stricmp(folder, "default") == 0;
}

static void ResolveActiveEngineLoadFolder(BYTE* exeBase, char* outFolder, size_t outCap)
{
    if (!outFolder || outCap == 0) return;
    outFolder[0] = '\0';
    if (!exeBase) return;

    BYTE loadTrigger = 0;
    (void)SafeReadPod(exeBase + LOAD_TRIGGER_DAT_RVA, &loadTrigger);

    // Disassembly of WorldInitLoad (0x1402A8479: lea rbx, [0x140A1F940] = WORLD + 0xA20 =
    // SAVE_NAME_FIELD_OFFSET; 0x1402A8497: lea r14, [0x1409DECA0] = SAVE_NAME_DAT_RVA) and
    // LoadHeader (0x140454A82: lea r8, [0x140A1F940]): before WorldInitLoad copies 0x9DECA0 ->
    // WORLD+0xA20 at 0x2A8E40, LOAD_TRIGGER_DAT_RVA is 1 and SAVE_NAME_DAT_RVA holds the target.
    char worldField[128] = {};
    char datField[128] = {};
    (void)ReadBoundedPrintableFolderPath(
        exeBase + WORLD_RVA + SAVE_NAME_FIELD_OFFSET, worldField, sizeof(worldField));
    (void)ReadBoundedPrintableFolderPath(
        exeBase + SAVE_NAME_DAT_RVA, datField, sizeof(datField));

    if (loadTrigger != 0u && !IsEmptyOrDefaultLoadFolder(datField)) {
        strncpy_s(outFolder, outCap, datField, _TRUNCATE);
        return;
    }
    if (!IsEmptyOrDefaultLoadFolder(worldField)) {
        strncpy_s(outFolder, outCap, worldField, _TRUNCATE);
        return;
    }
    if (!IsEmptyOrDefaultLoadFolder(datField)) {
        strncpy_s(outFolder, outCap, datField, _TRUNCATE);
        return;
    }
    if (!ModSync_IsRealProcessExeImage(exeBase)) {
        char mockAltField[128] = {};
        if (ReadBoundedPrintableFolderPath(exeBase + WORLD_RVA + 0xF720u,
                                           mockAltField, sizeof(mockAltField)) &&
            !IsEmptyOrDefaultLoadFolder(mockAltField)) {
            strncpy_s(outFolder, outCap, mockAltField, _TRUNCATE);
        }
    }
}

bool ModSync_IsRealProcessExeImage(const BYTE* exeBase)
{
    if (!exeBase || exeBase != g_exeBase) {
        return false;
    }
    const BYTE* procModule = reinterpret_cast<const BYTE*>(GetModuleHandleW(nullptr));
    return procModule != nullptr && exeBase == procModule;
}

bool ModSync_IsExecutableCodeAddress(uintptr_t addr)
{
    if (addr == 0u || !IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(addr), 1u)) {
        return false;
    }
    MEMORY_BASIC_INFORMATION mbi = {};
    if (VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)) == 0u) {
        return false;
    }
    if (mbi.State != MEM_COMMIT) {
        return false;
    }
    const DWORD prot = mbi.Protect;
    if ((prot & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) {
        return false;
    }
    constexpr DWORD kExecMask =
        PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return (prot & kExecMask) != 0u;
}

static bool IsExistingRegularFilePathA(const char* path)
{
    if (!path || !path[0]) return false;
    const DWORD attr = GetFileAttributesA(path);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0u;
}

bool ModSync_TryResolveEngineFullPath(BYTE* exeBase, const char* relPath,
                                      char* outFullPath, size_t outFullPathCap)
{
    if (!outFullPath || outFullPathCap == 0) return false;
    outFullPath[0] = '\0';
    if (!exeBase || !relPath || !relPath[0]) {
        return false;
    }
    uintptr_t fnAddr = 0;
    if (!SafeReadPod(exeBase + IMPORT_C3D_GET_FULL_PATH_RVA, &fnAddr) ||
        !ModSync_IsExecutableCodeAddress(fnAddr)) {
        return false;
    }

    char resolved[MAX_PATH * 2] = {};
    bool okCall = false;
    DiagLog_BeginSafeSeh();
    __try {
        typedef void (__fastcall* FnC3dPathGetFullPath)(char* outFull, const char* rel);
        reinterpret_cast<FnC3dPathGetFullPath>(fnAddr)(resolved, relPath);
        resolved[sizeof(resolved) - 1u] = '\0';
        okCall = (resolved[0] != '\0');
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
        okCall = false;
    }
    DiagLog_EndSafeSeh();
    if (!okCall) {
        return false;
    }
    strncpy_s(outFullPath, outFullPathCap, resolved, _TRUNCATE);
    return outFullPath[0] != '\0';
}

static bool ProbeHeaderBinUnderGameRoot(const char* rootDir, const char* normFolder)
{
    if (!rootDir || !rootDir[0] || !normFolder || !normFolder[0]) {
        return false;
    }
    char candidate[MAX_PATH * 2] = {};
    _snprintf_s(candidate, sizeof(candidate), _TRUNCATE, "%s\\%s\\header.bin", rootDir, normFolder);
    if (IsExistingRegularFilePathA(candidate)) {
        return true;
    }
    _snprintf_s(candidate, sizeof(candidate), _TRUNCATE,
                "%s\\media_soviet\\%s\\header.bin", rootDir, normFolder);
    return IsExistingRegularFilePathA(candidate);
}

static bool DoesLoadFolderContainSavedHeaderBin(BYTE* exeBase, const char* folder)
{
    if (!folder || !folder[0] || _stricmp(folder, "terrain_reload") == 0) {
        return false;
    }
    char relHeader[MAX_PATH] = {};
    _snprintf_s(relHeader, sizeof(relHeader), _TRUNCATE, "%s/header.bin", folder);
    char engineFull[MAX_PATH * 2] = {};
    if (ModSync_TryResolveEngineFullPath(exeBase, relHeader, engineFull, sizeof(engineFull)) &&
        IsExistingRegularFilePathA(engineFull)) {
        return true;
    }

    char normFolder[MAX_PATH] = {};
    strncpy_s(normFolder, sizeof(normFolder), folder, _TRUNCATE);
    for (size_t i = 0; normFolder[i] != '\0'; ++i) {
        if (normFolder[i] == '/') normFolder[i] = '\\';
    }

    char directPath[MAX_PATH * 2] = {};
    _snprintf_s(directPath, sizeof(directPath), _TRUNCATE, "%s\\header.bin", normFolder);
    if (IsExistingRegularFilePathA(directPath)) {
        return true;
    }

    const char* diagGameDir = DiagLog_GetGameDir();
    if (ProbeHeaderBinUnderGameRoot(diagGameDir, normFolder)) {
        return true;
    }
    char exeRootDir[MAX_PATH] = {};
    if (GetExeRootDir(exeRootDir, sizeof(exeRootDir)) &&
        (!diagGameDir || _stricmp(exeRootDir, diagGameDir) != 0) &&
        ProbeHeaderBinUnderGameRoot(exeRootDir, normFolder)) {
        return true;
    }
    return false;
}

bool ModSync_IsLoadingExistingSavedGame(BYTE* exeBase)
{
    if (!exeBase) return false;
    BYTE terrainFlag = 0;
    if (!SafeReadPod(exeBase + TERRAIN_FLAG_DAT_RVA, &terrainFlag) || terrainFlag != 0u) {
        return false; // Procedural random terrain New Game
    }
    char folder[128] = {};
    ResolveActiveEngineLoadFolder(exeBase, folder, sizeof(folder));
    if (folder[0] != '\0') {
        return DoesLoadFolderContainSavedHeaderBin(exeBase, folder);
    }
    return !ModSync_IsRealProcessExeImage(exeBase);
}

bool ModSync_SanitizeEarlyStartYearOnSaveLoad(BYTE* exeBase)
{
    if (!ModSync_IsLoadingExistingSavedGame(exeBase)) {
        return false; // New game (procedural or pre-made map): preserve chosen Early Start year mode
    }
    int32_t startYearMode = 0;
    BYTE* modeAddr = exeBase + WORLD_RVA + kWorldStartYearModeOffset;
    if (!SafeReadPod(modeAddr, &startYearMode)) {
        return false;
    }
    if ((startYearMode >= 3 && startYearMode <= 6) || startYearMode > 1000) {
        if (SafeWritePod(modeAddr, kDefaultStartYearMode)) {
            Logf("republicmp  LOAD_SYNC: sanitized stale Early Start yearMode=%d -> %d before save load (prevents 0.40/0.60/0.85/0.35 price re-scaling)",
                 startYearMode, kDefaultStartYearMode);
            DiagLog_Printf("ECONOMY", "Sanitized stale WORLD+0xD98 startYearMode=%d -> %d before save load (existing save header.bin verified)",
                           startYearMode, kDefaultStartYearMode);
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// POD SEH Helpers for SOVIET_WORKSHOP_MANAGER (No C++ destructors in __try!)
// ---------------------------------------------------------------------------

static bool IsRepublicMpSelfId(uint64_t id)
{
    return id == 3834234182ULL || id == 3823543010ULL || id == 3822972914ULL;
}

static uint32_t DlcAppIdToMaskBit(uint32_t dlcAppId)
{
    switch (dlcAppId) {
        case 1948180u: return 1u << 0; // dlc1: Help for Ukraine
        case 2499360u: return 1u << 1; // dlc2: Biomes
        case 3334790u: return 1u << 2; // dlc3: Early Start
        case 3333420u: return 1u << 3; // dlc4: World Maps
        case 5303130u: return 1u << 4; // dlc5: Space Program
        default:       return 0u;
    }
}

bool ModSync_CheckItemRequiredDlcsAllowed(const uint32_t* reqDlcAppIds, int count, uint32_t commonDlcMask)
{
    if (!reqDlcAppIds || count <= 0) return true;
    for (int i = 0; i < count; ++i) {
        const uint32_t bit = DlcAppIdToMaskBit(reqDlcAppIds[i]);
        if (bit != 0u && (commonDlcMask & bit) == 0u) {
            return false;
        }
    }
    return true;
}

static int SafeReadWorkshopItemRequiredDlcs(BYTE* exeBase, uint64_t workshopId, uint32_t* outAppIds, int maxOut)
{
    if (!exeBase || workshopId == 0 || !outAppIds || maxOut <= 0) return 0;
    int count = 0;
    DiagLog_BeginSafeSeh();
    __try {
        const BYTE* head = *(const BYTE* const*)(exeBase + WORKSHOP_REQ_DLC_MAP_RVA);
        if (IsPointerLikeX64((uint64_t)(uintptr_t)head)) {
            const BYTE* cur = *(const BYTE* const*)(head + 0x08); // _Parent (root)
            const BYTE* lb  = head;
            for (int depth = 0; depth < 64 && IsPointerLikeX64((uint64_t)(uintptr_t)cur); ++depth) {
                if (*(const uint8_t*)(cur + 0x19) != 0) break; // _Isnil
                const uint64_t key = *(const uint64_t*)(cur + 0x20);
                if (key < workshopId) {
                    cur = *(const BYTE* const*)(cur + 0x10); // _Right
                } else {
                    lb  = cur;
                    cur = *(const BYTE* const*)(cur + 0x00); // _Left
                }
            }
            if (lb != head && IsPointerLikeX64((uint64_t)(uintptr_t)lb) &&
                *(const uint8_t*)(lb + 0x19) == 0 && *(const uint64_t*)(lb + 0x20) == workshopId) {
                const uint32_t* vBegin = *(const uint32_t* const*)(lb + 0x30);
                const uint32_t* vEnd   = *(const uint32_t* const*)(lb + 0x38);
                if (IsPointerLikeX64((uint64_t)(uintptr_t)vBegin) && vEnd >= vBegin) {
                    ptrdiff_t n = vEnd - vBegin;
                    if (n > 0 && n <= 32) {
                        int toCopy = ((int)n < maxOut) ? (int)n : maxOut;
                        for (int i = 0; i < toCopy; ++i) {
                            outAppIds[i] = vBegin[i];
                        }
                        count = toCopy;
                    }
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        count = 0;
    }
    DiagLog_EndSafeSeh();
    return count;
}

static bool SafeIsWorkshopItemAllowedByCommonDlc(BYTE* exeBase, uint64_t workshopId,
                                                 uint32_t commonDlcMask, bool dlcMaskActive)
{
    if (!dlcMaskActive || !exeBase || workshopId == 0) return true;
    uint32_t reqDlcs[32] = {};
    int reqCount = SafeReadWorkshopItemRequiredDlcs(exeBase, workshopId, reqDlcs, 32);
    return ModSync_CheckItemRequiredDlcsAllowed(reqDlcs, reqCount, commonDlcMask);
}

static void ConvertUtf16ToUtf8(const wchar_t* src, char* dst, size_t dstCap)
{
    if (!dst || dstCap == 0) return;
    dst[0] = '\0';
    if (!src || !src[0]) return;
    int written = WideCharToMultiByte(CP_UTF8, 0, src, -1, dst, (int)dstCap, nullptr, nullptr);
    if (written <= 0) {
        dst[0] = '\0';
    } else {
        dst[dstCap - 1] = '\0';
    }
}

static uint64_t ParseWorkshopIdFromFolderStr(const char* folderStr)
{
    if (!folderStr || !folderStr[0]) return 0;
    const char* p = folderStr;
    if (_strnicmp(p, "workshop_subscribed/", 20) == 0 || _strnicmp(p, "workshop_subscribed\\", 20) == 0) {
        p += 20;
    } else if (_strnicmp(p, "workshop_wip/", 13) == 0 || _strnicmp(p, "workshop_wip\\", 13) == 0) {
        p += 13;
    }
    if (*p < '0' || *p > '9') return 0;
    return _strtoui64(p, nullptr, 10);
}

static void* SafeGetEngineWorkshopMgr()
{
    void* ptr = nullptr;
    DiagLog_BeginSafeSeh();
    __try {
        if (g_exeBase) {
            ptr = *(void**)(g_exeBase + WORKSHOP_MGR_PTR_RVA);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ptr = nullptr;
    }
    DiagLog_EndSafeSeh();
    return ptr;
}

static int SafeGetWorkshopMgrCount(void* mgrPtr)
{
    int result = 0;
    DiagLog_BeginSafeSeh();
    __try {
        if (mgrPtr) {
            BYTE** begin = *(BYTE***)((BYTE*)mgrPtr + WORKSHOP_MGR_ITEMS_BEGIN_OFF);
            BYTE** end   = *(BYTE***)((BYTE*)mgrPtr + WORKSHOP_MGR_ITEMS_END_OFF);
            if (begin && end >= begin) {
                ptrdiff_t n = end - begin;
                if (n >= 0 && n <= 16384) result = (int)n;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        result = 0;
    }
    DiagLog_EndSafeSeh();
    return result;
}

static uint64_t SafeGetRawItemId(BYTE* item)
{
    uint64_t id = 0;
    char folderBuf[128] = {};
    DiagLog_BeginSafeSeh();
    __try {
        if (item) {
            id = *(const uint64_t*)(item + ITEM_ID_QWORD_OFF);
            if (id == 0) {
                const char* fstr = (const char*)(item + ITEM_FOLDER_STR_OFF);
                for (size_t i = 0; i + 1 < sizeof(folderBuf) && fstr[i]; ++i) {
                    folderBuf[i] = fstr[i];
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        id = 0;
        folderBuf[0] = '\0';
    }
    DiagLog_EndSafeSeh();
    if (id == 0 && folderBuf[0]) {
        id = ParseWorkshopIdFromFolderStr(folderBuf);
    }
    return id;
}

static int SafeGetRawItemType(BYTE* item)
{
    int t = WORKSHOP_ITEMTYPE_UNKNOWN;
    DiagLog_BeginSafeSeh();
    __try {
        if (item) t = *(const int*)(item + ITEM_TYPE_OFF);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        t = WORKSHOP_ITEMTYPE_UNKNOWN;
    }
    DiagLog_EndSafeSeh();
    return t;
}

static bool SafeGetRawItemDisabled(BYTE* item)
{
    bool disabled = false;
    DiagLog_BeginSafeSeh();
    __try {
        if (item) disabled = (*(const uint8_t*)(item + ITEM_IS_DISABLED_OFF) != 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        disabled = false;
    }
    DiagLog_EndSafeSeh();
    return disabled;
}

static bool SafeReadWorkshopMgrItem(void* mgrPtr, int index, uint64_t* idOut,
                                    bool* isWipOut, bool* isDisabledOut, int* typeOut,
                                    char* titleOut, size_t titleMax)
{
    bool ok = false;
    uint64_t id = 0;
    bool isWip = false;
    bool isDisabled = false;
    int itemType = WORKSHOP_ITEMTYPE_UNKNOWN;
    wchar_t wname[256] = {};
    char folderBuf[128] = {};

    DiagLog_BeginSafeSeh();
    __try {
        BYTE** begin = *(BYTE***)((BYTE*)mgrPtr + WORKSHOP_MGR_ITEMS_BEGIN_OFF);
        BYTE** end   = *(BYTE***)((BYTE*)mgrPtr + WORKSHOP_MGR_ITEMS_END_OFF);
        if (begin && index >= 0 && begin + index < end) {
            BYTE* item = begin[index];
            if (item) {
                const uint8_t isSub = *(const uint8_t*)(item + ITEM_IS_SUBSCRIBED_OFF);
                const uint8_t isDis = *(const uint8_t*)(item + ITEM_IS_DISABLED_OFF);
                isWip = (isSub == 0);
                isDisabled = (isDis != 0);
                itemType = *(const int*)(item + ITEM_TYPE_OFF);
                id = *(const uint64_t*)(item + ITEM_ID_QWORD_OFF);

                const char* fstr = (const char*)(item + ITEM_FOLDER_STR_OFF);
                for (size_t i = 0; i + 1 < sizeof(folderBuf) && fstr[i]; ++i) {
                    folderBuf[i] = fstr[i];
                }

                const wchar_t* srcW = (const wchar_t*)(item + ITEM_NAME_OFF);
                for (size_t i = 0; i + 1 < 256 && srcW[i] != L'\0'; ++i) {
                    wname[i] = srcW[i];
                }
                ok = true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();

    if (!ok) return false;
    if (id == 0 && folderBuf[0]) {
        id = ParseWorkshopIdFromFolderStr(folderBuf);
    }
    if (id == 0) return false;

    if (idOut) *idOut = id;
    if (isWipOut) *isWipOut = isWip;
    if (isDisabledOut) *isDisabledOut = isDisabled;
    if (typeOut) *typeOut = itemType;
    if (titleOut && titleMax > 0) {
        ConvertUtf16ToUtf8(wname, titleOut, titleMax);
        if (!titleOut[0]) {
            _snprintf_s(titleOut, titleMax, _TRUNCATE, isWip ? "WIP #%llu" : "Workshop #%llu",
                        (unsigned long long)id);
        }
    }
    return true;
}

bool ModSync_ReadWorkshopMgrItemForTest(void* mgrPtr, int index, uint64_t* idOut, bool* isWipOut,
                                        bool* isDisabledOut, int* typeOut, char* titleOut, size_t titleMax)
{
    return SafeReadWorkshopMgrItem(mgrPtr, index, idOut, isWipOut, isDisabledOut, typeOut, titleOut, titleMax);
}

// Clears SOVIET_WORKSHOP_MANAGER::uiFilteredItems (+0x18..+0x2F) so UI does not hold
// stale pointers to hidden/reordered SOVIET_WORKSHOP_ITEM* entries.
static void SafeClearWorkshopUiFiltered(void* mgrPtr)
{
    if (!mgrPtr) return;
    DiagLog_BeginSafeSeh();
    __try {
        BYTE** uiBegin = *(BYTE***)((BYTE*)mgrPtr + WORKSHOP_MGR_UIFILTER_BEGIN_OFF);
        BYTE** uiEnd   = *(BYTE***)((BYTE*)mgrPtr + WORKSHOP_MGR_UIFILTER_END_OFF);
        BYTE** uiCap   = *(BYTE***)((BYTE*)mgrPtr + WORKSHOP_MGR_UIFILTER_CAP_OFF);
        if (uiBegin && uiEnd > uiBegin && uiCap >= uiEnd && (uiEnd - uiBegin) <= 16384) {
            *(BYTE***)((BYTE*)mgrPtr + WORKSHOP_MGR_UIFILTER_END_OFF) = uiBegin;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

// Restores any excluded SOVIET_WORKSHOP_ITEM* pointers back into the active vector range
// [begin .. _Mylast) so singleplayer mods are immediately available and o_workshopRefresh
// frees 100% of allocated items without leaking.
static void SafeRestoreWorkshopMgr(void* mgrPtr, int* ioHiddenTail)
{
    if (!mgrPtr || !ioHiddenTail || *ioHiddenTail <= 0) return;
    DiagLog_BeginSafeSeh();
    __try {
        BYTE** begin = *(BYTE***)((BYTE*)mgrPtr + WORKSHOP_MGR_ITEMS_BEGIN_OFF);
        BYTE** end   = *(BYTE***)((BYTE*)mgrPtr + WORKSHOP_MGR_ITEMS_END_OFF);
        BYTE** cap   = *(BYTE***)((BYTE*)mgrPtr + WORKSHOP_MGR_ITEMS_CAP_OFF);
        if (begin && end >= begin && end + *ioHiddenTail <= cap) {
            *(BYTE***)((BYTE*)mgrPtr + WORKSHOP_MGR_ITEMS_END_OFF) = end + *ioHiddenTail;
        }
        *ioHiddenTail = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *ioHiddenTail = 0;
    }
    DiagLog_EndSafeSeh();
    SafeClearWorkshopUiFiltered(mgrPtr);
}

static bool IsIdInArray(uint64_t id, const uint64_t* ids, int count)
{
    if (!ids || count <= 0) return false;
    for (int k = 0; k < count; ++k) {
        if (ids[k] == id) return true;
    }
    return false;
}

static bool ExtractWipFolderLeafPod(const char* rawStr, bool allowBareStem, char* outLeaf, size_t outCap)
{
    if (outLeaf && outCap > 0) outLeaf[0] = '\0';
    if (!rawStr || !rawStr[0] || !outLeaf || outCap == 0) return false;

    const char* p = rawStr;
    if (_strnicmp(p, "MIRRORZ_", 8) == 0) p += 8;
    if (_strnicmp(p, "media_soviet/", 13) == 0 || _strnicmp(p, "media_soviet\\", 13) == 0) p += 13;

    if (_strnicmp(p, "workshop_wip/", 13) == 0 || _strnicmp(p, "workshop_wip\\", 13) == 0) {
        p += 13;
    } else if (!allowBareStem ||
               _strnicmp(p, "workshop_subscribed/", 20) == 0 ||
               _strnicmp(p, "workshop_subscribed\\", 20) == 0 ||
               _strnicmp(p, "workshop/", 9) == 0 ||
               _strnicmp(p, "workshop\\", 9) == 0) {
        return false;
    }

    const char* s1 = strchr(p, '/');
    const char* s2 = strchr(p, '\\');
    const char* slash = (!s1) ? s2 : (!s2 ? s1 : (s1 < s2 ? s1 : s2));
    const size_t len = slash ? static_cast<size_t>(slash - p) : strlen(p);
    if (len == 0 || len >= outCap) return false;
    memcpy(outLeaf, p, len);
    outLeaf[len] = '\0';
    return true;
}

static bool IsLeafInAllowedGenWipPod(const char* leaf, const AllowedGenWipSnapshotPod* snap)
{
    if (!leaf || !leaf[0] || !snap || snap->count <= 0) return false;
    for (int i = 0; i < snap->count && i < kMaxAllowedGenWipFolders; ++i) {
        if (_stricmp(leaf, snap->names[i]) == 0) return true;
    }
    return false;
}

static bool SafeReadRawItemFolderPod(BYTE* item, char* outFolder, size_t outCap, bool* outIsWip)
{
    if (outFolder && outCap > 0) outFolder[0] = '\0';
    if (outIsWip) *outIsWip = false;
    if (!item || !outFolder || outCap == 0) return false;
    bool ok = false;
    bool isWip = false;
    DiagLog_BeginSafeSeh();
    __try {
        isWip = (*(const uint8_t*)(item + ITEM_IS_SUBSCRIBED_OFF) == 0);
        const char* fstr = (const char*)(item + ITEM_FOLDER_STR_OFF);
        for (size_t i = 0; i + 1 < outCap && fstr[i]; ++i) {
            outFolder[i] = fstr[i];
        }
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outFolder[0] = '\0';
        ok = false;
    }
    DiagLog_EndSafeSeh();
    if (ok && outIsWip) *outIsWip = isWip;
    return ok;
}

static bool IsWorkshopIdInRange(BYTE* const* begin, int count, uint64_t id)
{
    for (int k = 0; k < count; ++k) {
        if (SafeGetRawItemId(begin[k]) == id) return true;
    }
    return false;
}

static bool IsGeneratedWipLeafInRange(BYTE* const* begin, int count, const char* leaf)
{
    if (!leaf || !leaf[0]) return false;
    for (int k = 0; k < count; ++k) {
        char existingFolder[128] = {};
        char existingLeaf[64] = {};
        bool existingWip = false;
        if (SafeReadRawItemFolderPod(begin[k], existingFolder, sizeof(existingFolder), &existingWip) &&
            ExtractWipFolderLeafPod(existingFolder, existingWip, existingLeaf, sizeof(existingLeaf)) &&
            _stricmp(existingLeaf, leaf) == 0) {
            return true;
        }
    }
    return false;
}

static bool SafeWorkshopItemSortsAfter(BYTE* a, BYTE* b)
{
    const uint64_t idA = SafeGetRawItemId(a);
    const uint64_t idB = SafeGetRawItemId(b);
    if (idA != idB) return idA > idB;
    char fa[128] = {};
    char fb[128] = {};
    (void)SafeReadRawItemFolderPod(a, fa, sizeof(fa), nullptr);
    (void)SafeReadRawItemFolderPod(b, fb, sizeof(fb), nullptr);
    return _stricmp(fa, fb) > 0;
}

struct WorkshopFilterCounts {
    int total;
    int kept;
    int keptText;
    int skippedSelf;
    int skippedZero;
    int skippedDup;
    int skippedMissing;
};

// Partitions and sorts the SOVIET_WORKSHOP_MANAGER vector in-place so only
// allowedIds (plus subscribed localization items, WORKSHOP_ITEMTYPE_TEXT == 0,
// and explicitly whitelisted plugin-generated workshop_wip folders) remain in
// [begin .. begin + kept) in deterministic ascending order, excluding disabled,
// duplicate, unsubscribed WIP text, and DLC-incompatible items, while excluded
// items are preserved in [kept .. total).
static int SafeFilterAndSortWorkshopMgrEx(void* mgrPtr, const uint64_t* allowedIds, int allowedCount,
                                          int* ioHiddenTail, BYTE* exeBase,
                                          uint32_t commonDlcMask, bool dlcMaskActive,
                                          const AllowedGenWipSnapshotPod* allowedWipSnap,
                                          WorkshopFilterCounts* outCounts = nullptr)
{
    if (outCounts) *outCounts = {};
    if (!mgrPtr) return 0;
    SafeRestoreWorkshopMgr(mgrPtr, ioHiddenTail);

    int result = 0;
    DiagLog_BeginSafeSeh();
    __try {
        BYTE** begin = *(BYTE***)((BYTE*)mgrPtr + WORKSHOP_MGR_ITEMS_BEGIN_OFF);
        BYTE** end   = *(BYTE***)((BYTE*)mgrPtr + WORKSHOP_MGR_ITEMS_END_OFF);
        if (begin && end > begin) {
            int total = (int)(end - begin);
            if (total > 0 && total <= 16384) {
                int kept = 0;
                int keptText = 0;
                int skippedSelf = 0;
                int skippedZero = 0;
                int skippedDup = 0;
                for (int i = 0; i < total; ++i) {
                    BYTE* item = begin[i];
                    if (!item) continue;
                    if (SafeGetRawItemDisabled(item)) continue;

                    char folderBuf[128] = {};
                    char wipLeaf[64] = {};
                    bool isWip = false;
                    (void)SafeReadRawItemFolderPod(item, folderBuf, sizeof(folderBuf), &isWip);
                    const bool isWhitelistedGenWip =
                        isWip &&
                        ExtractWipFolderLeafPod(folderBuf, true, wipLeaf, sizeof(wipLeaf)) &&
                        IsLeafInAllowedGenWipPod(wipLeaf, allowedWipSnap);

                    const uint64_t id = SafeGetRawItemId(item);
                    if (id == 0 && !isWhitelistedGenWip) {
                        ++skippedZero;
                        continue;
                    }
                    if (id != 0 && IsRepublicMpSelfId(id)) {
                        ++skippedSelf;
                        continue;
                    }
                    if (id != 0 && !SafeIsWorkshopItemAllowedByCommonDlc(exeBase, id, commonDlcMask, dlcMaskActive)) {
                        continue;
                    }
                    const int itemType = SafeGetRawItemType(item);
                    const bool inAllowed = (id != 0) && IsIdInArray(id, allowedIds, allowedCount);
                    const bool isSubscribedText = (itemType == WORKSHOP_ITEMTYPE_TEXT) && !isWip;
                    if (!inAllowed && !isSubscribedText && !isWhitelistedGenWip) continue;
                    const bool isDup = (id != 0)
                        ? IsWorkshopIdInRange(begin, kept, id)
                        : IsGeneratedWipLeafInRange(begin, kept, wipLeaf);
                    if (isDup) {
                        ++skippedDup;
                        continue;
                    }
                    if (!inAllowed && isSubscribedText) ++keptText;
                    if (kept != i) {
                        BYTE* tmp = begin[kept];
                        begin[kept] = begin[i];
                        begin[i] = tmp;
                    }
                    ++kept;
                }

                // Insertion sort [0 .. kept - 1] by (Workshop ID, folder stem) so Host and Client
                // register building and vehicle types in the exact same deterministic order.
                for (int i = 1; i < kept; ++i) {
                    BYTE* keyItem = begin[i];
                    int j = i - 1;
                    while (j >= 0 && SafeWorkshopItemSortsAfter(begin[j], keyItem)) {
                        begin[j + 1] = begin[j];
                        --j;
                    }
                    begin[j + 1] = keyItem;
                }

                *(BYTE***)((BYTE*)mgrPtr + WORKSHOP_MGR_ITEMS_END_OFF) = begin + kept;
                if (ioHiddenTail) *ioHiddenTail = total - kept;
                if (outCounts) {
                    outCounts->total = total;
                    outCounts->kept = kept;
                    outCounts->keptText = keptText;
                    outCounts->skippedSelf = skippedSelf;
                    outCounts->skippedZero = skippedZero;
                    outCounts->skippedDup = skippedDup;
                }
                result = kept;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        result = -1;
    }
    DiagLog_EndSafeSeh();
    SafeClearWorkshopUiFiltered(mgrPtr);
    return result;
}

static int SafeFilterAndSortWorkshopMgr(void* mgrPtr, const uint64_t* allowedIds, int allowedCount,
                                        int* ioHiddenTail, WorkshopFilterCounts* outCounts = nullptr)
{
    const AllowedGenWipSnapshotPod wipSnap = g_allowedGeneratedWipSnap;
    return SafeFilterAndSortWorkshopMgrEx(mgrPtr, allowedIds, allowedCount, ioHiddenTail,
                                          g_exeBase, g_lastAppliedDlcCommonMask, g_sessionDlcMaskApplied,
                                          &wipSnap, outCounts);
}

// ---------------------------------------------------------------------------
// Parsing workshopconfig.ini & Save header.bin
// ---------------------------------------------------------------------------

static void ParseWorkshopConfigLine(const char* rawLine, char* titleOut, size_t titleMax, int* typeOut)
{
    if (!rawLine) return;
    const char* p = rawLine;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    if (*p == '\0' || (p[0] == '/' && p[1] == '/')) return;

    if (_strnicmp(p, "$ITEM_TYPE", 10) == 0 && (p[10] == ' ' || p[10] == '\t')) {
        if (!typeOut) return;
        const char* val = p + 10;
        if (strstr(val, "WORKSHOP_ITEMTYPE_TEXT")) *typeOut = WORKSHOP_ITEMTYPE_TEXT;
        else if (strstr(val, "WORKSHOP_ITEMTYPE_VEHICLESKIN")) *typeOut = WORKSHOP_ITEMTYPE_VEHICLESKIN;
        else if (strstr(val, "WORKSHOP_ITEMTYPE_VEHICLE")) *typeOut = WORKSHOP_ITEMTYPE_VEHICLE;
        else if (strstr(val, "WORKSHOP_ITEMTYPE_BUILDINGSKIN")) *typeOut = WORKSHOP_ITEMTYPE_BUILDINGSKIN;
        else if (strstr(val, "WORKSHOP_ITEMTYPE_BUILDINGEDITOR_ELEMENT")) *typeOut = WORKSHOP_ITEMTYPE_BUILDINGEDITOR_ELEMENT;
        else if (strstr(val, "WORKSHOP_ITEMTYPE_BUILDING")) *typeOut = WORKSHOP_ITEMTYPE_BUILDING;
        else if (strstr(val, "WORKSHOP_ITEMTYPE_LANDSCAPE")) *typeOut = WORKSHOP_ITEMTYPE_LANDSCAPE;
        else if (strstr(val, "WORKSHOP_ITEMTYPE_SCRIPT")) *typeOut = WORKSHOP_ITEMTYPE_SCRIPT;
    } else if (_strnicmp(p, "$ITEM_NAME", 10) == 0 && (p[10] == ' ' || p[10] == '\t')) {
        if (!titleOut || titleMax == 0) return;
        const char* val = p + 10;
        while (*val == ' ' || *val == '\t') ++val;
        if (*val == '\0' || *val == '\r' || *val == '\n') return;

        size_t len = 0;
        if (*val == '"') {
            ++val;
            const char* q2 = strchr(val, '"');
            len = q2 ? (size_t)(q2 - val) : strlen(val);
            while (!q2 && len > 0 && (val[len - 1] == '\r' || val[len - 1] == '\n')) --len;
        } else {
            const char* comment = strstr(val, "//");
            len = comment ? (size_t)(comment - val) : strlen(val);
            while (len > 0 && (val[len - 1] == ' ' || val[len - 1] == '\t' ||
                               val[len - 1] == '\r' || val[len - 1] == '\n')) {
                --len;
            }
        }
        if (len > 0) {
            if (len >= titleMax) len = titleMax - 1;
            memcpy(titleOut, val, len);
            titleOut[len] = '\0';
        }
    }
}

void ModSync_ParseWorkshopConfigBufferForTest(const char* text, char* titleOut, size_t titleMax, int* typeOut)
{
    if (!text) return;
    const char* p = text;
    while (*p) {
        const char* nl = strchr(p, '\n');
        size_t lineLen = nl ? (size_t)(nl - p) : strlen(p);
        char line[512] = {};
        if (lineLen >= sizeof(line)) lineLen = sizeof(line) - 1;
        memcpy(line, p, lineLen);
        line[lineLen] = '\0';
        ParseWorkshopConfigLine(line, titleOut, titleMax, typeOut);
        if (!nl) break;
        p = nl + 1;
    }
}

static void ReadWorkshopConfigBasic(const char* configPath, char* titleOut, size_t titleMax, int* typeOut)
{
    FILE* f = nullptr;
    if (fopen_s(&f, configPath, "rb") != 0 || !f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        ParseWorkshopConfigLine(line, titleOut, titleMax, typeOut);
    }
    fclose(f);
}

static bool IsValidWorkshopModId(uint64_t id)
{
    if (id == 0 || IsRepublicMpSelfId(id)) return false;
    // Steam Workshop PublishedFileIDs for AppID 784150 are 9-11 digits (100,000,000 .. 99,999,999,999)
    if (id >= 100000000ULL && id <= 99999999999ULL) return true;
    // Or a local workshop/wip/784150 folder exists on disk for smaller custom IDs
    char tmp[MAX_PATH] = {};
    return ModSync_FindLocalModFolder(id, tmp, sizeof(tmp));
}

static void AppendUniqueIdPod(uint64_t id, uint64_t* outIds, int maxOut, int* ioCount)
{
    if (id == 0 || !outIds || !ioCount || *ioCount >= maxOut) return;
    for (int k = 0; k < *ioCount; ++k) {
        if (outIds[k] == id) return;
    }
    outIds[(*ioCount)++] = id;
}

static void AppendUniqueValidWorkshopId(uint64_t wsId, uint64_t* outIds, int maxOut, int* ioCount)
{
    if (!IsValidWorkshopModId(wsId)) return;
    AppendUniqueIdPod(wsId, outIds, maxOut, ioCount);
}

static void ParseHeaderBinAsciiRecords(const BYTE* base, size_t numRecords, uint64_t* outIds, int maxOut, int* ioCount)
{
    for (size_t i = 0; i < numRecords; ++i) {
        const char* rec = (const char*)(base + i * HEADER_BIN_RECORD_SIZE);
        char nameBuf[104] = {};
        memcpy(nameBuf, rec, 100);
        nameBuf[100] = '\0';
        const uint64_t wsId = ModSync_ParseWorkshopIdFromTypeName(nameBuf);
        AppendUniqueValidWorkshopId(wsId, outIds, maxOut, ioCount);
    }
}

void ModSync_ExtractHeaderBinModIdsFromBuffer(const void* data, size_t size, uint64_t* outIds, int maxOut, int* ioCount)
{
    if (!data || !outIds || maxOut <= 0 || !ioCount) return;
    if (size < HEADER_BIN_DATA_OFFSET) return;

    const BYTE* raw = (const BYTE*)data;
    uint32_t vehCount = 0;
    uint32_t bldCount = 0;
    uint32_t scriptCount = 0;
    memcpy(&vehCount, raw + kHeaderBinVehCountOffset, sizeof(vehCount));
    memcpy(&bldCount, raw + kHeaderBinBldCountOffset, sizeof(bldCount));
    memcpy(&scriptCount, raw + kHeaderBinScriptCountOffset, sizeof(scriptCount));

    const bool hasStructuredCounts = (bldCount > 0 || vehCount > 0 || scriptCount > 0);
    if (hasStructuredCounts && bldCount <= 100000u && vehCount <= 100000u && scriptCount <= 100000u) {
        const size_t asciiRecs = (size_t)bldCount + (size_t)vehCount;
        const size_t availAscii = (size - HEADER_BIN_DATA_OFFSET) / HEADER_BIN_RECORD_SIZE;
        const size_t recsToRead = (asciiRecs < availAscii) ? asciiRecs : availAscii;
        ParseHeaderBinAsciiRecords(raw + HEADER_BIN_DATA_OFFSET, recsToRead, outIds, maxOut, ioCount);

        const size_t scriptsOff = HEADER_BIN_DATA_OFFSET + asciiRecs * HEADER_BIN_RECORD_SIZE;
        if (scriptCount > 0 && scriptsOff < size) {
            const size_t availScripts = (size - scriptsOff) / sizeof(uint64_t);
            const size_t scriptsToRead = ((size_t)scriptCount < availScripts) ? (size_t)scriptCount : availScripts;
            for (size_t i = 0; i < scriptsToRead; ++i) {
                uint64_t wsId = 0;
                memcpy(&wsId, raw + scriptsOff + i * sizeof(uint64_t), sizeof(wsId));
                AppendUniqueValidWorkshopId(wsId, outIds, maxOut, ioCount);
            }
        }
        return;
    }

    // Legacy fallback when header counts are all zero (synthetic unit test buffers).
    if (size < HEADER_BIN_DATA_OFFSET + HEADER_BIN_RECORD_SIZE) return;
    size_t numRecords = (size - HEADER_BIN_DATA_OFFSET) / HEADER_BIN_RECORD_SIZE;
    if (numRecords > 100000) numRecords = 100000;
    ParseHeaderBinAsciiRecords(raw + HEADER_BIN_DATA_OFFSET, numRecords, outIds, maxOut, ioCount);
}

int ModSync_FilterAndSortWorkshopMgrForTest(void* mgrPtr, const uint64_t* allowedIds, int allowedCount, int* ioHiddenTail)
{
    return SafeFilterAndSortWorkshopMgr(mgrPtr, allowedIds, allowedCount, ioHiddenTail);
}

void ModSync_RestoreWorkshopMgrForTest(void* mgrPtr, int* ioHiddenTail)
{
    SafeRestoreWorkshopMgr(mgrPtr, ioHiddenTail);
}

static void PushUniqueValidModId(std::vector<uint64_t>& outIds, uint64_t id)
{
    if (!IsValidWorkshopModId(id)) return;
    if (std::find(outIds.begin(), outIds.end(), id) == outIds.end()) {
        outIds.push_back(id);
    }
}

static void ExtractHeaderFileModIds(const char* headerPath, std::vector<uint64_t>& outIds)
{
    FILE* f = nullptr;
    if (fopen_s(&f, headerPath, "rb") != 0 || !f) return;

    fseek(f, 0, SEEK_END);
    long fileSize = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fileSize < HEADER_BIN_DATA_OFFSET || fileSize > 16 * 1024 * 1024) {
        fclose(f);
        return;
    }

    std::vector<BYTE> buf((size_t)fileSize);
    size_t got = fread(buf.data(), 1, buf.size(), f);
    fclose(f);
    if (got < HEADER_BIN_DATA_OFFSET) return;

    std::vector<uint64_t> parsed(4096, 0);
    int parsedCount = 0;
    ModSync_ExtractHeaderBinModIdsFromBuffer(buf.data(), got, parsed.data(), (int)parsed.size(), &parsedCount);
    for (int i = 0; i < parsedCount; ++i) {
        PushUniqueValidModId(outIds, parsed[(size_t)i]);
    }
}

static int SafeCollectLiveWorldWorkshopIds(BYTE* exeBase, uint64_t* outIds, int maxOut)
{
    if (!exeBase || !outIds || maxOut <= 0) return 0;
    static constexpr int kMaxLiveRawIds = 512;
    uint64_t rawIds[kMaxLiveRawIds] = {};
    int rawCount = 0;

    DiagLog_BeginSafeSeh();
    __try {
        // 1. Live placed buildings (VEC_BUILDINGS -> bld+BLD_TYPE_OFFSET -> typeName at +0x00)
        BYTE** bBegin = *(BYTE***)(exeBase + VEC_BUILDINGS_BEGIN_RVA);
        BYTE** bEnd   = *(BYTE***)(exeBase + VEC_BUILDINGS_END_RVA);
        if (IsPointerLikeX64((uint64_t)(uintptr_t)bBegin) && bEnd > bBegin) {
            ptrdiff_t n = bEnd - bBegin;
            if (n > 200000) n = 200000;
            for (ptrdiff_t i = 0; i < n && rawCount < kMaxLiveRawIds; ++i) {
                BYTE* bld = bBegin[i];
                if (!IsPointerLikeX64((uint64_t)(uintptr_t)bld)) continue;
                const char* btype = *(const char* const*)(bld + BLD_TYPE_OFFSET);
                if (!IsPointerLikeX64((uint64_t)(uintptr_t)btype)) continue;
                char nameBuf[104] = {};
                for (size_t k = 0; k + 1 < sizeof(nameBuf) && btype[k]; ++k) nameBuf[k] = btype[k];
                AppendUniqueIdPod(ModSync_ParseWorkshopIdFromTypeName(nameBuf),
                                  rawIds, kMaxLiveRawIds, &rawCount);
            }
        }
        // 2. Live vehicles (VEC_VEHICLES -> veh+VEH_TYPE_PTR_OFFSET -> scriptName at +0x200)
        BYTE** vBegin = *(BYTE***)(exeBase + VEC_VEHICLES_BEGIN_RVA);
        BYTE** vEnd   = *(BYTE***)(exeBase + VEC_VEHICLES_END_RVA);
        if (IsPointerLikeX64((uint64_t)(uintptr_t)vBegin) && vEnd > vBegin) {
            ptrdiff_t n = vEnd - vBegin;
            if (n > 200000) n = 200000;
            for (ptrdiff_t i = 0; i < n && rawCount < kMaxLiveRawIds; ++i) {
                BYTE* veh = vBegin[i];
                if (!IsPointerLikeX64((uint64_t)(uintptr_t)veh)) continue;
                const BYTE* vtype = *(const BYTE* const*)(veh + VEH_TYPE_PTR_OFFSET);
                if (!IsPointerLikeX64((uint64_t)(uintptr_t)vtype)) continue;
                const char* sname = (const char*)(vtype + VEH_TYPE_SCRIPT_NAME_OFFSET);
                char nameBuf[104] = {};
                for (size_t k = 0; k + 1 < sizeof(nameBuf) && sname[k]; ++k) nameBuf[k] = sname[k];
                AppendUniqueIdPod(ModSync_ParseWorkshopIdFromTypeName(nameBuf),
                                  rawIds, kMaxLiveRawIds, &rawCount);
            }
        }
        // 3. Live running Workshop scripts (WORLD+0x13C70 -> script+0xD8 -> item+ITEM_ID_QWORD_OFF)
        BYTE** sBegin = *(BYTE***)(exeBase + WORLD_RVA + kWorldRunningScriptsOffset);
        BYTE** sEnd   = *(BYTE***)(exeBase + WORLD_RVA + kWorldRunningScriptsOffset + 8u);
        if (IsPointerLikeX64((uint64_t)(uintptr_t)sBegin) && sEnd > sBegin) {
            ptrdiff_t n = sEnd - sBegin;
            if (n > 4096) n = 4096;
            for (ptrdiff_t i = 0; i < n && rawCount < kMaxLiveRawIds; ++i) {
                BYTE* scr = sBegin[i];
                if (!IsPointerLikeX64((uint64_t)(uintptr_t)scr)) continue;
                BYTE* wsItem = *(BYTE**)(scr + kRunningScriptWorkshopItemOff);
                if (!IsPointerLikeX64((uint64_t)(uintptr_t)wsItem)) continue;
                const uint64_t wsId = *(const uint64_t*)(wsItem + ITEM_ID_QWORD_OFF);
                AppendUniqueIdPod(wsId, rawIds, kMaxLiveRawIds, &rawCount);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();

    int validCount = 0;
    for (int i = 0; i < rawCount && validCount < maxOut; ++i) {
        AppendUniqueValidWorkshopId(rawIds[i], outIds, maxOut, &validCount);
    }
    return validCount;
}

int ModSync_CollectLiveWorldWorkshopIdsForTest(unsigned char* exeBase, uint64_t* outIds, int maxOut)
{
    return SafeCollectLiveWorldWorkshopIds(exeBase, outIds, maxOut);
}

static void AccumulateNameDlcMaskPod(const char* rawName, uint32_t* ioMask)
{
    char tok[16] = {};
    if (SaveSync_ExtractDlcToken(rawName, tok, sizeof(tok))) {
        *ioMask |= SaveSync_GetDlcMask(tok);
    }
}

uint32_t ModSync_InspectLiveWorldRequiredDlcMask(unsigned char* exeBase)
{
    if (!exeBase) return 0u;
    uint32_t mask = 0u;
    DiagLog_BeginSafeSeh();
    __try {
        BYTE** bBegin = *(BYTE***)(exeBase + VEC_BUILDINGS_BEGIN_RVA);
        BYTE** bEnd   = *(BYTE***)(exeBase + VEC_BUILDINGS_END_RVA);
        if (IsPointerLikeX64((uint64_t)(uintptr_t)bBegin) && bEnd > bBegin) {
            ptrdiff_t n = bEnd - bBegin;
            if (n > 200000) n = 200000;
            for (ptrdiff_t i = 0; i < n; ++i) {
                BYTE* bld = bBegin[i];
                if (!IsPointerLikeX64((uint64_t)(uintptr_t)bld)) continue;
                const char* btype = *(const char* const*)(bld + BLD_TYPE_OFFSET);
                if (!IsPointerLikeX64((uint64_t)(uintptr_t)btype)) continue;
                char nameBuf[104] = {};
                for (size_t k = 0; k + 1 < sizeof(nameBuf) && btype[k]; ++k) nameBuf[k] = btype[k];
                AccumulateNameDlcMaskPod(nameBuf, &mask);
            }
        }
        BYTE** vBegin = *(BYTE***)(exeBase + VEC_VEHICLES_BEGIN_RVA);
        BYTE** vEnd   = *(BYTE***)(exeBase + VEC_VEHICLES_END_RVA);
        if (IsPointerLikeX64((uint64_t)(uintptr_t)vBegin) && vEnd > vBegin) {
            ptrdiff_t n = vEnd - vBegin;
            if (n > 200000) n = 200000;
            for (ptrdiff_t i = 0; i < n; ++i) {
                BYTE* veh = vBegin[i];
                if (!IsPointerLikeX64((uint64_t)(uintptr_t)veh)) continue;
                const BYTE* vtype = *(const BYTE* const*)(veh + VEH_TYPE_PTR_OFFSET);
                if (!IsPointerLikeX64((uint64_t)(uintptr_t)vtype)) continue;
                const char* sname = (const char*)(vtype + VEH_TYPE_SCRIPT_NAME_OFFSET);
                char nameBuf[104] = {};
                for (size_t k = 0; k + 1 < sizeof(nameBuf) && sname[k]; ++k) nameBuf[k] = sname[k];
                AccumulateNameDlcMaskPod(nameBuf, &mask);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
    return mask;
}

static void InspectLiveWorldModsInternal(std::vector<uint64_t>& outIds)
{
    if (!g_exeBase || !SaveSync_IsWorldLoaded()) return;
    std::vector<uint64_t> liveIds(512, 0);
    int n = SafeCollectLiveWorldWorkshopIds(g_exeBase, liveIds.data(), (int)liveIds.size());
    for (int i = 0; i < n; ++i) {
        PushUniqueValidModId(outIds, liveIds[(size_t)i]);
    }
}

static void InspectSaveModsInternal(const char* saveDir, std::vector<uint64_t>& outIds)
{
    if (!saveDir || !saveDir[0]) return;
    size_t beforeCount = outIds.size();
    char p1[MAX_PATH], p2[MAX_PATH];
    _snprintf_s(p1, sizeof(p1), _TRUNCATE, "%s\\header.bin", saveDir);
    _snprintf_s(p2, sizeof(p2), _TRUNCATE, "%s\\headerE.bin", saveDir);
    ExtractHeaderFileModIds(p1, outIds);
    ExtractHeaderFileModIds(p2, outIds);

    size_t added = outIds.size() - beforeCount;
    if (added > 0) {
        std::string idList;
        for (size_t i = beforeCount; i < outIds.size(); ++i) {
            if (!idList.empty()) idList += ",";
            char num[32];
            _snprintf_s(num, sizeof(num), _TRUNCATE, "%llu", (unsigned long long)outIds[i]);
            idList += num;
        }
        DiagLog_Printf("MOD_SYNC", "InspectSaveMods [%s]: found %zu Workshop mod(s): [%s]",
                       saveDir, added, idList.c_str());
    }
}

// ---------------------------------------------------------------------------
// Hook_WorkshopRefresh (RVA 0x8824A0)
// ---------------------------------------------------------------------------

struct HiddenTailInfo {
    uint64_t id;
    int      itemType;
    bool     isDisabled;
};

static int SafeReadHiddenTailItems(void* mgrPtr, int kept, int hiddenTail, HiddenTailInfo* outBuf, int maxOut)
{
    if (!mgrPtr || kept < 0 || hiddenTail <= 0 || !outBuf || maxOut <= 0) return 0;
    int logged = 0;
    DiagLog_BeginSafeSeh();
    __try {
        BYTE** begin = *(BYTE***)((BYTE*)mgrPtr + WORKSHOP_MGR_ITEMS_BEGIN_OFF);
        BYTE** cap   = *(BYTE***)((BYTE*)mgrPtr + WORKSHOP_MGR_ITEMS_CAP_OFF);
        if (begin && begin + kept + hiddenTail <= cap) {
            for (int i = 0; i < hiddenTail && logged < maxOut; ++i) {
                BYTE* item = begin[kept + i];
                if (!item) continue;
                outBuf[logged].id = SafeGetRawItemId(item);
                outBuf[logged].itemType = SafeGetRawItemType(item);
                outBuf[logged].isDisabled = SafeGetRawItemDisabled(item);
                ++logged;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
    return logged;
}

static void LogWorkshopFilterResultLocked(void* mgrPtr, int before, int kept, int hiddenTail,
                                          const WorkshopFilterCounts& counts)
{
    if (kept < 0) {
        Logf("republicmp  MOD_SYNC: ERROR SafeFilterAndSortWorkshopMgr failed with SEH exception (before=%d, allowed=%zu)",
             before, g_sessionAllowedIds.size());
        DiagLog_Printf("MOD_SYNC", "ERROR SafeFilterAndSortWorkshopMgr SEH failure (before=%d, allowed=%zu)",
                       before, g_sessionAllowedIds.size());
        return;
    }

    if (!mgrPtr) {
        Logf("republicmp  [MOD_SYNC] workshop_filter total=%d kept=%d skippedSelf=%d skippedZero=%d skippedMissing=%d",
             before, kept, counts.skippedSelf, counts.skippedZero, 0);
        return;
    }

    // Collect kept IDs to detect any allowed IDs missing from engine manager.
    std::vector<uint64_t> keptIds;
    keptIds.reserve(kept > 0 ? (size_t)kept : 0u);
    for (int i = 0; i < kept; ++i) {
        uint64_t id = 0;
        if (SafeReadWorkshopMgrItem(mgrPtr, i, &id, nullptr, nullptr, nullptr, nullptr, 0)) {
            keptIds.push_back(id);
        }
    }

    int missingCnt = 0;
    std::string missingStr;
    if (!g_sessionAllowedIds.empty()) {
        for (uint64_t reqId : g_sessionAllowedIds) {
            if (std::find(keptIds.begin(), keptIds.end(), reqId) == keptIds.end()) {
                if (missingCnt < 10) {
                    if (!missingStr.empty()) missingStr += ",";
                    char num[32] = {};
                    _snprintf_s(num, sizeof(num), _TRUNCATE, "%llu", (unsigned long long)reqId);
                    missingStr += num;
                }
                ++missingCnt;
            }
        }
    }

    const int effectiveTotal = (counts.total > 0) ? counts.total : before;
    Logf("republicmp  [MOD_SYNC] workshop_filter total=%d kept=%d skippedSelf=%d skippedZero=%d skippedMissing=%d keptText=%d skippedDup=%d",
         effectiveTotal, kept, counts.skippedSelf, counts.skippedZero, missingCnt, counts.keptText, counts.skippedDup);
    Logf("republicmp  MOD_SYNC: filtered SOVIET_WORKSHOP_MANAGER for Co-op session (%d -> %d items, hidden=%d, allowed=%zu, text=%d, dupSkipped=%d)",
         before, kept, hiddenTail, g_sessionAllowedIds.size(), counts.keptText, counts.skippedDup);

    if (missingCnt > 0) {
        Logf("republicmp  MOD_SYNC: WARNING engine SOVIET_WORKSHOP_MANAGER missing %d/%zu allowed mod(s): [%s%s]",
             missingCnt, g_sessionAllowedIds.size(), missingStr.c_str(), missingCnt > 10 ? ",..." : "");
        DiagLog_Printf("MOD_SYNC", "WARNING engine manager missing %d/%zu allowed mod(s): [%s%s]",
                       missingCnt, g_sessionAllowedIds.size(), missingStr.c_str(), missingCnt > 10 ? ",..." : "");
    }

    if (kept > 0) {
        std::string keptStr;
        const int logCap = (kept < 10) ? kept : 10;
        for (int i = 0; i < logCap; ++i) {
            uint64_t kid = 0;
            bool kWip = false, kDis = false;
            int kType = WORKSHOP_ITEMTYPE_UNKNOWN;
            if (!SafeReadWorkshopMgrItem(mgrPtr, i, &kid, &kWip, &kDis, &kType, nullptr, 0)) continue;
            char tok[56] = {};
            _snprintf_s(tok, sizeof(tok), _TRUNCATE, "%llu(t=%d,dis=%d,wip=%d)",
                        (unsigned long long)kid, kType, kDis ? 1 : 0, kWip ? 1 : 0);
            if (!keptStr.empty()) keptStr += ",";
            keptStr += tok;
        }
        if (!keptStr.empty()) {
            DiagLog_Printf("MOD_SYNC", "Kept %d item(s) (first %d): [%s%s]",
                           kept, logCap, keptStr.c_str(), kept > 10 ? ",..." : "");
        }
    }

    if (hiddenTail > 0) {
        HiddenTailInfo hidden[10] = {};
        const int logged = SafeReadHiddenTailItems(mgrPtr, kept, hiddenTail, hidden, 10);
        if (logged > 0) {
            std::string hiddenStr;
            for (int i = 0; i < logged; ++i) {
                char tok[48] = {};
                _snprintf_s(tok, sizeof(tok), _TRUNCATE, "%llu(t=%d,dis=%d)",
                            (unsigned long long)hidden[i].id, hidden[i].itemType,
                            hidden[i].isDisabled ? 1 : 0);
                if (!hiddenStr.empty()) hiddenStr += ",";
                hiddenStr += tok;
            }
            DiagLog_Printf("MOD_SYNC", "Hidden %d item(s) (first %d): [%s%s]",
                           hiddenTail, logged, hiddenStr.c_str(), hiddenTail > 10 ? ",..." : "");
        }
    }
}

static uint64_t CaptureAndClearSelectedWorkshopItemId(BYTE* exeBase)
{
    if (!exeBase) return 0;
    uintptr_t oldSel = 0;
    uint64_t oldId = 0;
    if (SafeReadPod(exeBase + WORKSHOP_SELECTED_ITEM_RVA, &oldSel) &&
        oldSel != 0 && IsPointerLikeX64(static_cast<uint64_t>(oldSel))) {
        oldId = SafeGetRawItemId(reinterpret_cast<BYTE*>(oldSel));
    }
    const uintptr_t zeroSel = 0;
    (void)SafeWritePod(exeBase + WORKSHOP_SELECTED_ITEM_RVA, zeroSel);
    return oldId;
}

static BYTE* FindWorkshopItemByIdInActiveRange(void* mgrPtr, uint64_t id)
{
    if (!mgrPtr || id == 0) return nullptr;
    BYTE* found = nullptr;
    DiagLog_BeginSafeSeh();
    __try {
        BYTE** begin = *reinterpret_cast<BYTE***>(reinterpret_cast<BYTE*>(mgrPtr) + WORKSHOP_MGR_ITEMS_BEGIN_OFF);
        BYTE** end   = *reinterpret_cast<BYTE***>(reinterpret_cast<BYTE*>(mgrPtr) + WORKSHOP_MGR_ITEMS_END_OFF);
        if (begin && end > begin && (end - begin) <= 16384) {
            for (BYTE** it = begin; it < end; ++it) {
                BYTE* item = *it;
                if (item && SafeGetRawItemId(item) == id) {
                    found = item;
                    break;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        found = nullptr;
    }
    DiagLog_EndSafeSeh();
    return found;
}

static void RebindOrClearSelectedWorkshopItemLocked(BYTE* exeBase, void* mgrPtr,
                                                    uint64_t preferredId, bool useCurrentIfPreferredZero)
{
    if (!exeBase) return;
    uint64_t targetId = preferredId;
    if (targetId == 0 && useCurrentIfPreferredZero) {
        uintptr_t curSel = 0;
        if (!SafeReadPod(exeBase + WORKSHOP_SELECTED_ITEM_RVA, &curSel) || curSel == 0) {
            const uint8_t zeroActive = 0;
            (void)SafeWritePod(exeBase + WORKSHOP_SELECTED_ACTIVE_RVA, zeroActive);
            return;
        }
        if (IsPointerLikeX64(static_cast<uint64_t>(curSel))) {
            targetId = SafeGetRawItemId(reinterpret_cast<BYTE*>(curSel));
        }
    }

    BYTE* rebound = (targetId != 0) ? FindWorkshopItemByIdInActiveRange(mgrPtr, targetId) : nullptr;
    const uintptr_t newSel = reinterpret_cast<uintptr_t>(rebound);
    (void)SafeWritePod(exeBase + WORKSHOP_SELECTED_ITEM_RVA, newSel);
    if (!rebound) {
        const uint8_t zeroActive = 0;
        (void)SafeWritePod(exeBase + WORKSHOP_SELECTED_ACTIVE_RVA, zeroActive);
    }
}

static void ApplySessionWorkshopFilterAndLogLocked(void* mgrPtr)
{
    if (!mgrPtr) return;
    const int before = SafeGetWorkshopMgrCount(mgrPtr) + g_hiddenTailCount;
    WorkshopFilterCounts counts = {};
    const int kept = SafeFilterAndSortWorkshopMgr(
        mgrPtr,
        g_sessionAllowedIds.empty() ? nullptr : g_sessionAllowedIds.data(),
        (int)g_sessionAllowedIds.size(),
        &g_hiddenTailCount,
        &counts);
    LogWorkshopFilterResultLocked(mgrPtr, before, kept, g_hiddenTailCount, counts);
    RebindOrClearSelectedWorkshopItemLocked(g_exeBase, mgrPtr, 0, true);
}

static void CatalogFromEngineManagerLocked(void* mgrPtr, bool fromRefreshHook)
{
    if (!mgrPtr) return;

    int count = SafeGetWorkshopMgrCount(mgrPtr);
    if (fromRefreshHook || count > 0) {
        g_engineMgrSeen = true;
    }

    // Remove previously cataloged engine items so unsubscribed/removed items do not linger.
    g_mods.erase(std::remove_if(g_mods.begin(), g_mods.end(),
                                [](const LocalModEntry& m) { return m.fromEngineMgr; }),
                 g_mods.end());

    if (count <= 0) return;

    const bool ugcOnline = ModSync_IsSteamUgcOnline();
    char rootDir[MAX_PATH] = {};
    GetExeRootDir(rootDir, sizeof(rootDir));

    for (int i = 0; i < count; ++i) {
        uint64_t id = 0;
        bool isWip = false;
        bool isDisabled = false;
        int itemType = WORKSHOP_ITEMTYPE_UNKNOWN;
        char title[128] = {};
        if (!SafeReadWorkshopMgrItem(mgrPtr, i, &id, &isWip, &isDisabled, &itemType, title, sizeof(title)))
            continue;
        if (!IsValidWorkshopModId(id))
            continue;

        LocalModEntry e = {};
        e.id = id;
        e.isWip = isWip;
        e.isDisabled = isDisabled;
        e.fromEngineMgr = true;
        e.itemType = itemType;
        strncpy_s(e.title, sizeof(e.title), title, _TRUNCATE);
        if (!ModSync_FindLocalModFolder(id, e.folderPath, sizeof(e.folderPath))) {
            if (isWip && rootDir[0]) {
                _snprintf_s(e.folderPath, sizeof(e.folderPath), _TRUNCATE,
                            "%s\\media_soviet\\workshop_wip\\%llu", rootDir, (unsigned long long)id);
            } else if (!isWip && rootDir[0]) {
                _snprintf_s(e.folderPath, sizeof(e.folderPath), _TRUNCATE,
                            "%s\\media_soviet\\workshop_subscribed\\%llu", rootDir, (unsigned long long)id);
            }
            if (!e.folderPath[0] && !isWip && ugcOnline && VerifySteamUgcActiveLocked()) {
                uint64_t sz = 0;
                uint32_t ts = 0;
                char folder[MAX_PATH] = {};
                if (pUGC_GetItemInstallInfo(s_pSteamUGC, id, &sz, folder, sizeof(folder), &ts)) {
                    strncpy_s(e.folderPath, sizeof(e.folderPath), folder, _TRUNCATE);
                }
            }
        }

        // Replace any non-engine entry for the same ID so engine manager stays authoritative.
        auto existing = std::find_if(g_mods.begin(), g_mods.end(),
                                     [id](const LocalModEntry& m) { return m.id == id; });
        if (existing != g_mods.end()) {
            *existing = e;
        } else {
            g_mods.push_back(e);
        }
    }
}

static bool g_inWorkshopRefreshHook = false;
static bool g_rebuildHostActiveOnRefresh = false;
static std::vector<uint64_t> g_pendingHostSaveIds;
static void BuildHostActiveModListLocked(const std::vector<uint64_t>& saveIds, std::vector<uint64_t>& outActiveIds,
                                         uint32_t commonDlcMask, bool dlcMaskActive);

static bool IsWorldLoadPending()
{
    if (Determinism_WorldLoading()) return true;
    BYTE trigger = 0;
    if (g_exeBase && SafeReadPod(g_exeBase + LOAD_TRIGGER_DAT_RVA, &trigger) && trigger != 0) {
        return true;
    }
    return false;
}

static void __fastcall Hook_WorkshopRefresh(void* thisPtr, bool a2, bool skipWip, bool a4)
{
    // Guard against mid-session Steam OnItemInstalled (0x883156) calling RefreshItems
    // while a live co-op world is running (including Waiting Lobby and Host Missing-Mod Modal):
    // freeing SOVIET_WORKSHOP_ITEM* causes UAF on LoadScenarioScripts / runningScripts.bin raw pointers!
    if (!IsWorldLoadPending() && SaveSync_IsWorldLoaded() &&
        (Determinism_IsActive() || SaveSync_GetState() != SESSION_IDLE || ModSync_IsDownloadModalForHost())) {
        Logf("republicmp  MOD_SYNC: blocked mid-session SOVIET_WORKSHOP_MANAGER::RefreshItems while world is active");
        DiagLog_Printf("MOD_SYNC", "Blocked mid-session RefreshItems while world is active (prevents script UAF)");
        return;
    }

    if (!g_inWorkshopRefreshHook && IsWorldLoadPending()) {
        g_inWorkshopRefreshHook = true;
        // Arm Co-op config.ini Workshop override BEFORE o_workshopRefresh (0x88258E/0x8829BF)
        // and InitGameWorld (0x2AA161..0x2AAAD8), both of which read those keys before HookedLoadWorld.
        Determinism_BeginCoopWorkshopConfigOverrideForLoad(g_exeBase, Determinism_IsCoopWorldLoadPending());
        g_pendingJointBboxSanitizePostLoad.store(true, std::memory_order_release);
        ModSync_SanitizeEarlyStartYearOnSaveLoad(g_exeBase);
        SyncEngineDlcMaskFromSession();
        TwoStates_BeforeAnyWorldLoad();
        g_inWorkshopRefreshHook = false;
    }

    const uint64_t prevSelectedId = CaptureAndClearSelectedWorkshopItemId(g_exeBase);

    LockMods();
    // Restore any hidden tail items BEFORE o_workshopRefresh runs so the engine
    // frees 100% of previously allocated SOVIET_WORKSHOP_ITEM* objects without leaking.
    SafeRestoreWorkshopMgr(thisPtr, &g_hiddenTailCount);
    UnlockMods();

    if (o_workshopRefresh) {
        o_workshopRefresh(thisPtr, a2, skipWip, a4);
    }

    LockMods();
    g_pendingMgrAction = MGR_ACTION_NONE;
    UpdatePendingMainThreadWorkLocked();
    CatalogFromEngineManagerLocked(thisPtr, true);
    if (g_rebuildHostActiveOnRefresh) {
        g_rebuildHostActiveOnRefresh = false;
        BuildHostActiveModListLocked(g_pendingHostSaveIds, g_sessionAllowedIds,
                                     g_lastAppliedDlcCommonMask, g_sessionDlcMaskApplied);
        g_pendingHostSaveIds.clear();
    }

    if (g_sessionFilterActive) {
        ApplySessionWorkshopFilterAndLogLocked(thisPtr);
    }
    RebindOrClearSelectedWorkshopItemLocked(g_exeBase, thisPtr, prevSelectedId, false);
    UnlockMods();
}

void ModSync_InvokeWorkshopRefreshForTest(void* mgrPtr, void (__fastcall* mockRefresh)(void*, bool, bool, bool))
{
    Fn_WorkshopRefresh prev = o_workshopRefresh;
    o_workshopRefresh = mockRefresh;
    Hook_WorkshopRefresh(mgrPtr, false, false, false);
    o_workshopRefresh = prev;
}

// ---------------------------------------------------------------------------
// Catalog & Settings
// ---------------------------------------------------------------------------

static bool CatalogContainsModLocked(uint64_t id)
{
    for (const auto& m : g_mods) {
        if (m.id == id) return true;
    }
    return false;
}

static void ScanSubscribedUgcModsLocked()
{
    if (!ModSync_IsSteamUgcOnline() || !VerifySteamUgcActiveLocked() ||
        !pUGC_GetNumSubscribedItems || !pUGC_GetSubscribedItems) {
        return;
    }

    uint32_t numSub = pUGC_GetNumSubscribedItems(s_pSteamUGC);
    if (numSub == 0 || numSub >= 8192) return;

    std::vector<uint64_t> ids(numSub);
    uint32_t got = pUGC_GetSubscribedItems(s_pSteamUGC, ids.data(), numSub);
    for (uint32_t i = 0; i < got; ++i) {
        uint64_t id = ids[i];
        if (!IsValidWorkshopModId(id) || CatalogContainsModLocked(id)) continue;

        uint64_t sz = 0;
        uint32_t ts = 0;
        char folder[MAX_PATH] = {};
        if (pUGC_GetItemInstallInfo(s_pSteamUGC, id, &sz, folder, sizeof(folder), &ts) && folder[0]) {
            char cfgPath[MAX_PATH];
            _snprintf_s(cfgPath, sizeof(cfgPath), _TRUNCATE, "%s\\workshopconfig.ini", folder);
            if (GetFileAttributesA(cfgPath) == INVALID_FILE_ATTRIBUTES) continue;
            LocalModEntry e = {};
            e.id = id;
            e.isWip = false;
            e.isDisabled = false;
            e.fromEngineMgr = false;
            e.itemType = WORKSHOP_ITEMTYPE_UNKNOWN;
            _snprintf_s(e.title, sizeof(e.title), _TRUNCATE, "Workshop #%llu", (unsigned long long)id);
            strncpy_s(e.folderPath, sizeof(e.folderPath), folder, _TRUNCATE);
            ReadWorkshopConfigBasic(cfgPath, e.title, sizeof(e.title), &e.itemType);
            g_mods.push_back(e);
        }
    }
}

static void ScanWorkshopFolderIntoCatalogLocked(const std::filesystem::path& folderRoot, bool isWip)
{
    std::error_code ec;
    if (!std::filesystem::exists(folderRoot, ec) || !std::filesystem::is_directory(folderRoot, ec)) return;

    for (const auto& entry : std::filesystem::directory_iterator(folderRoot, ec)) {
        if (!entry.is_directory(ec)) continue;
        std::string folderName = entry.path().filename().string();
        if (folderName.empty()) continue;
        bool allDigits = true;
        for (unsigned char ch : folderName) {
            if (ch < '0' || ch > '9') {
                allDigits = false;
                break;
            }
        }
        if (!allDigits) continue;
        char* endPtr = nullptr;
        errno = 0;
        uint64_t id = _strtoui64(folderName.c_str(), &endPtr, 10);
        if (errno == ERANGE || !endPtr || *endPtr != '\0') continue;
        if (!IsValidWorkshopModId(id) || CatalogContainsModLocked(id)) continue;

        std::filesystem::path cfgFs = entry.path() / "workshopconfig.ini";
        if (!std::filesystem::is_regular_file(cfgFs, ec)) continue;

        LocalModEntry e = {};
        e.id = id;
        e.isWip = isWip;
        e.isDisabled = false;
        e.fromEngineMgr = false;
        e.itemType = WORKSHOP_ITEMTYPE_UNKNOWN;
        _snprintf_s(e.title, sizeof(e.title), _TRUNCATE, isWip ? "WIP #%llu" : "Workshop #%llu",
                    (unsigned long long)id);
        strncpy_s(e.folderPath, sizeof(e.folderPath), entry.path().string().c_str(), _TRUNCATE);
        ReadWorkshopConfigBasic(cfgFs.string().c_str(), e.title, sizeof(e.title), &e.itemType);
        g_mods.push_back(e);
    }
}

static INIT_ONCE g_blockedPluginLogLockOnce = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_blockedPluginLogLock;
static std::vector<std::string> g_loggedBlockedPluginEvents;
static constexpr size_t kMaxLoggedBlockedPluginEvents = 32;

static void ResetBlockedPluginLogCache()
{
    TsmScopedCsLock lock(&g_blockedPluginLogLockOnce, &g_blockedPluginLogLock);
    g_loggedBlockedPluginEvents.clear();
}

static void LogBlockedModSyncPluginOnce(const char* stage, const char* id)
{
    if (!stage || !stage[0] || !id || !id[0]) return;
    const std::string key = std::string(stage) + ":" + id;
    bool shouldLog = false;
    {
        TsmScopedCsLock lock(&g_blockedPluginLogLockOnce, &g_blockedPluginLogLock);
        if (g_loggedBlockedPluginEvents.size() < kMaxLoggedBlockedPluginEvents) {
            bool seen = false;
            for (const auto& existing : g_loggedBlockedPluginEvents) {
                if (_stricmp(existing.c_str(), key.c_str()) == 0) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                g_loggedBlockedPluginEvents.push_back(key);
                shouldLog = true;
            }
        }
    }
    if (shouldLog) {
        DiagLog_Printf("MOD_SYNC", "Filtered conflicting plugin '%s' (stage=%s)", id, stage);
    }
}

static void LogBlockedModSyncPluginList(const char* stage, const std::vector<std::string>& ids)
{
    for (const auto& id : ids) {
        LogBlockedModSyncPluginOnce(stage, id.c_str());
    }
}

static void ModSync_RefreshCatalogInternal(bool allowEngineMgr)
{
    LockMods();

    char rootDir[MAX_PATH] = {};
    GetExeRootDir(rootDir, sizeof(rootDir));

    // 1. Scan latest Co-op save for UI preview counter (never used as fallback for New Game!)
    g_lastSaveUsedIds.clear();
    if (rootDir[0]) {
        char lastName[128] = {};
        if (TwoStates_GetLatestCoopSaveName(lastName, sizeof(lastName)) && lastName[0]) {
            const bool bankMounted = TwoStates_IsCoopBankMounted();
            char candidate[MAX_PATH] = {};
            if (bankMounted) {
                _snprintf_s(candidate, sizeof(candidate), _TRUNCATE, "%s\\media_soviet\\save\\%s", rootDir, lastName);
                if (GetFileAttributesA(candidate) == INVALID_FILE_ATTRIBUTES) {
                    _snprintf_s(candidate, sizeof(candidate), _TRUNCATE, "%s\\media_soviet\\save_coop\\%s", rootDir, lastName);
                }
            } else {
                _snprintf_s(candidate, sizeof(candidate), _TRUNCATE, "%s\\media_soviet\\save_coop\\%s", rootDir, lastName);
                if (GetFileAttributesA(candidate) == INVALID_FILE_ATTRIBUTES) {
                    _snprintf_s(candidate, sizeof(candidate), _TRUNCATE, "%s\\media_soviet\\save\\%s", rootDir, lastName);
                }
            }
            if (GetFileAttributesA(candidate) != INVALID_FILE_ATTRIBUTES) {
                InspectSaveModsInternal(candidate, g_lastSaveUsedIds);
            }
        }
    }

    // 2. Refresh Workshop catalog.
    // SOVIET_WORKSHOP_MANAGER is authoritative when observed; when allowEngineMgr=false
    // (background handshake thread), NEVER wipe already-cataloged engine items!
    const bool ugcOnline = ModSync_IsSteamUgcOnline();
    if (allowEngineMgr) {
        g_mods.clear();
        if (void* mgrPtr = SafeGetEngineWorkshopMgr()) {
            SafeRestoreWorkshopMgr(mgrPtr, &g_hiddenTailCount);
            CatalogFromEngineManagerLocked(mgrPtr, false);
            if (g_sessionFilterActive) {
                ApplySessionWorkshopFilterAndLogLocked(mgrPtr);
            }
            g_pendingMgrAction = MGR_ACTION_NONE;
            UpdatePendingMainThreadWorkLocked();
        } else {
            g_engineMgrSeen = false;
        }
    } else if (!g_engineMgrSeen) {
        // Keep test-injected catalog entries only when neither engine nor disk/Steam is replacing;
        // rebuild non-engine catalog from SteamUGC / disk.
        g_mods.clear();
    }

    if (!g_engineMgrSeen) {
        if (ugcOnline) {
            // Online: only real Steam-subscribed items + engine workshop_subscribed folder;
            // NEVER dump orphaned ../../workshop/content/784150 or workshop_wip into Host manifest!
            ScanSubscribedUgcModsLocked();
            if (rootDir[0]) {
                std::filesystem::path rootPath(rootDir);
                ScanWorkshopFolderIntoCatalogLocked(rootPath / "media_soviet" / "workshop_subscribed", false);
            }
        } else if (rootDir[0]) {
            // Offline Steam-free LAN: scan local engine & Steam content folders.
            std::filesystem::path rootPath(rootDir);
            ScanWorkshopFolderIntoCatalogLocked(rootPath / "media_soviet" / "workshop_subscribed", false);
            ScanWorkshopFolderIntoCatalogLocked(rootPath / "media_soviet" / "workshop", false);
            ScanWorkshopFolderIntoCatalogLocked(
                (rootPath / ".." / ".." / "workshop" / "content" / "784150").lexically_normal(), false);
            ScanWorkshopFolderIntoCatalogLocked(rootPath / "media_soviet" / "workshop_wip", true);
        }
    }

    // 3. Refresh TesmioLoader plugins (preferring TSM_SERVICE_PLUGINS_V2 with v1 + SHA-256 fallback)
    g_plugins.clear();
    std::vector<std::string> filteredCatalogIds;
    EnsurePluginManagerServices();
    char pluginDir[MAX_PATH] = {};
    ResolvePluginDllDir(nullptr, pluginDir, sizeof(pluginDir));

    if (g_pluginMgrV2) {
        const int n = g_pluginMgrV2->count();
        for (int i = 0; i < n; ++i) {
            TsmPluginExtInfo ext = {};
            ext.structSize = sizeof(ext);
            if (!g_pluginMgrV2->getExtInfo(i, &ext) || !ext.id[0]) continue;
            if (PluginConflict_IsBlockedPluginId(ext.id)) {
                filteredCatalogIds.emplace_back(ext.id);
                continue;
            }
            if (_stricmp(ext.id, "RepublicMP") == 0) continue;
            InternalPluginEntry pe = {};
            strncpy_s(pe.id, sizeof(pe.id), ext.id, _TRUNCATE);
            strncpy_s(pe.file, sizeof(pe.file), ext.file, _TRUNCATE);
            strncpy_s(pe.iniPath, sizeof(pe.iniPath), ext.iniPath, _TRUNCATE);
            memcpy(pe.dllSha256, ext.dllSha256, sizeof(pe.dllSha256));
            pe.apiVersion = ext.apiVersion ? ext.apiVersion : TSM_API_VERSION;
            pe.riskFlags = ext.riskFlags;
            pe.hasValidSig = (ext.hasValidSig != 0);
            pe.localEnabled = (ext.localEnabled != 0);
            pe.effectiveEnabled = (ext.effectiveEnabled != 0);
            g_plugins.push_back(pe);
        }
    } else if (g_pluginMgr) {
        const int n = g_pluginMgr->count();
        for (int i = 0; i < n; ++i) {
            char rawId[64] = {};
            char rawIni[260] = {};
            int locEn = 0, effEn = 0;
            if (!g_pluginMgr->getInfo(i, rawId, sizeof(rawId), rawIni, sizeof(rawIni), &locEn, &effEn) || !rawId[0]) {
                continue;
            }
            if (PluginConflict_IsBlockedPluginId(rawId)) {
                filteredCatalogIds.emplace_back(rawId);
                continue;
            }
            if (_stricmp(rawId, "RepublicMP") == 0) continue;
            InternalPluginEntry pe = {};
            strncpy_s(pe.id, sizeof(pe.id), rawId, _TRUNCATE);
            _snprintf_s(pe.file, sizeof(pe.file), _TRUNCATE, "%s.dll", pe.id);
            strncpy_s(pe.iniPath, sizeof(pe.iniPath), rawIni, _TRUNCATE);
            std::filesystem::path foundDll;
            if (FindPluginFileAcrossRoots(nullptr, pe.file, &foundDll)) {
                (void)TsmCrypto_Sha256FileA(foundDll.string().c_str(), pe.dllSha256);
            } else if (pluginDir[0]) {
                char dllPath[MAX_PATH] = {};
                _snprintf_s(dllPath, sizeof(dllPath), _TRUNCATE, "%s\\%s", pluginDir, pe.file);
                (void)TsmCrypto_Sha256FileA(dllPath, pe.dllSha256);
            }
            if (!pe.iniPath[0]) {
                std::filesystem::path foundIni;
                const std::string iniName = std::string(pe.id) + ".ini";
                if (FindPluginFileAcrossRoots(nullptr, iniName.c_str(), &foundIni)) {
                    strncpy_s(pe.iniPath, sizeof(pe.iniPath), foundIni.string().c_str(), _TRUNCATE);
                }
            }
            pe.apiVersion = TSM_API_VERSION;
            pe.localEnabled = (locEn != 0);
            pe.effectiveEnabled = (effEn != 0);
            g_plugins.push_back(pe);
        }
    }

    DiagLog_Printf("MOD_SYNC", "Catalog refreshed (engineAuth=%d, ugcOnline=%d): %zu mod(s), %zu used in latest save",
                   g_engineMgrSeen ? 1 : 0, ugcOnline ? 1 : 0, g_mods.size(), g_lastSaveUsedIds.size());
    UnlockMods();
    LogBlockedModSyncPluginList("catalog", filteredCatalogIds);
}

void ModSync_RefreshCatalog()
{
    ModSync_RefreshCatalogInternal(true);
}

void ModSync_RequestCatalogRefresh()
{
    ModSync_RefreshCatalogInternal(false);
}

void ModSync_Init()
{
    EnsurePluginManagerServices();

    if (g_exeBase && !o_workshopRefresh) {
        BYTE* target = g_exeBase + RVA_WORKSHOP_REFRESH;
        if (InstallInlineHook(target, (void*)&Hook_WorkshopRefresh, (void**)&o_workshopRefresh,
                              kRefreshPrologue, sizeof(kRefreshPrologue), "ModSync_WorkshopRefresh")) {
            Logf("republicmp  MOD_SYNC: hooked SOVIET_WORKSHOP_MANAGER::RefreshItems at RVA 0x%X",
                 RVA_WORKSHOP_REFRESH);
        }
    }
}

static bool IsValidPackModeValue(int mode)
{
    return mode == (int)MOD_PACK_HOST_ONLY ||
           mode == (int)MOD_PACK_SAVE_ONLY ||
           mode == (int)MOD_PACK_VANILLA_ONLY;
}

uint32_t ModSync_EncodeWirePackMode(ModPackMode mode, uint32_t hostDlcMask)
{
    const uint32_t cleanMode = IsValidPackModeValue(static_cast<int>(mode))
        ? static_cast<uint32_t>(mode)
        : static_cast<uint32_t>(MOD_PACK_HOST_ONLY);
    const uint32_t cleanHostDlc = (hostDlcMask & MODSYNC_WIRE_HOST_DLC_VALUE_MASK);
    return cleanMode |
           (cleanHostDlc << MODSYNC_WIRE_HOST_DLC_SHIFT) |
           MODSYNC_WIRE_PACKMODE_HAS_HOST_DLC;
}

ModPackMode ModSync_DecodeWirePackMode(uint32_t wirePackMode, uint32_t* outHostDlcMask,
                                       bool* outHasHostDlcMask)
{
    const bool hasHostDlc = (wirePackMode & MODSYNC_WIRE_PACKMODE_HAS_HOST_DLC) != 0u;
    if (outHasHostDlcMask) *outHasHostDlcMask = hasHostDlc;
    if (outHostDlcMask) {
        *outHostDlcMask = hasHostDlc
            ? ((wirePackMode >> MODSYNC_WIRE_HOST_DLC_SHIFT) & MODSYNC_WIRE_HOST_DLC_VALUE_MASK)
            : 0u;
    }
    const int rawMode = static_cast<int>(wirePackMode & MODSYNC_WIRE_PACKMODE_MASK);
    return IsValidPackModeValue(rawMode) ? static_cast<ModPackMode>(rawMode) : MOD_PACK_HOST_ONLY;
}

ModPackMode ModSync_GetPackMode()
{
    LockMods();
    ModPackMode mode = (g_sessionFilterActive && g_hasSessionPackMode) ? g_sessionPackMode : g_packMode;
    UnlockMods();
    return mode;
}

void ModSync_SetPackMode(ModPackMode mode)
{
    if (!IsValidPackModeValue((int)mode)) mode = MOD_PACK_HOST_ONLY;
    LockMods();
    g_packMode = mode;
    g_hasSessionPackMode = false;
    UnlockMods();
    DiagLog_Printf("MOD_SYNC", "Server ModPackMode changed to %d", (int)mode);
    TwoStates_SaveSettings();
}

void ModSync_CyclePackMode()
{
    LockMods();
    ModPackMode next = MOD_PACK_HOST_ONLY;
    if (g_packMode == MOD_PACK_HOST_ONLY) next = MOD_PACK_SAVE_ONLY;
    else if (g_packMode == MOD_PACK_SAVE_ONLY) next = MOD_PACK_VANILLA_ONLY;
    else next = MOD_PACK_HOST_ONLY;
    UnlockMods();
    ModSync_SetPackMode(next);
}

int ModSync_GetModCount()
{
    LockMods();
    int n = (int)g_mods.size();
    UnlockMods();
    return n;
}

int ModSync_GetActiveServerModCount()
{
    std::vector<uint64_t> liveWorldIds;
    bool useLiveWorld = false;
    if (SaveSync_GetState() == SESSION_IDLE && SaveSync_IsWorldLoaded() &&
        ModSync_GetPackMode() == MOD_PACK_SAVE_ONLY) {
        InspectLiveWorldModsInternal(liveWorldIds);
        useLiveWorld = true;
    }

    LockMods();
    int count = 0;
    if (g_sessionFilterActive) {
        count = (int)g_sessionAllowedIds.size();
    } else if (g_packMode == MOD_PACK_VANILLA_ONLY) {
        count = 0;
    } else {
        const std::vector<uint64_t>& saveRef =
            (useLiveWorld && g_packMode == MOD_PACK_SAVE_ONLY) ? liveWorldIds : g_lastSaveUsedIds;
        std::vector<uint64_t> activeIds;
        BuildHostActiveModListLocked(saveRef, activeIds, 0xFFFFFFFFu, false);
        count = (int)activeIds.size();
    }
    UnlockMods();
    return count;
}

void ModSync_LoadSettingsFromIni(const char* iniPath)
{
    if (!iniPath || !iniPath[0]) return;
    LockMods();
    int mode = GetPrivateProfileIntA("mods", "auto_sync_mode", (int)MOD_PACK_HOST_ONLY, iniPath);
    char envPack[16] = {};
    DWORD envLen = GetEnvironmentVariableA("REPUBLICMP_AUTO_PACK_MODE", envPack, sizeof(envPack));
    bool envOverride = false;
    if (envLen == 1u && envPack[0] >= '0' && envPack[0] <= '2') {
        mode = envPack[0] - '0';
        envOverride = true;
    }
    if (!IsValidPackModeValue(mode)) mode = (int)MOD_PACK_HOST_ONLY;
    g_packMode = (ModPackMode)mode;
    DiagLog_Printf("MOD_SYNC", "Loaded settings from [%s]: auto_sync_mode=%d%s",
                   iniPath, (int)g_packMode, envOverride ? " (env REPUBLICMP_AUTO_PACK_MODE)" : "");
    UnlockMods();
}

void ModSync_SaveSettingsToIni(const char* iniPath)
{
    if (!iniPath || !iniPath[0]) return;
    LockMods();
    char buf[32];
    _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%d", (int)g_packMode);
    WritePrivateProfileStringA("mods", "auto_sync_mode", buf, iniPath);
    UnlockMods();
}

// ---------------------------------------------------------------------------
// Wire Protocol for Bidirectional Auto-Sync Handshake (RPMPMOD4, see mod_sync.h)
// ---------------------------------------------------------------------------

static bool TryCopyPathChecked(const std::string& src, char* outPath, size_t outPathCap)
{
    if (!outPath || outPathCap == 0 || src.empty() || src.size() >= outPathCap) {
        return false;
    }
    memcpy(outPath, src.c_str(), src.size() + 1);
    return true;
}

bool ModSync_IsUgcStateInstalledAndCurrent(uint32_t ugcItemState)
{
    return (ugcItemState & k_EItemStateSubscribed) != 0 &&
           (ugcItemState & k_EItemStateInstalled) != 0 &&
           (ugcItemState & k_EItemStateNeedsUpdate) == 0;
}

static bool IsUgcItemNeedsUpdateSafe(uint64_t workshopId)
{
    LockMods();
    bool needsUpdate = false;
    if (VerifySteamUgcActiveLocked()) {
        uint32_t st = pUGC_GetItemState(s_pSteamUGC, workshopId);
        needsUpdate = (st & k_EItemStateNeedsUpdate) != 0;
    }
    UnlockMods();
    return needsUpdate;
}

static bool TryFindUgcInstallFolder(uint64_t workshopId, char* outPath, size_t outPathCap)
{
    LockMods();
    if (!InitSteamUGC() || !VerifySteamUgcActiveLocked()) {
        UnlockMods();
        return false;
    }
    uint32_t st = pUGC_GetItemState(s_pSteamUGC, workshopId);
    if (!ModSync_IsUgcStateInstalledAndCurrent(st)) {
        UnlockMods();
        return false;
    }

    uint64_t sz = 0;
    uint32_t ts = 0;
    char folder[MAX_PATH] = {};
    bool gotInfo = pUGC_GetItemInstallInfo(s_pSteamUGC, workshopId, &sz, folder, sizeof(folder), &ts) && folder[0];
    UnlockMods();
    if (!gotInfo) {
        return false;
    }
    std::filesystem::path dirPath(folder);
    if (!IsRegularFile(dirPath / "workshopconfig.ini")) return false;
    return TryCopyPathChecked(folder, outPath, outPathCap);
}

static bool IsUgcItemInstalledSafe(uint64_t workshopId)
{
    LockMods();
    bool installed = false;
    if (VerifySteamUgcActiveLocked()) {
        uint32_t st = pUGC_GetItemState(s_pSteamUGC, workshopId);
        installed = ModSync_IsUgcStateInstalledAndCurrent(st);
    }
    UnlockMods();
    return installed;
}

static bool HasEngineSubscribedFolder(uint64_t workshopId)
{
    if (workshopId == 0) return false;
    char rootDir[MAX_PATH] = {};
    if (!GetExeRootDir(rootDir, sizeof(rootDir)) || !rootDir[0]) return false;
    char idStr[32] = {};
    _snprintf_s(idStr, sizeof(idStr), _TRUNCATE, "%llu", (unsigned long long)workshopId);
    std::filesystem::path subDir = std::filesystem::path(rootDir) / "media_soviet" / "workshop_subscribed" / idStr;
    return IsRegularFile(subDir / "workshopconfig.ini");
}

static bool FindLocalModFolderAtRootEx(uint64_t workshopId, const char* exeDir, bool ugcOnline,
                                        char* outPath, size_t outPathCap, bool* isWipOut)
{
    if (outPath && outPathCap > 0) outPath[0] = '\0';
    if (isWipOut) *isWipOut = false;
    if (workshopId == 0 || !outPath || outPathCap == 0) return false;

    std::filesystem::path rootPath;
    char idStr[32] = {};
    bool hasRoot = false;
    if (exeDir && exeDir[0]) {
        std::string cleanRoot(exeDir);
        while (!cleanRoot.empty() && (cleanRoot.back() == '\\' || cleanRoot.back() == '/')) {
            if (cleanRoot.size() == 3 && cleanRoot[1] == ':') break;
            cleanRoot.pop_back();
        }
        if (!cleanRoot.empty()) {
            rootPath = std::filesystem::path(cleanRoot);
            _snprintf_s(idStr, sizeof(idStr), _TRUNCATE, "%llu", (unsigned long long)workshopId);
            hasRoot = true;
        }
    }

    auto tryDir = [&](const std::filesystem::path& dir, bool isWip) -> bool {
        if (IsRegularFile(dir / "workshopconfig.ini")) {
            if (!TryCopyPathChecked(dir.string(), outPath, outPathCap)) {
                return false;
            }
            if (isWipOut) *isWipOut = isWip;
            return true;
        }
        return false;
    };

    // Always prefer non-WIP subscribed/installed sources over media_soviet/workshop_wip!
    if (hasRoot) {
        if (tryDir(rootPath / "media_soviet" / "workshop_subscribed" / idStr, false)) return true;
        if (tryDir(rootPath / "media_soviet" / "workshop" / idStr, false)) return true;
    }
    if (ugcOnline && TryFindUgcInstallFolder(workshopId, outPath, outPathCap)) {
        if (isWipOut) *isWipOut = false;
        return true;
    }
    if (hasRoot) {
        if (tryDir((rootPath / ".." / ".." / "workshop" / "content" / "784150" / idStr).lexically_normal(), false)) {
            return true;
        }
        if (tryDir(rootPath / "media_soviet" / "workshop_wip" / idStr, true)) return true;
    }
    return false;
}

bool ModSync_FindLocalModFolderAtRoot(uint64_t workshopId, const char* exeDir, bool ugcOnline,
                                      char* outPath, size_t outPathCap)
{
    return FindLocalModFolderAtRootEx(workshopId, exeDir, ugcOnline, outPath, outPathCap, nullptr);
}

bool ModSync_FindLocalModFolder(uint64_t workshopId, char* outPath, size_t outPathCap)
{
    char rootDir[MAX_PATH] = {};
    GetExeRootDir(rootDir, sizeof(rootDir));
    return FindLocalModFolderAtRootEx(workshopId, rootDir[0] ? rootDir : nullptr,
                                       ModSync_IsSteamUgcOnline(), outPath, outPathCap, nullptr);
}

static bool FindLocalModFolder(uint64_t id, char* outFolder, size_t outSize, bool* isWipOut)
{
    char rootDir[MAX_PATH] = {};
    GetExeRootDir(rootDir, sizeof(rootDir));
    return FindLocalModFolderAtRootEx(id, rootDir[0] ? rootDir : nullptr,
                                       ModSync_IsSteamUgcOnline(), outFolder, outSize, isWipOut);
}

static bool IsModDisabledInCatalogLocked(uint64_t id)
{
    for (const auto& m : g_mods) {
        if (m.id == id) return m.isDisabled;
    }
    return false;
}

static bool IsModEligibleForHostManifestLocked(const LocalModEntry& m, uint32_t commonDlcMask, bool dlcMaskActive)
{
    if (m.isWip || m.isDisabled) return false;
    if (m.itemType == WORKSHOP_ITEMTYPE_TEXT || m.itemType == WORKSHOP_ITEMTYPE_LANDSCAPE) return false;
    if (!IsValidWorkshopModId(m.id) || IsRepublicMpSelfId(m.id)) return false;
    if (!SafeIsWorkshopItemAllowedByCommonDlc(g_exeBase, m.id, commonDlcMask, dlcMaskActive)) return false;
    return true;
}

struct PluginOwnedWipItem {
    char     folderName[64];
    char     matchedPluginId[48];
    uint64_t numericId;
    int      itemType;
    char     title[64];
};

static void AppendGenWipNamesIntoPod(AllowedGenWipSnapshotPod* dst,
                                     const AllowedGenWipSnapshotPod& src)
{
    for (int i = 0; i < src.count && i < kMaxAllowedGenWipFolders; ++i) {
        if (!src.names[i][0] || IsLeafInAllowedGenWipPod(src.names[i], dst)) continue;
        if (dst->count >= kMaxAllowedGenWipFolders) break;
        const int slot = dst->count++;
        strncpy_s(dst->names[slot], sizeof(dst->names[slot]), src.names[i], _TRUNCATE);
    }
}

static void RebuildCombinedAllowedGenWipLocked()
{
    AllowedGenWipSnapshotPod merged = {};
    AppendGenWipNamesIntoPod(&merged, g_manualAllowedGeneratedWipSnap);
    AppendGenWipNamesIntoPod(&merged, g_autoPluginGeneratedWipSnap);
    g_allowedGeneratedWipSnap = merged;
}

static void ReplaceAutoAllowedGenWipLocked(const std::vector<std::string>& folderStems)
{
    memset(&g_autoPluginGeneratedWipSnap, 0, sizeof(g_autoPluginGeneratedWipSnap));
    for (const auto& stem : folderStems) {
        if (!ModSync_IsSafePluginId(stem.c_str())) continue;
        if (IsLeafInAllowedGenWipPod(stem.c_str(), &g_autoPluginGeneratedWipSnap)) continue;
        if (g_autoPluginGeneratedWipSnap.count >= kMaxAllowedGenWipFolders) break;
        const int slot = g_autoPluginGeneratedWipSnap.count++;
        strncpy_s(g_autoPluginGeneratedWipSnap.names[slot],
                  sizeof(g_autoPluginGeneratedWipSnap.names[slot]),
                  stem.c_str(), _TRUNCATE);
    }
    RebuildCombinedAllowedGenWipLocked();
}

static bool TryExtractOwnedMarkerStem(const std::string& fileName, char* outStem, size_t outCap)
{
    if (!outStem || outCap == 0) return false;
    outStem[0] = '\0';
    static constexpr size_t kSuffixLen = 6u; // "-owned"
    if (fileName.size() <= kSuffixLen + 1u) return false;
    const size_t suffixPos = fileName.size() - kSuffixLen;
    if (_stricmp(fileName.c_str() + suffixPos, "-owned") != 0) return false;
    const size_t lastDot = fileName.rfind('.', suffixPos);
    if (lastDot == std::string::npos || lastDot + 1u >= suffixPos) return false;
    const size_t stemLen = suffixPos - (lastDot + 1u);
    if (stemLen >= outCap) return false;
    memcpy(outStem, fileName.c_str() + lastDot + 1u, stemLen);
    outStem[stemLen] = '\0';
    return ModSync_IsSafePluginId(outStem);
}

static bool DoesPluginMatchOwnedMarkerStem(const char* pluginId, const char* markerStem)
{
    if (!ModSync_IsSafePluginId(pluginId) || !ModSync_IsSafePluginId(markerStem)) return false;
    if (_stricmp(pluginId, markerStem) == 0) return true;
    const size_t markerLen = strlen(markerStem);
    return markerLen >= 4u && _strnicmp(pluginId, markerStem, markerLen) == 0;
}

static bool TryMatchWipDirToActivePluginsCsv(const std::filesystem::path& wipDir,
                                             const char* activePluginsCsv,
                                             char* outMatchedPlugin, size_t outPluginCap)
{
    if (outMatchedPlugin && outPluginCap > 0) outMatchedPlugin[0] = '\0';
    if (!activePluginsCsv || !activePluginsCsv[0]) return false;
    std::error_code ec;
    for (const auto& fileEntry : std::filesystem::directory_iterator(wipDir, ec)) {
        if (!fileEntry.is_regular_file(ec)) continue;
        char markerStem[48] = {};
        if (!TryExtractOwnedMarkerStem(fileEntry.path().filename().string(), markerStem, sizeof(markerStem))) {
            continue;
        }
        const char* p = activePluginsCsv;
        while (*p) {
            while (*p == ',' || *p == ' ' || *p == '\t') ++p;
            const char* start = p;
            while (*p && *p != ',' && *p != ' ' && *p != '\t') ++p;
            const size_t tokLen = static_cast<size_t>(p - start);
            if (tokLen == 0u || tokLen >= 48u) continue;
            char tok[48] = {};
            memcpy(tok, start, tokLen);
            tok[tokLen] = '\0';
            if (PluginConflict_IsBlockedPluginId(tok) || _stricmp(tok, "RepublicMP") == 0) continue;
            if (DoesPluginMatchOwnedMarkerStem(tok, markerStem)) {
                if (outMatchedPlugin && outPluginCap > 0) {
                    strncpy_s(outMatchedPlugin, outPluginCap, tok, _TRUNCATE);
                }
                return true;
            }
        }
    }
    return false;
}

static uint64_t TryParseAllDigitsModId(const std::string& s)
{
    if (s.empty()) return 0ULL;
    for (unsigned char ch : s) {
        if (ch < '0' || ch > '9') return 0ULL;
    }
    char* endPtr = nullptr;
    errno = 0;
    const uint64_t id = _strtoui64(s.c_str(), &endPtr, 10);
    if (errno == ERANGE || !endPtr || *endPtr != '\0' || !IsValidWorkshopModId(id)) return 0ULL;
    return id;
}

static void DiscoverPluginOwnedWipItemsAtRoot(const char* gameRootDir,
                                              const char* activePluginsCsv,
                                              std::vector<PluginOwnedWipItem>& outItems)
{
    outItems.clear();
    if (!gameRootDir || !gameRootDir[0] || !activePluginsCsv || !activePluginsCsv[0]) return;
    std::error_code ec;
    const std::filesystem::path wipRoot = std::filesystem::path(gameRootDir) / "media_soviet" / "workshop_wip";
    if (!std::filesystem::exists(wipRoot, ec) || !std::filesystem::is_directory(wipRoot, ec)) return;

    for (const auto& entry : std::filesystem::directory_iterator(wipRoot, ec)) {
        if (!entry.is_directory(ec)) continue;
        const std::string folderName = entry.path().filename().string();
        if (folderName.empty() || folderName.size() >= sizeof(PluginOwnedWipItem::folderName) ||
            !ModSync_IsSafePluginId(folderName.c_str())) {
            continue;
        }
        const std::filesystem::path cfgPath = entry.path() / "workshopconfig.ini";
        if (!IsRegularFile(cfgPath)) continue;

        char matchedPlugin[48] = {};
        if (!TryMatchWipDirToActivePluginsCsv(entry.path(), activePluginsCsv, matchedPlugin, sizeof(matchedPlugin))) {
            continue;
        }

        PluginOwnedWipItem item = {};
        strncpy_s(item.folderName, sizeof(item.folderName), folderName.c_str(), _TRUNCATE);
        strncpy_s(item.matchedPluginId, sizeof(item.matchedPluginId), matchedPlugin, _TRUNCATE);
        item.numericId = TryParseAllDigitsModId(folderName);
        item.itemType = WORKSHOP_ITEMTYPE_UNKNOWN;
        _snprintf_s(item.title, sizeof(item.title), _TRUNCATE, "%s WIP (%s)", matchedPlugin, folderName.c_str());
        ReadWorkshopConfigBasic(cfgPath.string().c_str(), item.title, sizeof(item.title), &item.itemType);
        outItems.push_back(item);
    }

    std::sort(outItems.begin(), outItems.end(),
              [](const PluginOwnedWipItem& a, const PluginOwnedWipItem& b) {
                  if (a.numericId != b.numericId) return a.numericId < b.numericId;
                  return _stricmp(a.folderName, b.folderName) < 0;
              });
}

static void BuildEnabledHostPluginsCsvLocked(std::string& outCsv)
{
    outCsv.clear();
    if (g_sessionPluginsOverridden && !g_activeSessionPluginsCsv.empty()) {
        outCsv = g_activeSessionPluginsCsv;
        return;
    }
    for (const auto& pe : g_plugins) {
        const bool enabledNow = g_sessionPluginsOverridden ? pe.effectiveEnabled : pe.localEnabled;
        if (!enabledNow) continue;
        if (PluginConflict_IsBlockedPluginId(pe.id) || _stricmp(pe.id, "RepublicMP") == 0 ||
            !ModSync_IsSafePluginId(pe.id)) {
            continue;
        }
        if (!outCsv.empty()) outCsv += ",";
        outCsv += pe.id;
    }
}

static void BuildHostActiveModListLocked(const std::vector<uint64_t>& saveIds, std::vector<uint64_t>& outActiveIds,
                                         uint32_t commonDlcMask, bool dlcMaskActive)
{
    outActiveIds.clear();
    if (g_packMode == MOD_PACK_VANILLA_ONLY) {
        ReplaceAutoAllowedGenWipLocked({});
        return; // Vanilla: 0 Workshop gameplay mods (only TEXT localization kept by filter)
    }

    for (uint64_t id : saveIds) {
        if (!IsValidWorkshopModId(id) || IsRepublicMpSelfId(id)) continue;
        if (IsModDisabledInCatalogLocked(id)) continue;
        if (!SafeIsWorkshopItemAllowedByCommonDlc(g_exeBase, id, commonDlcMask, dlcMaskActive)) continue;
        if (std::find(outActiveIds.begin(), outActiveIds.end(), id) == outActiveIds.end()) {
            outActiveIds.push_back(id);
        }
    }

    if (g_packMode == MOD_PACK_HOST_ONLY) {
        for (const auto& m : g_mods) {
            if (!IsModEligibleForHostManifestLocked(m, commonDlcMask, dlcMaskActive)) continue;
            if (std::find(outActiveIds.begin(), outActiveIds.end(), m.id) == outActiveIds.end()) {
                outActiveIds.push_back(m.id);
            }
        }
    }

    std::string hostPluginsCsv;
    BuildEnabledHostPluginsCsvLocked(hostPluginsCsv);
    char rootDir[MAX_PATH] = {};
    std::vector<std::string> autoWipStems;
    if (!hostPluginsCsv.empty() && GetExeRootDir(rootDir, sizeof(rootDir)) && rootDir[0]) {
        std::vector<PluginOwnedWipItem> ownedWips;
        DiscoverPluginOwnedWipItemsAtRoot(rootDir, hostPluginsCsv.c_str(), ownedWips);
        for (const auto& w : ownedWips) {
            if (w.numericId != 0 && IsModDisabledInCatalogLocked(w.numericId)) continue;
            if (w.numericId != 0 && !SafeIsWorkshopItemAllowedByCommonDlc(g_exeBase, w.numericId, commonDlcMask, dlcMaskActive)) {
                continue;
            }
            autoWipStems.emplace_back(w.folderName);
            if (w.numericId != 0 && !IsRepublicMpSelfId(w.numericId) &&
                std::find(outActiveIds.begin(), outActiveIds.end(), w.numericId) == outActiveIds.end()) {
                outActiveIds.push_back(w.numericId);
            }
        }
    }
    ReplaceAutoAllowedGenWipLocked(autoWipStems);
    std::sort(outActiveIds.begin(), outActiveIds.end());
}

void ModSync_ResetCatalogForTest()
{
    g_steamApiShutDown.store(false, std::memory_order_release);
    ResetBlockedPluginLogCache();
    LockMods();
    g_mods.clear();
    g_lastSaveUsedIds.clear();
    g_engineMgrSeen = false;
    UnlockMods();
}

void ModSync_InjectCatalogModForTest(uint64_t id, bool isWip, bool isDisabled, int itemType, const char* title)
{
    LockMods();
    LocalModEntry e = {};
    e.id = id;
    e.isWip = isWip;
    e.isDisabled = isDisabled;
    e.fromEngineMgr = true;
    e.itemType = itemType;
    strncpy_s(e.title, sizeof(e.title), title ? title : "", _TRUNCATE);
    g_mods.push_back(e);
    g_engineMgrSeen = true;
    UnlockMods();
}

int ModSync_BuildHostActiveModIdsForTest(const uint64_t* saveIds, int saveCount, uint64_t* outIds, int maxOut)
{
    std::vector<uint64_t> inSave;
    if (saveIds && saveCount > 0) {
        inSave.assign(saveIds, saveIds + saveCount);
    }
    std::vector<uint64_t> active;
    LockMods();
    BuildHostActiveModListLocked(inSave, active, 0xFFFFFFFFu, false);
    UnlockMods();
    int n = 0;
    if (outIds && maxOut > 0) {
        for (uint64_t id : active) {
            if (n >= maxOut) break;
            outIds[n++] = id;
        }
    }
    return (int)active.size();
}

// ---------------------------------------------------------------------------
// Non-Blocking Batch Workshop Download Consent, Tracking, Stall Detection & Restart
// ---------------------------------------------------------------------------

struct DownloadItemTracker {
    uint64_t  id;
    char      title[64];
    bool      installed;
    bool      failed;
    char      failReason[96];
    uint64_t  bytesDownloaded;
    uint64_t  bytesTotal;
    ULONGLONG lastProgressTickMs;
};

static constexpr ULONGLONG kDownloadTickIntervalMs = 250ULL;   // 4 Hz max IPC poll rate
static constexpr ULONGLONG kDownloadStallTimeoutMs = 20000ULL; // 20s stall/unavailable timeout

static std::vector<DownloadItemTracker> g_downloadItems;
static std::vector<WireModEntry>        g_pendingConsentMods;
static volatile bool g_downloadActive = false;
static volatile bool g_awaitingDownloadConsent = false;
static volatile bool g_downloadAllCompleted = false;
static volatile bool g_downloadHasFailures = false;
static int           g_pendingConsentUnavailable = 0;
static ULONGLONG     g_lastDownloadTickMs = 0;
static volatile bool g_restartRequiredAfterModDownload = false;
static volatile bool g_downloadModalForHost = false;
static bool          g_testForceOnlineMissingConsent = false;
static std::atomic<bool> g_restartRequested{false};
static std::atomic<bool> g_restartExecuting{false};

static bool IsEffectiveUgcOnline()
{
    return g_testForceOnlineMissingConsent || ModSync_IsSteamUgcOnline();
}

static void FormatConsentPreviewLocked(char* outBuf, size_t outCap)
{
    if (!outBuf || outCap == 0) return;
    outBuf[0] = '\0';
    const size_t limit = g_pendingConsentMods.size() < 6 ? g_pendingConsentMods.size() : 6;
    for (size_t i = 0; i < limit; ++i) {
        const auto& wm = g_pendingConsentMods[i];
        char line[96] = {};
        _snprintf_s(line, sizeof(line), _TRUNCATE, "%s• %.63s (#%llu)",
                    i > 0 ? "\n" : "",
                    wm.title[0] ? wm.title : "Workshop Mod",
                    (unsigned long long)wm.id);
        strncat_s(outBuf, outCap, line, _TRUNCATE);
    }
    if (g_pendingConsentMods.size() > limit) {
        char more[64] = {};
        _snprintf_s(more, sizeof(more), _TRUNCATE, "\n... (+%zu)",
                    g_pendingConsentMods.size() - limit);
        strncat_s(outBuf, outCap, more, _TRUNCATE);
    }
}

static void FormatFailedListLocked(char* outBuf, size_t outCap)
{
    if (!outBuf || outCap == 0) return;
    outBuf[0] = '\0';
    int shown = 0;
    int totalFailed = 0;
    for (const auto& item : g_downloadItems) {
        if (!item.failed) continue;
        ++totalFailed;
        if (shown < 5) {
            char line[144] = {};
            _snprintf_s(line, sizeof(line), _TRUNCATE, "%s• %.63s (#%llu)",
                        shown > 0 ? "\n" : "",
                        item.title[0] ? item.title : "Workshop Mod",
                        (unsigned long long)item.id);
            strncat_s(outBuf, outCap, line, _TRUNCATE);
            ++shown;
        }
    }
    if (totalFailed > shown) {
        char more[48] = {};
        _snprintf_s(more, sizeof(more), _TRUNCATE, "\n... (+%d)", totalFailed - shown);
        strncat_s(outBuf, outCap, more, _TRUNCATE);
    }
}

static void ModSync_QueueDownloadConsent(const std::vector<WireModEntry>& missingMods, int unavailableCount,
                                         bool forHost = false)
{
    LockMods();
    g_downloadItems.clear();
    g_pendingConsentMods.clear();
    for (WireModEntry wm : missingMods) {
        wm.title[sizeof(wm.title) - 1] = '\0';
        if (wm.isWip != 0 || !IsValidWorkshopModId(wm.id) || IsRepublicMpSelfId(wm.id)) continue;
        g_pendingConsentMods.push_back(wm);
    }
    g_pendingConsentUnavailable = unavailableCount;
    g_downloadAllCompleted = false;
    g_downloadHasFailures = false;
    g_lastDownloadTickMs = 0;
    g_awaitingDownloadConsent = !g_pendingConsentMods.empty();
    g_downloadActive = !g_pendingConsentMods.empty();
    g_downloadModalForHost = (forHost && g_awaitingDownloadConsent);
    if (g_awaitingDownloadConsent) {
        DiagLog_Printf("MOD_SYNC", "Queued %s download consent modal for %zu missing mod(s) (unavailable=%d)",
                       forHost ? "Host" : "Client", g_pendingConsentMods.size(), unavailableCount);
    }
    UnlockMods();
}

static bool ClearDownloadModalStateLocked(bool clearPendingMods, bool resetLastTick);
static void FinalizeHostModalAbandon(bool wasForHost);

static void ModSync_StartBatchDownload(const std::vector<WireModEntry>& missingMods)
{
    LockMods();
    g_downloadItems.clear();
    g_pendingConsentMods.clear();
    g_awaitingDownloadConsent = false;
    g_downloadHasFailures = false;
    g_lastDownloadTickMs = 0;
    if (missingMods.empty() || !ModSync_IsSteamUgcOnline() || !VerifySteamUgcActiveLocked() || !pUGC_DownloadItem) {
        const bool wasForHost = ClearDownloadModalStateLocked(true, false);
        if (!missingMods.empty()) {
            SetOfflineWarningLocked("Steam Workshop offline: batch mod download skipped");
            DiagLog_Printf("MOD_SYNC", "StartBatchDownload skipped (%zu mod(s)): Steam Workshop offline",
                           missingMods.size());
        }
        UnlockMods();
        FinalizeHostModalAbandon(wasForHost);
        return;
    }

    const ULONGLONG nowMs = GetTickCount64();
    g_downloadItems.reserve(missingMods.size());
    int immediateFailCount = 0;

    for (const auto& wm : missingMods) {
        if (wm.isWip != 0 || !IsValidWorkshopModId(wm.id) || IsRepublicMpSelfId(wm.id)) continue;

        uint64_t subCall = 1ULL;
        if (pUGC_SubscribeItem) {
            subCall = pUGC_SubscribeItem(s_pSteamUGC, wm.id);
        }
        const bool dlStarted = pUGC_DownloadItem(s_pSteamUGC, wm.id, true);

        DownloadItemTracker tracker = {};
        tracker.id = wm.id;
        tracker.installed = false;
        tracker.lastProgressTickMs = nowMs;
        strncpy_s(tracker.title, sizeof(tracker.title), wm.title[0] ? wm.title : "Workshop Mod", _TRUNCATE);
        if (!dlStarted || subCall == 0ULL) {
            tracker.failed = true;
            strncpy_s(tracker.failReason, sizeof(tracker.failReason),
                      "Steam rejected download (private/deleted/unavailable)", _TRUNCATE);
            ++immediateFailCount;
            DiagLog_Printf("MOD_SYNC", "DownloadItem/SubscribeItem failed for #%llu (%s): sub=%llu dl=%d",
                           (unsigned long long)wm.id, tracker.title, (unsigned long long)subCall, dlStarted ? 1 : 0);
        }
        g_downloadItems.push_back(tracker);
    }

    g_downloadActive = !g_downloadItems.empty();
    g_downloadAllCompleted = g_downloadItems.empty();
    g_downloadHasFailures = (immediateFailCount > 0 && immediateFailCount >= (int)g_downloadItems.size());
    DiagLog_Printf("MOD_SYNC", "Started batch Steam UGC download: %zu item(s), immediateFail=%d",
                   g_downloadItems.size(), immediateFailCount);
    UnlockMods();
}

bool ModSync_IsAwaitingDownloadConsent()
{
    return g_awaitingDownloadConsent;
}

void ModSync_ConfirmPendingDownload()
{
    std::vector<WireModEntry> toDownload;
    LockMods();
    if (!g_awaitingDownloadConsent || g_pendingConsentMods.empty()) {
        g_awaitingDownloadConsent = false;
        UnlockMods();
        return;
    }
    toDownload.swap(g_pendingConsentMods);
    g_awaitingDownloadConsent = false;
    UnlockMods();

    ModSync_StartBatchDownload(toDownload);
}

static bool ClearDownloadModalStateLocked(bool clearPendingMods, bool resetLastTick)
{
    const bool wasForHost = g_downloadModalForHost;
    g_awaitingDownloadConsent = false;
    g_downloadActive = false;
    g_downloadAllCompleted = false;
    g_downloadHasFailures = false;
    g_downloadModalForHost = false;
    g_pendingConsentUnavailable = 0;
    if (resetLastTick) {
        g_lastDownloadTickMs = 0;
    }
    g_downloadItems.clear();
    if (clearPendingMods) {
        g_pendingConsentMods.clear();
    }
    return wasForHost;
}

static void FinalizeHostModalAbandon(bool wasForHost)
{
    if (wasForHost && SaveSync_GetState() == SESSION_IDLE) {
        ModSync_EndSession();
        TwoStates_MountSaveBank(false);
    }
}

void ModSync_DeclinePendingDownload()
{
    LockMods();
    const bool wasForHost = ClearDownloadModalStateLocked(true, false);
    DiagLog_Printf("MOD_SYNC", "User declined Steam Workshop mod download consent");
    UnlockMods();
    FinalizeHostModalAbandon(wasForHost);
}

void ModSync_RetryFailedDownloads()
{
    std::vector<WireModEntry> retryList;
    LockMods();
    for (const auto& item : g_downloadItems) {
        if (!item.failed) continue;
        WireModEntry wm = {};
        wm.id = item.id;
        wm.isWip = 0;
        wm.itemType = WORKSHOP_ITEMTYPE_UNKNOWN;
        strncpy_s(wm.title, sizeof(wm.title), item.title, _TRUNCATE);
        retryList.push_back(wm);
    }
    UnlockMods();
    if (!retryList.empty()) {
        ModSync_StartBatchDownload(retryList);
    }
}

bool ModSync_IsRestartRequiredAfterDownload()
{
    return g_restartRequiredAfterModDownload;
}

void ModSync_SetRestartRequiredForTest(bool required)
{
    LockMods();
    g_restartRequiredAfterModDownload = required;
    UnlockMods();
}

bool ModSync_GetDownloadProgress(ModDownloadProgress* outProgress)
{
    if (!outProgress) return false;
    memset(outProgress, 0, sizeof(*outProgress));

    LockMods();
    outProgress->active = g_downloadActive;
    outProgress->awaitingConsent = g_awaitingDownloadConsent;
    outProgress->allCompleted = g_downloadAllCompleted;
    outProgress->hasFailures = g_downloadHasFailures;
    outProgress->unavailableCount = g_pendingConsentUnavailable;

    if (g_awaitingDownloadConsent) {
        outProgress->totalCount = (int)g_pendingConsentMods.size();
        FormatConsentPreviewLocked(outProgress->previewList, sizeof(outProgress->previewList));
        UnlockMods();
        return outProgress->active;
    }

    outProgress->totalCount = (int)g_downloadItems.size();
    int doneCount = 0;
    int failCount = 0;
    uint64_t sumDown = 0;
    uint64_t sumTotal = 0;
    double fracSum = 0.0;
    const DownloadItemTracker* activeCandidate = nullptr;
    const DownloadItemTracker* firstPending = nullptr;

    for (const auto& item : g_downloadItems) {
        if (item.installed) {
            ++doneCount;
            fracSum += 1.0;
            if (item.bytesTotal > 0) {
                sumDown += item.bytesTotal;
                sumTotal += item.bytesTotal;
            }
        } else if (item.failed) {
            ++failCount;
            fracSum += 1.0;
        } else {
            if (!firstPending) firstPending = &item;
            if (!activeCandidate && (item.bytesDownloaded > 0 || item.bytesTotal > 0)) {
                activeCandidate = &item;
            }
            if (item.bytesTotal > 0) {
                const uint64_t clampedDown = (item.bytesDownloaded <= item.bytesTotal)
                                             ? item.bytesDownloaded : item.bytesTotal;
                sumDown += clampedDown;
                sumTotal += item.bytesTotal;
                fracSum += (double)clampedDown / (double)item.bytesTotal;
            }
        }
    }

    const DownloadItemTracker* shown = activeCandidate ? activeCandidate : firstPending;
    if (shown) {
        strncpy_s(outProgress->currentTitle, sizeof(outProgress->currentTitle), shown->title, _TRUNCATE);
        outProgress->currentBytesDownloaded = shown->bytesDownloaded;
        outProgress->currentBytesTotal = shown->bytesTotal;
    } else if (failCount > 0) {
        strncpy_s(outProgress->currentTitle, sizeof(outProgress->currentTitle), "Some items failed", _TRUNCATE);
    } else {
        strncpy_s(outProgress->currentTitle, sizeof(outProgress->currentTitle), "All items downloaded", _TRUNCATE);
    }

    outProgress->completedCount = doneCount;
    outProgress->failedCount = failCount;
    outProgress->totalBytesDownloaded = sumDown;
    outProgress->totalBytesTotal = (sumTotal >= sumDown) ? sumTotal : sumDown;
    outProgress->aggregateFraction = (outProgress->totalCount > 0)
                                     ? (float)(fracSum / (double)outProgress->totalCount) : 0.0f;
    if (outProgress->aggregateFraction < 0.0f) outProgress->aggregateFraction = 0.0f;
    if (outProgress->aggregateFraction > 1.0f) outProgress->aggregateFraction = 1.0f;
    if (failCount > 0) {
        FormatFailedListLocked(outProgress->failedList, sizeof(outProgress->failedList));
    }

    UnlockMods();
    return outProgress->active;
}

static bool VerifyPendingDownloadedWorkshopPluginDllsLocked(uint64_t workshopId,
                                                            char* outFailReason, size_t failCap);

static bool TickDownloadProgressInternal(ULONGLONG nowMs, bool useMock,
                                         uint32_t (*mockStateFn)(uint64_t),
                                         bool (*mockDlInfoFn)(uint64_t, uint64_t*, uint64_t*))
{
    LockMods();
    if (!g_downloadActive || g_awaitingDownloadConsent || g_downloadAllCompleted || g_downloadHasFailures) {
        UnlockMods();
        return false;
    }
    if (g_lastDownloadTickMs != 0 && nowMs >= g_lastDownloadTickMs &&
        (nowMs - g_lastDownloadTickMs) < kDownloadTickIntervalMs) {
        UnlockMods();
        return false;
    }
    g_lastDownloadTickMs = nowMs;

    if (!useMock && !ModSync_IsSteamUgcOnline()) {
        g_downloadItems.clear();
        g_downloadActive = false;
        g_downloadAllCompleted = false;
        g_downloadHasFailures = false;
        SetOfflineWarningLocked("Steam Workshop went offline during mod download");
        DiagLog_Printf("MOD_SYNC", "TickDownloadProgress aborted: Steam Workshop offline");
        UnlockMods();
        return true;
    }

    std::vector<uint32_t> states(g_downloadItems.size(), 0u);
    bool batchMadeProgress = false;
    int finishedCount = 0;
    int failedCount = 0;
    const int totalCount = (int)g_downloadItems.size();

    for (size_t i = 0; i < g_downloadItems.size(); ++i) {
        auto& item = g_downloadItems[i];
        if (item.installed) {
            ++finishedCount;
            continue;
        }
        if (item.failed) {
            ++failedCount;
            continue;
        }

        uint32_t st = 0u;
        if (useMock) {
            st = mockStateFn ? mockStateFn(item.id) : 0u;
        } else if (VerifySteamUgcActiveLocked()) {
            st = pUGC_GetItemState(s_pSteamUGC, item.id);
        }
        states[i] = st;

        const bool activeTransfer = (st & (k_EItemStateDownloading | k_EItemStateDownloadPending)) != 0;
        const bool needsUpdate = (st & k_EItemStateNeedsUpdate) != 0;

        const bool readyViaUgc = ModSync_IsUgcStateInstalledAndCurrent(st) && !activeTransfer;
        const bool readyViaEngineDir = !readyViaUgc && !useMock && !needsUpdate &&
                                       !activeTransfer && HasEngineSubscribedFolder(item.id);
        if (readyViaUgc || readyViaEngineDir) {
            if (!VerifyPendingDownloadedWorkshopPluginDllsLocked(item.id, item.failReason, sizeof(item.failReason))) {
                item.failed = true;
                batchMadeProgress = true;
                ++failedCount;
                DiagLog_Printf("MOD_SYNC", "Workshop DLL plugin verification FAILED for #%llu (%s): %s",
                               (unsigned long long)item.id, item.title, item.failReason);
                continue;
            }
            item.installed = true;
            g_restartRequiredAfterModDownload = true;
            batchMadeProgress = true;
            ++finishedCount;
            if (readyViaUgc) {
                DiagLog_Printf("MOD_SYNC", "Workshop mod downloaded & installed: #%llu (%s)",
                               (unsigned long long)item.id, item.title);
            }
            continue;
        }

        uint64_t done = 0, total = 0;
        bool gotDl = false;
        if (useMock) {
            gotDl = mockDlInfoFn ? mockDlInfoFn(item.id, &done, &total) : false;
        } else if (VerifySteamUgcActiveLocked() && pUGC_GetItemDownloadInfo) {
            gotDl = pUGC_GetItemDownloadInfo(s_pSteamUGC, item.id, &done, &total);
        }
        if (gotDl) {
            if (done > item.bytesDownloaded || (total > 0 && item.bytesTotal == 0)) {
                item.bytesDownloaded = done;
                item.bytesTotal = total;
                item.lastProgressTickMs = nowMs;
                batchMadeProgress = true;
            } else {
                item.bytesTotal = (total > item.bytesTotal) ? total : item.bytesTotal;
            }
        }
    }

    // Pass 2: stall / failure detection (never hang forever on private/deleted items like "Govno")
    for (size_t i = 0; i < g_downloadItems.size(); ++i) {
        auto& item = g_downloadItems[i];
        if (item.installed || item.failed) continue;
        const uint32_t st = states[i];
        const bool isDownloading = (st & k_EItemStateDownloading) != 0;
        const bool isPending = (st & k_EItemStateDownloadPending) != 0;

        if (batchMadeProgress && isPending && !isDownloading) {
            item.lastProgressTickMs = nowMs;
            continue;
        }
        if (nowMs >= item.lastProgressTickMs && (nowMs - item.lastProgressTickMs) >= kDownloadStallTimeoutMs) {
            item.failed = true;
            strncpy_s(item.failReason, sizeof(item.failReason),
                      (!isDownloading && !isPending)
                          ? "Unavailable or private in Steam Workshop (20s timeout)"
                          : "Download stalled with zero progress (20s timeout)",
                      _TRUNCATE);
            ++failedCount;
            DiagLog_Printf("MOD_SYNC", "Workshop mod download FAILED #%llu (%s): %s (st=0x%X)",
                           (unsigned long long)item.id, item.title, item.failReason, st);
        }
    }

    if (totalCount > 0 && (finishedCount + failedCount) >= totalCount) {
        g_downloadAllCompleted = (failedCount == 0);
        g_downloadHasFailures = (failedCount > 0);
        if (finishedCount > 0) {
            g_restartRequiredAfterModDownload = true;
        }
        DiagLog_Printf("MOD_SYNC", "Batch Workshop download settled: installed=%d failed=%d total=%d",
                       finishedCount, failedCount, totalCount);
    }

    UnlockMods();
    return true;
}

void ModSync_TickDownloadProgress()
{
    (void)TickDownloadProgressInternal(GetTickCount64(), false, nullptr, nullptr);
}

void ModSync_QueueDownloadConsentForTest(const uint64_t* modIds, const char* const* titles, int count,
                                         int unavailableCount, bool forHost)
{
    std::vector<WireModEntry> list;
    for (int i = 0; i < count; ++i) {
        WireModEntry wm = {};
        wm.id = modIds[i];
        wm.isWip = 0;
        wm.itemType = WORKSHOP_ITEMTYPE_BUILDING;
        if (titles && titles[i]) {
            strncpy_s(wm.title, sizeof(wm.title), titles[i], _TRUNCATE);
        }
        list.push_back(wm);
    }
    ModSync_QueueDownloadConsent(list, unavailableCount, forHost);
}

void ModSync_SetForceOnlineMissingConsentForTest(bool force)
{
    LockMods();
    g_testForceOnlineMissingConsent = force;
    UnlockMods();
}

void ModSync_StartMockBatchDownloadForTest(const uint64_t* modIds, const char* const* titles, const bool* dlAccepted,
                                           int count, ULONGLONG startMs)
{
    LockMods();
    g_downloadItems.clear();
    g_pendingConsentMods.clear();
    g_awaitingDownloadConsent = false;
    g_downloadHasFailures = false;
    g_lastDownloadTickMs = 0;
    int failCount = 0;
    for (int i = 0; i < count; ++i) {
        DownloadItemTracker t = {};
        t.id = modIds[i];
        t.lastProgressTickMs = startMs;
        if (titles && titles[i]) {
            strncpy_s(t.title, sizeof(t.title), titles[i], _TRUNCATE);
        }
        if (dlAccepted && !dlAccepted[i]) {
            t.failed = true;
            strncpy_s(t.failReason, sizeof(t.failReason), "Steam rejected download", _TRUNCATE);
            ++failCount;
        }
        g_downloadItems.push_back(t);
    }
    g_downloadActive = !g_downloadItems.empty();
    g_downloadAllCompleted = g_downloadItems.empty();
    g_downloadHasFailures = (failCount > 0 && failCount >= (int)g_downloadItems.size());
    UnlockMods();
}

bool ModSync_TickDownloadProgressMockForTest(ULONGLONG nowMs,
                                             uint32_t (*stateFn)(uint64_t),
                                             bool (*dlInfoFn)(uint64_t, uint64_t*, uint64_t*))
{
    return TickDownloadProgressInternal(nowMs, true, stateFn, dlInfoFn);
}

static void ShutdownSteamCleanlyBeforeRestart()
{
    HMODULE hSteam = GetModuleHandleA("steam_api64.dll");
    if (!hSteam) return;
    typedef void (*Fn_SteamAPI_Shutdown)();
    Fn_SteamAPI_Shutdown fnShutdown = (Fn_SteamAPI_Shutdown)GetProcAddress(hSteam, "SteamAPI_Shutdown");
    if (fnShutdown) {
        fnShutdown();
    }
}

void ModSync_RequestRestartGame()
{
    g_restartRequested.store(true, std::memory_order_release);
}

bool ModSync_ConsumeRestartRequest()
{
    return g_restartRequested.exchange(false, std::memory_order_acq_rel);
}

void ModSync_RestartGameNow()
{
    wchar_t exePath[MAX_PATH] = {};
    DWORD exeLen = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (exeLen == 0 || exeLen >= MAX_PATH) return;

    bool expected = false;
    if (!g_restartExecuting.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }

    wchar_t workDir[MAX_PATH] = {};
    wcsncpy_s(workDir, exePath, _TRUNCATE);
    wchar_t* lastSlash = wcsrchr(workDir, L'\\');
    if (lastSlash) *lastSlash = L'\0';

    // Stop any active SaveSync session thread (sets g_processShuttingDown=true, disconnects
    // sockets, joins Host/Client thread) and unregister SteamP2P callbacks BEFORE unmounting
    // save_coop or calling SteamAPI_Shutdown, so no worker calls SteamAPI_RunCallbacks concurrently.
    SaveSync_Shutdown(2000);
    SteamP2P_UnregisterCallbacks();
    LockMods();
    ClearSteamUgcPointersLocked();
    g_downloadActive = false;
    g_awaitingDownloadConsent = false;
    g_downloadModalForHost = false;
    UnlockMods();

    // Unmount Co-op save bank cleanly before exiting so save_coop is never left mounted in save/
    TwoStates_MountSaveBank(false);
    // Release Steam AppID lock cleanly before launching replacement instance
    ShutdownSteamCleanlyBeforeRestart();

    // Spawn a delayed post-exit relaunch helper so the current SOVIET64.exe exits BEFORE
    // the new instance starts (prevents two competing instances racing over Steam/logs/config.ini).
    wchar_t cmdBuf[2048] = {};
    _snwprintf_s(cmdBuf, _TRUNCATE,
                 L"cmd.exe /c \"ping -n 3 127.0.0.1 >nul & start \"\" /D \"%s\" \"%s\"\"",
                 workDir, exePath);

    STARTUPINFOW si = { sizeof(si) };
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi = {};

    if (CreateProcessW(nullptr, cmdBuf, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, workDir, &si, &pi)) {
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    } else {
        ShellExecuteW(nullptr, L"open", exePath, nullptr, workDir, SW_SHOW);
    }
    ExitProcess(0);
}

void ModSync_CancelDownloadModal()
{
    LockMods();
    const bool wasForHost = ClearDownloadModalStateLocked(true, true);
    UnlockMods();
    FinalizeHostModalAbandon(wasForHost);
}

bool ModSync_IsDownloadActive()
{
    return g_downloadActive;
}

bool ModSync_IsDownloadModalActive()
{
    return ModSync_IsDownloadActive();
}

bool ModSync_IsDownloadModalForHost()
{
    return g_downloadModalForHost;
}

void ModSync_SetDownloadStateForTest(int totalCount, int completedCount, bool active)
{
    if (totalCount < 0) totalCount = 0;
    if (totalCount > 128) totalCount = 128;
    if (completedCount < 0) completedCount = 0;
    if (completedCount > totalCount) completedCount = totalCount;

    LockMods();
    g_downloadItems.clear();
    g_pendingConsentMods.clear();
    g_awaitingDownloadConsent = false;
    g_downloadHasFailures = false;
    g_lastDownloadTickMs = 0;
    for (int i = 0; i < totalCount; ++i) {
        DownloadItemTracker tracker = {};
        tracker.id = 3000000000ULL + static_cast<uint64_t>(i);
        _snprintf_s(tracker.title, sizeof(tracker.title), _TRUNCATE, "test_mod_%d", i);
        tracker.bytesTotal = 1048576ULL;
        tracker.bytesDownloaded = (i < completedCount) ? 1048576ULL : 524288ULL;
        tracker.installed = (i < completedCount);
        g_downloadItems.push_back(tracker);
    }
    g_downloadActive = active;
    g_downloadAllCompleted = (totalCount > 0 && completedCount >= totalCount);
    UnlockMods();
}

// ---------------------------------------------------------------------------
// RPMPMOD4 Plugin Manifest, SHA-256 / Anti-RCE Verification, Virtual .ini & Quarantine
// ---------------------------------------------------------------------------

static constexpr const char* kRpmpMod4MismatchMsg =
    "mod manifest protocol mismatch (expected RPMPMOD4 — update RepublicMP)";

static void SetModErrOut(char* errOut, size_t errSize, const char* msg)
{
    if (errOut && errSize > 0) {
        strncpy_s(errOut, errSize, msg ? msg : "", _TRUNCATE);
    }
}

static bool IsWindowsReservedDeviceStem(const char* s, size_t stemLen)
{
    if (stemLen == 3) {
        return _strnicmp(s, "CON", 3) == 0 || _strnicmp(s, "PRN", 3) == 0 ||
               _strnicmp(s, "AUX", 3) == 0 || _strnicmp(s, "NUL", 3) == 0;
    }
    if (stemLen == 4 && (_strnicmp(s, "COM", 3) == 0 || _strnicmp(s, "LPT", 3) == 0)) {
        return s[3] >= '1' && s[3] <= '9';
    }
    return false;
}

bool ModSync_IsSafePluginId(const char* id)
{
    if (!id || !id[0] || id[0] == '.') return false;
    size_t len = 0;
    char prev = '\0';
    for (const char* p = id; *p; ++p) {
        const unsigned char c = static_cast<unsigned char>(*p);
        const bool okChar = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                            (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if (!okChar) return false;
        if (c == '.' && prev == '.') return false;
        prev = static_cast<char>(c);
        ++len;
        if (len >= sizeof(WirePluginEntryV4::id)) return false;
    }
    if (prev == '.') return false;
    const char* dot = strchr(id, '.');
    const size_t stemLen = dot ? static_cast<size_t>(dot - id) : len;
    return !IsWindowsReservedDeviceStem(id, stemLen);
}

static bool IsNonZeroSha256(const uint8_t sha[32])
{
    if (!sha) return false;
    uint8_t acc = 0;
    for (size_t i = 0; i < 32u; ++i) {
        acc |= sha[i];
    }
    return acc != 0u;
}

static bool ContainsCaseInsensitiveId(const std::vector<std::string>& list, const char* id)
{
    if (!id || !id[0]) return false;
    for (const auto& existing : list) {
        if (_stricmp(existing.c_str(), id) == 0) return true;
    }
    return false;
}

static bool CsvContainsPluginId(const char* csv, const char* targetId)
{
    if (!csv || !csv[0] || !targetId || !targetId[0]) return false;
    const size_t targetLen = strlen(targetId);
    const char* p = csv;
    while (*p) {
        while (*p == ',' || *p == ' ' || *p == '\t') ++p;
        const char* start = p;
        while (*p && *p != ',' && *p != ' ' && *p != '\t') ++p;
        const size_t len = static_cast<size_t>(p - start);
        if (len == targetLen && _strnicmp(start, targetId, len) == 0) {
            return true;
        }
    }
    return false;
}

void ModSync_SetCoopRegisteredCsvProviderForTest(ModSync_CoopRegisteredCsvProviderFn fn)
{
    LockMods();
    g_testCoopRegisteredCsvProvider = fn;
    UnlockMods();
}

static void QueryCoopRegisteredPluginsCsv(char* outCsv, size_t maxLen)
{
    if (!outCsv || maxLen == 0) return;
    outCsv[0] = '\0';
    ModSync_CoopRegisteredCsvProviderFn testFn = nullptr;
    LockMods();
    testFn = g_testCoopRegisteredCsvProvider;
    UnlockMods();
    if (testFn) {
        testFn(outCsv, maxLen);
        outCsv[maxLen - 1] = '\0';
        return;
    }
    (void)CoopPluginSync_BuildRegisteredCsv(outCsv, maxLen);
    outCsv[maxLen - 1] = '\0';
}

bool ModSync_RegisterAllowedGeneratedWipFolder(const char* folderName)
{
    if (!ModSync_IsSafePluginId(folderName)) return false;
    LockMods();
    if (IsLeafInAllowedGenWipPod(folderName, &g_manualAllowedGeneratedWipSnap)) {
        UnlockMods();
        return true;
    }
    if (g_manualAllowedGeneratedWipSnap.count >= kMaxAllowedGenWipFolders) {
        UnlockMods();
        return false;
    }
    const int slot = g_manualAllowedGeneratedWipSnap.count++;
    strncpy_s(g_manualAllowedGeneratedWipSnap.names[slot],
              sizeof(g_manualAllowedGeneratedWipSnap.names[slot]),
              folderName, _TRUNCATE);
    RebuildCombinedAllowedGenWipLocked();
    UnlockMods();
    return true;
}

void ModSync_ClearAllowedGeneratedWipFolders(void)
{
    LockMods();
    memset(&g_manualAllowedGeneratedWipSnap, 0, sizeof(g_manualAllowedGeneratedWipSnap));
    memset(&g_autoPluginGeneratedWipSnap, 0, sizeof(g_autoPluginGeneratedWipSnap));
    memset(&g_allowedGeneratedWipSnap, 0, sizeof(g_allowedGeneratedWipSnap));
    UnlockMods();
}

bool ModSync_IsGeneratedWipFolderAllowed(const char* folderOrTypeName)
{
    char leaf[64] = {};
    if (!ExtractWipFolderLeafPod(folderOrTypeName, true, leaf, sizeof(leaf))) {
        return false;
    }
    LockMods();
    const bool allowed = IsLeafInAllowedGenWipPod(leaf, &g_allowedGeneratedWipSnap);
    UnlockMods();
    return allowed;
}

static std::string FormatModIdSample(const std::vector<WireModEntry>& mods, size_t maxShown);

static void FormatMissingClientWipModsError(const char* activePluginsCsv,
                                            const std::vector<WireModEntry>& missingWips,
                                            char* outMsg, size_t outCap)
{
    if (!outMsg || outCap == 0) return;
    outMsg[0] = '\0';
    const std::string wipIds = FormatModIdSample(missingWips, 6);
    if (activePluginsCsv && activePluginsCsv[0]) {
        _snprintf_s(outMsg, outCap, _TRUNCATE,
                    Tr("Отсутствуют сгенерированные файлы DLL-мода [%s] в media_soviet\\workshop_wip: [%s] — запустите установщик мода на клиенте",
                       "Missing generated workshop_wip folders [%s] in media_soviet\\workshop_wip required by active DLL plugin(s) [%s] — run the mod installer on Client"),
                    Tr(activePluginsCsv, wipIds.c_str()),
                    Tr(wipIds.c_str(), activePluginsCsv));
    } else {
        _snprintf_s(outMsg, outCap, _TRUNCATE,
                    Tr("У хоста включены локальные WIP-моды, недоступные в Steam Workshop: [%s]",
                       "Host has local WIP mods unavailable on Steam Workshop: [%s]"),
                    wipIds.c_str());
    }
}

int ModSync_CollectPluginOwnedWipModsAtRoot(const char* gameRootDir,
                                            const char* activePluginsCsv,
                                            WireModEntry* outMods,
                                            int maxOut,
                                            bool registerAllowedWip)
{
    char resolvedRoot[MAX_PATH] = {};
    if (!ResolveEffectiveGameRootDir(gameRootDir, resolvedRoot, sizeof(resolvedRoot)) || !resolvedRoot[0]) {
        if (registerAllowedWip) {
            LockMods();
            ReplaceAutoAllowedGenWipLocked({});
            UnlockMods();
        }
        return 0;
    }

    std::vector<PluginOwnedWipItem> items;
    DiscoverPluginOwnedWipItemsAtRoot(resolvedRoot, activePluginsCsv, items);
    if (registerAllowedWip) {
        std::vector<std::string> stems;
        stems.reserve(items.size());
        for (const auto& it : items) {
            stems.emplace_back(it.folderName);
        }
        LockMods();
        ReplaceAutoAllowedGenWipLocked(stems);
        UnlockMods();
    }

    int written = 0;
    for (const auto& it : items) {
        if (outMods && written < maxOut) {
            WireModEntry wm = {};
            wm.id = it.numericId;
            wm.isWip = 1;
            wm.itemType = static_cast<uint8_t>(it.itemType);
            strncpy_s(wm.title, sizeof(wm.title), it.title, _TRUNCATE);
            outMods[written] = wm;
        }
        ++written;
    }
    return written;
}

bool ModSync_VerifyClientRequiredPluginWipModsAtRoot(const char* clientGameRootDir,
                                                     const char* activePluginsCsv,
                                                     const WireModEntry* requiredMods,
                                                     size_t requiredCount,
                                                     char* errOut,
                                                     size_t errSize,
                                                     bool registerAllowedWip)
{
    SetModErrOut(errOut, errSize, "");
    char resolvedRoot[MAX_PATH] = {};
    if (!ResolveEffectiveGameRootDir(clientGameRootDir, resolvedRoot, sizeof(resolvedRoot)) || !resolvedRoot[0]) {
        SetModErrOut(errOut, errSize, "failed to resolve Client game root directory");
        return false;
    }

    std::vector<WireModEntry> missingWips;
    std::vector<std::string> allowedStems;
    if (requiredMods && requiredCount > 0) {
        for (size_t i = 0; i < requiredCount; ++i) {
            const WireModEntry& wm = requiredMods[i];
            if (wm.isWip == 0 || wm.id == 0 || IsRepublicMpSelfId(wm.id)) continue;
            char folder[MAX_PATH] = {};
            bool isWip = false;
            if (!FindLocalModFolderAtRootEx(wm.id, resolvedRoot, false, folder, sizeof(folder), &isWip)) {
                missingWips.push_back(wm);
                continue;
            }
            char idStem[32] = {};
            _snprintf_s(idStem, sizeof(idStem), _TRUNCATE, "%llu", static_cast<unsigned long long>(wm.id));
            allowedStems.emplace_back(idStem);
        }
    }

    if (!missingWips.empty()) {
        char msg[256] = {};
        FormatMissingClientWipModsError(activePluginsCsv, missingWips, msg, sizeof(msg));
        SetModErrOut(errOut, errSize, msg);
        return false;
    }

    if (registerAllowedWip) {
        std::vector<PluginOwnedWipItem> localOwned;
        DiscoverPluginOwnedWipItemsAtRoot(resolvedRoot, activePluginsCsv, localOwned);
        for (const auto& it : localOwned) {
            if (!ContainsCaseInsensitiveId(allowedStems, it.folderName)) {
                allowedStems.emplace_back(it.folderName);
            }
        }
        LockMods();
        ReplaceAutoAllowedGenWipLocked(allowedStems);
        UnlockMods();
    }
    return true;
}

static bool DoesWorkshopModRequireExternalInstaller(const char* wsFolder)
{
    if (!wsFolder || !wsFolder[0]) return false;
    const std::filesystem::path wsRoot(wsFolder);
    return IsRegularFile(wsRoot / "tools" / "install.ps1") ||
           IsRegularFile(wsRoot / "install.bat") ||
           IsRegularFile(wsRoot / "install.ps1");
}

static void FormatWorkshopInstallerRequiredError(const char* pluginId, uint64_t workshopId,
                                                 char* outMsg, size_t outCap)
{
    if (!outMsg || outCap == 0) return;
    _snprintf_s(outMsg, outCap, _TRUNCATE,
                Tr("Мод %s скачан из Мастерской (#%llu), но не установлен — запустите установщик мода (install.bat / tools\\install.ps1) и перезапустите игру",
                   "Workshop mod %s (#%llu) is downloaded but not installed — run the mod installer (install.bat / tools\\install.ps1) and restart the game"),
                pluginId ? pluginId : "?",
                static_cast<unsigned long long>(workshopId));
}

bool ModSync_VerifyWorkshopPluginDllSha256(const char* workshopFolder, const char* pluginId,
                                           const uint8_t expectedSha256[32],
                                           char* outDllPath, size_t outDllPathCap,
                                           char* errOut, size_t errSize)
{
    if (outDllPath && outDllPathCap > 0) outDllPath[0] = '\0';
    SetModErrOut(errOut, errSize, "");
    if (!workshopFolder || !workshopFolder[0] || !ModSync_IsSafePluginId(pluginId) ||
        !IsNonZeroSha256(expectedSha256)) {
        SetModErrOut(errOut, errSize, "invalid workshop DLL verification parameters");
        return false;
    }

    const std::filesystem::path wsRoot(workshopFolder);
    const std::string dllFile = std::string(pluginId) + ".dll";
    const std::filesystem::path candidates[3] = {
        wsRoot / dllFile,
        wsRoot / "plugins" / dllFile,
        wsRoot / "TesmioLoader" / "build" / "plugins" / dllFile,
    };

    std::filesystem::path foundDll;
    for (const auto& cand : candidates) {
        if (IsRegularFile(cand)) {
            foundDll = cand;
            break;
        }
    }
    if (foundDll.empty()) {
        char msg[240] = {};
        _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                    Tr("В предмете Steam Workshop отсутствует обязательный DLL-мод: %s.dll",
                       "Steam Workshop item does not contain required DLL plugin: %s.dll"),
                    pluginId);
        SetModErrOut(errOut, errSize, msg);
        return false;
    }

    uint8_t actualSha[32] = {};
    if (!TsmCrypto_Sha256FileA(foundDll.string().c_str(), actualSha)) {
        SetModErrOut(errOut, errSize, "failed hashing Workshop DLL plugin file");
        return false;
    }
    if (memcmp(actualSha, expectedSha256, 32u) != 0) {
        char hostHex[65] = {};
        char wsHex[65] = {};
        (void)TsmCrypto_FormatSha256Hex(expectedSha256, hostHex, sizeof(hostHex));
        (void)TsmCrypto_FormatSha256Hex(actualSha, wsHex, sizeof(wsHex));
        char msg[256] = {};
        _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                    Tr("Несовпадение SHA-256 DLL-мода %s.dll из Steam Workshop (Хост: %.8s..., Мастерская: %.8s...)",
                       "Workshop DLL plugin SHA-256 mismatch for %s.dll (Host: %.8s..., Workshop: %.8s...)"),
                    pluginId, hostHex, wsHex);
        SetModErrOut(errOut, errSize, msg);
        return false;
    }

    if (outDllPath && outDllPathCap > 0) {
        (void)TryCopyPathChecked(foundDll.string(), outDllPath, outDllPathCap);
    }
    return true;
}

static bool StageVerifiedWorkshopDllToPluginDir(const char* verifiedDllPath,
                                                const char* pluginDir,
                                                const char* pluginId)
{
    if (!verifiedDllPath || !verifiedDllPath[0] || !pluginDir || !pluginDir[0] ||
        !ModSync_IsSafePluginId(pluginId)) {
        return false;
    }
    std::error_code ec;
    const std::filesystem::path dstDir(pluginDir);
    std::filesystem::create_directories(dstDir, ec);
    const std::filesystem::path dstDll = dstDir / (std::string(pluginId) + ".dll");
    if (IsRegularFile(dstDll)) {
        return true; // Never overwrite an existing DLL in plugins folder
    }
    if (!std::filesystem::copy_file(std::filesystem::path(verifiedDllPath), dstDll,
                                    std::filesystem::copy_options::none, ec) || ec) {
        return false;
    }
    const std::filesystem::path srcSig(std::string(verifiedDllPath) + ".sig");
    const std::filesystem::path dstSig(dstDll.string() + ".sig");
    if (IsRegularFile(srcSig) && !IsRegularFile(dstSig)) {
        (void)std::filesystem::copy_file(srcSig, dstSig, std::filesystem::copy_options::none, ec);
    }
    return true;
}

static bool VerifyPendingDownloadedWorkshopPluginDllsLocked(uint64_t workshopId,
                                                            char* outFailReason, size_t failCap)
{
    bool hasAnyCheck = false;
    for (const auto& chk : g_pendingWorkshopPluginChecks) {
        if (chk.workshopFileId == workshopId) {
            hasAnyCheck = true;
            break;
        }
    }
    if (!hasAnyCheck) return true;

    char wsFolder[MAX_PATH] = {};
    bool wsIsWip = false;
    if (!FindLocalModFolder(workshopId, wsFolder, sizeof(wsFolder), &wsIsWip) || !wsFolder[0]) {
        SetModErrOut(outFailReason, failCap, "downloaded Workshop folder not found for DLL verification");
        return false;
    }

    char pluginDir[MAX_PATH] = {};
    (void)ResolvePluginDllDir(nullptr, pluginDir, sizeof(pluginDir));

    for (const auto& chk : g_pendingWorkshopPluginChecks) {
        if (chk.workshopFileId != workshopId) continue;
        char verifiedDll[MAX_PATH] = {};
        if (!ModSync_VerifyWorkshopPluginDllSha256(wsFolder, chk.pluginId, chk.expectedSha256,
                                                   verifiedDll, sizeof(verifiedDll),
                                                   outFailReason, failCap)) {
            return false;
        }
        if (DoesWorkshopModRequireExternalInstaller(wsFolder)) {
            FormatWorkshopInstallerRequiredError(chk.pluginId, workshopId, outFailReason, failCap);
            return false;
        }
        if (pluginDir[0]) {
            (void)StageVerifiedWorkshopDllToPluginDir(verifiedDll, pluginDir, chk.pluginId);
        }
    }

    g_pendingWorkshopPluginChecks.erase(
        std::remove_if(g_pendingWorkshopPluginChecks.begin(), g_pendingWorkshopPluginChecks.end(),
                       [workshopId](const PendingWorkshopPluginVerifyEntry& e) {
                           return e.workshopFileId == workshopId;
                       }),
        g_pendingWorkshopPluginChecks.end());
    return true;
}

static uint64_t ResolveHostPluginWorkshopFileIdLocked(const char* pluginId, const uint8_t dllSha256[32])
{
    if (!ModSync_IsSafePluginId(pluginId) || !IsNonZeroSha256(dllSha256)) return 0ULL;
    for (const auto& m : g_mods) {
        if (m.isWip || m.isDisabled || !IsValidWorkshopModId(m.id) || IsRepublicMpSelfId(m.id)) continue;
        char folder[MAX_PATH] = {};
        if (m.folderPath[0]) {
            strncpy_s(folder, sizeof(folder), m.folderPath, _TRUNCATE);
        } else {
            bool isWip = false;
            if (!FindLocalModFolder(m.id, folder, sizeof(folder), &isWip) || isWip) continue;
        }
        if (folder[0] && ModSync_VerifyWorkshopPluginDllSha256(folder, pluginId, dllSha256,
                                                               nullptr, 0, nullptr, 0)) {
            return m.id;
        }
    }
    return 0ULL;
}

static bool ReadHostPluginIniBytes(const char* iniPath, std::vector<uint8_t>& outBytes,
                                   char* errOut, size_t errSize)
{
    outBytes.clear();
    if (!iniPath || !iniPath[0]) return true;
    const DWORD attr = GetFileAttributesA(iniPath);
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return true; // Optional .ini not present -> 0-byte entry
    }
    FILE* f = nullptr;
    if (fopen_s(&f, iniPath, "rb") != 0 || !f) {
        SetModErrOut(errOut, errSize, "failed opening host plugin .ini file");
        return false;
    }
    fseek(f, 0, SEEK_END);
    const long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0 || sz > static_cast<long>(MODSYNC_MAX_PLUGIN_INI_BYTES * 2u)) {
        fclose(f);
        SetModErrOut(errOut, errSize, "host plugin .ini exceeds 64 KB limit");
        return false;
    }
    if (sz == 0) {
        fclose(f);
        return true;
    }
    std::vector<uint8_t> raw(static_cast<size_t>(sz));
    const size_t got = fread(raw.data(), 1, raw.size(), f);
    fclose(f);
    if (got != raw.size()) {
        SetModErrOut(errOut, errSize, "failed reading host plugin .ini file");
        return false;
    }
    if (raw.size() <= MODSYNC_MAX_PLUGIN_INI_BYTES) {
        outBytes = std::move(raw);
        return true;
    }
    // Normalize CRLF -> LF if raw size slightly exceeded 64 KB due to CRLF line endings
    outBytes.reserve(MODSYNC_MAX_PLUGIN_INI_BYTES);
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\r' && i + 1 < raw.size() && raw[i + 1] == '\n') continue;
        outBytes.push_back(raw[i]);
    }
    if (outBytes.size() > MODSYNC_MAX_PLUGIN_INI_BYTES) {
        outBytes.clear();
        SetModErrOut(errOut, errSize, "host plugin .ini exceeds 64 KB limit");
        return false;
    }
    return true;
}

static bool CollectHostPluginsV4Locked(std::string& outEnabledCsv,
                                       std::vector<ModSyncPluginManifestItem>& outItems,
                                       std::vector<std::string>& outFilteredIds,
                                       char* errOut, size_t errSize)
{
    outEnabledCsv.clear();
    outItems.clear();
    outFilteredIds.clear();

    char coopRegisteredCsv[2048] = {};
    QueryCoopRegisteredPluginsCsv(coopRegisteredCsv, sizeof(coopRegisteredCsv));
    char pluginDir[MAX_PATH] = {};
    (void)ResolvePluginDllDir(nullptr, pluginDir, sizeof(pluginDir));
    char baseDir[MAX_PATH] = {};
    (void)ResolvePluginBaseDir(nullptr, baseDir, sizeof(baseDir));

    size_t totalIniBytes = 0;
    for (const auto& pe : g_plugins) {
        const bool enabledNow = g_sessionPluginsOverridden ? pe.effectiveEnabled : pe.localEnabled;
        if (!enabledNow) continue;
        if (PluginConflict_IsBlockedPluginId(pe.id)) {
            outFilteredIds.emplace_back(pe.id);
            continue;
        }
        if (_stricmp(pe.id, "RepublicMP") == 0 || !ModSync_IsSafePluginId(pe.id)) continue;
        if (outItems.size() >= MODSYNC_MAX_PLUGIN_COUNT) {
            SetModErrOut(errOut, errSize, "enabled host plugin count exceeds RPMPMOD4 limit (32)");
            return false;
        }

        ModSyncPluginManifestItem item = {};
        strncpy_s(item.entry.id, sizeof(item.entry.id), pe.id, _TRUNCATE);
        memcpy(item.entry.dllSha256, pe.dllSha256, sizeof(item.entry.dllSha256));
        if (!IsNonZeroSha256(item.entry.dllSha256)) {
            const std::string dllFile = pe.file[0] ? std::string(pe.file) : (std::string(pe.id) + ".dll");
            std::filesystem::path foundDll;
            if (FindPluginFileAcrossRoots(nullptr, dllFile.c_str(), &foundDll)) {
                (void)TsmCrypto_Sha256FileA(foundDll.string().c_str(), item.entry.dllSha256);
            } else if (pluginDir[0]) {
                char dllPath[MAX_PATH] = {};
                _snprintf_s(dllPath, sizeof(dllPath), _TRUNCATE, "%s\\%s", pluginDir, dllFile.c_str());
                (void)TsmCrypto_Sha256FileA(dllPath, item.entry.dllSha256);
            }
        }
        if (!IsNonZeroSha256(item.entry.dllSha256)) {
            // Skip synthetic v1 mock entries that have no backing DLL file on disk
            continue;
        }

        item.entry.workshopFileId = ResolveHostPluginWorkshopFileIdLocked(pe.id, item.entry.dllSha256);
        item.entry.tesmioApiVersion = pe.apiVersion ? pe.apiVersion : TSM_API_VERSION;
        uint32_t caps = 0u;
        if (CsvContainsPluginId(coopRegisteredCsv, pe.id)) caps |= MODSYNC_PLUGIN_CAP_COOP_SYNC;
        if (pe.hasValidSig) caps |= MODSYNC_PLUGIN_CAP_VALID_SIG;
        item.entry.capabilityFlags = caps;
        item.entry.riskFlags = pe.riskFlags;

        char resolvedIniPath[MAX_PATH] = {};
        if (pe.iniPath[0] && IsRegularFile(std::filesystem::path(pe.iniPath))) {
            strncpy_s(resolvedIniPath, sizeof(resolvedIniPath), pe.iniPath, _TRUNCATE);
        } else {
            const std::string iniName = std::string(pe.id) + ".ini";
            std::filesystem::path foundIni;
            if (FindPluginFileAcrossRoots(nullptr, iniName.c_str(), &foundIni)) {
                strncpy_s(resolvedIniPath, sizeof(resolvedIniPath), foundIni.string().c_str(), _TRUNCATE);
            } else if (pe.iniPath[0]) {
                strncpy_s(resolvedIniPath, sizeof(resolvedIniPath), pe.iniPath, _TRUNCATE);
            } else if (baseDir[0]) {
                _snprintf_s(resolvedIniPath, sizeof(resolvedIniPath), _TRUNCATE, "%s\\plugins\\%s.ini", baseDir, pe.id);
            }
        }
        if (!ReadHostPluginIniBytes(resolvedIniPath, item.iniBytes, errOut, errSize)) {
            return false;
        }
        totalIniBytes += item.iniBytes.size();
        if (totalIniBytes > MODSYNC_MAX_TOTAL_PLUGIN_INI_BYTES) {
            SetModErrOut(errOut, errSize, "total host plugin .ini payload exceeds 512 KB limit");
            return false;
        }
        item.entry.iniByteSize = static_cast<uint32_t>(item.iniBytes.size());

        if (!outEnabledCsv.empty()) outEnabledCsv += ",";
        outEnabledCsv += pe.id;
        outItems.push_back(std::move(item));
    }
    return true;
}

static bool IsValidEnabledPluginsCsv(const char* csv)
{
    if (!csv || !csv[0]) return true;
    std::vector<std::string> seen;
    const char* p = csv;
    for (;;) {
        const char* comma = strchr(p, ',');
        const size_t tokLen = comma ? static_cast<size_t>(comma - p) : strlen(p);
        if (tokLen == 0 || tokLen >= sizeof(WirePluginEntryV4::id)) return false;
        char tok[48] = {};
        memcpy(tok, p, tokLen);
        tok[tokLen] = '\0';
        if (!ModSync_IsSafePluginId(tok)) return false;
        if (ContainsCaseInsensitiveId(seen, tok)) return false;
        seen.emplace_back(tok);
        if (!comma) break;
        p = comma + 1;
    }
    return true;
}

static bool ValidateRpmpMod4Header(const WireModManifestHeader& hdr, char* errOut, size_t errSize)
{
    if (memcmp(hdr.magic, "RPMPMOD4", 8u) != 0) {
        SetModErrOut(errOut, errSize, kRpmpMod4MismatchMsg);
        return false;
    }
    if (hdr.modCount > MODSYNC_MAX_MOD_COUNT || hdr.pluginCount > MODSYNC_MAX_PLUGIN_COUNT) {
        SetModErrOut(errOut, errSize, "invalid or out-of-bounds RPMPMOD4 manifest counts");
        return false;
    }
    if (memchr(hdr.enabledPluginsCsv, '\0', sizeof(hdr.enabledPluginsCsv)) == nullptr ||
        !IsValidEnabledPluginsCsv(hdr.enabledPluginsCsv)) {
        SetModErrOut(errOut, errSize, "invalid enabled plugin list");
        return false;
    }
    return true;
}

static bool ValidateNextPluginEntryV4(const WirePluginEntryV4& entry,
                                      std::vector<std::string>& ioSeenIds,
                                      size_t* ioTotalIniBytes,
                                      char* errOut, size_t errSize)
{
    if (memchr(entry.id, '\0', sizeof(entry.id)) == nullptr || !ModSync_IsSafePluginId(entry.id)) {
        SetModErrOut(errOut, errSize, "invalid plugin config identifier");
        return false;
    }
    if (ContainsCaseInsensitiveId(ioSeenIds, entry.id)) {
        SetModErrOut(errOut, errSize, "duplicate plugin identifier in RPMPMOD4 manifest");
        return false;
    }
    if (entry.iniByteSize > MODSYNC_MAX_PLUGIN_INI_BYTES) {
        SetModErrOut(errOut, errSize, "plugin .ini payload exceeds 64 KB limit");
        return false;
    }
    if (ioTotalIniBytes) {
        if (*ioTotalIniBytes + static_cast<size_t>(entry.iniByteSize) > MODSYNC_MAX_TOTAL_PLUGIN_INI_BYTES) {
            SetModErrOut(errOut, errSize, "total plugin .ini payload exceeds 512 KB limit");
            return false;
        }
        *ioTotalIniBytes += static_cast<size_t>(entry.iniByteSize);
    }
    ioSeenIds.emplace_back(entry.id);
    return true;
}

static bool ValidateEnabledCsvAgainstPluginEntries(const char* explicitCsv,
                                                   const std::vector<ModSyncPluginManifestItem>& items,
                                                   std::string& outCanonicalCsv,
                                                   char* errOut, size_t errSize)
{
    outCanonicalCsv.clear();
    if (explicitCsv && explicitCsv[0] && !IsValidEnabledPluginsCsv(explicitCsv)) {
        SetModErrOut(errOut, errSize, "invalid enabled plugin list");
        return false;
    }

    std::vector<std::string> entryIds;
    entryIds.reserve(items.size());
    for (const auto& item : items) {
        if (PluginConflict_IsBlockedPluginId(item.entry.id)) {
            LogBlockedModSyncPluginOnce("required", item.entry.id);
            continue;
        }
        if (_stricmp(item.entry.id, "RepublicMP") == 0) continue;
        entryIds.emplace_back(item.entry.id);
        if (!outCanonicalCsv.empty()) outCanonicalCsv += ",";
        outCanonicalCsv += item.entry.id;
    }

    bool sawExplicitSelfOnly = false;
    if (explicitCsv && explicitCsv[0]) {
        const char* p = explicitCsv;
        for (;;) {
            const char* comma = strchr(p, ',');
            const size_t tokLen = comma ? static_cast<size_t>(comma - p) : strlen(p);
            char tok[48] = {};
            memcpy(tok, p, tokLen);
            tok[tokLen] = '\0';
            if (PluginConflict_IsBlockedPluginId(tok)) {
                LogBlockedModSyncPluginOnce("required", tok);
            } else if (_stricmp(tok, "RepublicMP") == 0) {
                sawExplicitSelfOnly = true;
            } else if (!ContainsCaseInsensitiveId(entryIds, tok)) {
                SetModErrOut(errOut, errSize, "enabled plugin missing RPMPMOD4 SHA-256 entry");
                return false;
            }
            if (!comma) break;
            p = comma + 1;
        }
    }
    if (outCanonicalCsv.empty() && sawExplicitSelfOnly) {
        outCanonicalCsv = "RepublicMP";
    }
    return true;
}

static bool TryComputeClientInstalledPluginSha256(const char* pluginId,
                                                  const char* baseDirOverride,
                                                  const char* pluginDir,
                                                  bool allowServiceLookup, uint8_t outSha256[32])
{
    memset(outSha256, 0, 32u);
    const std::string dllFile = std::string(pluginId) + ".dll";
    if (pluginDir && pluginDir[0]) {
        const std::filesystem::path dllPath = std::filesystem::path(pluginDir) / dllFile;
        if (IsRegularFile(dllPath) && TsmCrypto_Sha256FileA(dllPath.string().c_str(), outSha256)) {
            return true;
        }
    }
    std::filesystem::path foundAcrossRoots;
    if (FindPluginFileAcrossRoots(baseDirOverride, dllFile.c_str(), &foundAcrossRoots) &&
        TsmCrypto_Sha256FileA(foundAcrossRoots.string().c_str(), outSha256)) {
        return true;
    }
    if (allowServiceLookup) {
        EnsurePluginManagerServices();
        if (g_pluginMgrV2) {
            const int n = g_pluginMgrV2->count();
            for (int i = 0; i < n; ++i) {
                TsmPluginExtInfo ext = {};
                ext.structSize = sizeof(ext);
                if (!g_pluginMgrV2->getExtInfo(i, &ext)) continue;
                if (_stricmp(ext.id, pluginId) != 0) continue;
                if (IsNonZeroSha256(ext.dllSha256)) {
                    memcpy(outSha256, ext.dllSha256, 32u);
                    return true;
                }
            }
        }
    }
    return false;
}

static ModSyncClientResult VerifySingleClientPluginItem(
    const WirePluginEntryV4& hostEntry,
    const char* baseDir,
    const char* baseDirOverride,
    const char* pluginDir,
    bool allowServiceLookup,
    std::vector<WireModEntry>& ioMissingWorkshopMods,
    std::vector<PendingWorkshopPluginVerifyEntry>& ioPendingChecks,
    char* errOut, size_t errSize)
{
    if (!IsNonZeroSha256(hostEntry.dllSha256)) {
        SetModErrOut(errOut, errSize, "invalid zero SHA-256 in RPMPMOD4 plugin entry");
        return MOD_SYNC_CLIENT_ERROR;
    }

    uint8_t clientSha[32] = {};
    if (TryComputeClientInstalledPluginSha256(hostEntry.id, baseDirOverride, pluginDir, allowServiceLookup, clientSha)) {
        if (memcmp(clientSha, hostEntry.dllSha256, 32u) != 0) {
            char hostHex[65] = {};
            char cliHex[65] = {};
            (void)TsmCrypto_FormatSha256Hex(hostEntry.dllSha256, hostHex, sizeof(hostHex));
            (void)TsmCrypto_FormatSha256Hex(clientSha, cliHex, sizeof(cliHex));
            char msg[256] = {};
            _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                        Tr("Несовпадение версии DLL-мода %s.dll (SHA-256 Хоста: %.8s..., у вас: %.8s...)",
                           "DLL plugin SHA-256 mismatch for %s.dll (Host: %.8s..., Client: %.8s...)"),
                        hostEntry.id, hostHex, cliHex);
            SetModErrOut(errOut, errSize, msg);
            return MOD_SYNC_CLIENT_ERROR;
        }
        return MOD_SYNC_CLIENT_OK;
    }

    // DLL is missing from Client's plugins\ folder
    char hostHex[65] = {};
    (void)TsmCrypto_FormatSha256Hex(hostEntry.dllSha256, hostHex, sizeof(hostHex));

    if (hostEntry.workshopFileId != 0ULL) {
        const bool ugcOnline = IsEffectiveUgcOnline();
        char wsFolder[MAX_PATH] = {};
        bool wsIsWip = false;
        bool foundWsFolder = FindLocalModFolderAtRootEx(
            hostEntry.workshopFileId, baseDir, ugcOnline, wsFolder, sizeof(wsFolder), &wsIsWip) && !wsIsWip;
        if (!foundWsFolder) {
            wsIsWip = false;
            foundWsFolder = FindLocalModFolder(hostEntry.workshopFileId, wsFolder, sizeof(wsFolder), &wsIsWip) && !wsIsWip;
        }
        if (foundWsFolder && wsFolder[0]) {
            char verifiedDllPath[MAX_PATH] = {};
            if (!ModSync_VerifyWorkshopPluginDllSha256(wsFolder, hostEntry.id, hostEntry.dllSha256,
                                                       verifiedDllPath, sizeof(verifiedDllPath),
                                                       errOut, errSize)) {
                return MOD_SYNC_CLIENT_ERROR;
            }
            if (DoesWorkshopModRequireExternalInstaller(wsFolder)) {
                char msg[256] = {};
                FormatWorkshopInstallerRequiredError(hostEntry.id, hostEntry.workshopFileId, msg, sizeof(msg));
                SetModErrOut(errOut, errSize, msg);
                return MOD_SYNC_CLIENT_ERROR;
            }
            if (!StageVerifiedWorkshopDllToPluginDir(verifiedDllPath, pluginDir, hostEntry.id)) {
                SetModErrOut(errOut, errSize, "failed staging verified Workshop DLL plugin");
                return MOD_SYNC_CLIENT_ERROR;
            }
            return MOD_SYNC_CLIENT_OK;
        }

        if (ugcOnline && IsValidWorkshopModId(hostEntry.workshopFileId)) {
            WireModEntry wm = {};
            wm.id = hostEntry.workshopFileId;
            wm.isWip = 0;
            wm.itemType = WORKSHOP_ITEMTYPE_SCRIPT;
            _snprintf_s(wm.title, sizeof(wm.title), _TRUNCATE, "DLL: %s.dll", hostEntry.id);
            ioMissingWorkshopMods.push_back(wm);

            PendingWorkshopPluginVerifyEntry chk = {};
            chk.workshopFileId = hostEntry.workshopFileId;
            strncpy_s(chk.pluginId, sizeof(chk.pluginId), hostEntry.id, _TRUNCATE);
            memcpy(chk.expectedSha256, hostEntry.dllSha256, 32u);
            ioPendingChecks.push_back(chk);
            return MOD_SYNC_CLIENT_MISSING;
        }
    }

    // Anti-RCE invariant: custom local unsigned / offline DLLs are NEVER transferred raw!
    char msg[256] = {};
    _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                Tr("Отсутствует DLL-мод Хоста: %s.dll (SHA-256: %.8s...)",
                   "Missing required Host DLL plugin: %s.dll (SHA-256: %.8s...)"),
                hostEntry.id, hostHex);
    SetModErrOut(errOut, errSize, msg);
    return MOD_SYNC_CLIENT_ERROR;
}

static bool StageVerifiedClientPluginInis(const std::vector<ModSyncPluginManifestItem>& items,
                                          const std::filesystem::path& sessionIniDir,
                                          char* errOut, size_t errSize)
{
    std::error_code ec;
    const std::filesystem::path normSessionIniDir = sessionIniDir.lexically_normal();
    std::filesystem::remove_all(sessionIniDir, ec);
    std::filesystem::create_directories(sessionIniDir, ec);
    if (!std::filesystem::is_directory(sessionIniDir, ec)) {
        SetModErrOut(errOut, errSize, "failed creating .mp_session_ini directory");
        return false;
    }

    for (const auto& item : items) {
        if (PluginConflict_IsBlockedPluginId(item.entry.id) ||
            _stricmp(item.entry.id, "RepublicMP") == 0) {
            continue;
        }
        const std::filesystem::path iniFile = sessionIniDir / (std::string(item.entry.id) + ".ini");
        if (iniFile.lexically_normal().parent_path() != normSessionIniDir) {
            std::filesystem::remove_all(sessionIniDir, ec);
            SetModErrOut(errOut, errSize, "invalid plugin config path");
            return false;
        }
        FILE* f = nullptr;
        if (fopen_s(&f, iniFile.string().c_str(), "wb") != 0 || !f) {
            std::filesystem::remove_all(sessionIniDir, ec);
            SetModErrOut(errOut, errSize, "failed writing plugin config file");
            return false;
        }
        const bool writeOk = item.iniBytes.empty() ||
                             (fwrite(item.iniBytes.data(), 1, item.iniBytes.size(), f) == item.iniBytes.size());
        if (fclose(f) != 0 || !writeOk) {
            std::filesystem::remove_all(sessionIniDir, ec);
            SetModErrOut(errOut, errSize, "failed flushing plugin config file");
            return false;
        }
    }
    return true;
}

static ModSyncClientResult VerifyAndStageClientPluginItems(
    const std::vector<ModSyncPluginManifestItem>& items,
    const char* explicitEnabledCsv,
    const char* baseDirOverride,
    std::filesystem::path& outSessionIniDir,
    std::string& outCanonicalEnabledCsv,
    std::vector<WireModEntry>& outMissingPluginWorkshopMods,
    char* errOut, size_t errSize)
{
    outSessionIniDir.clear();
    outCanonicalEnabledCsv.clear();
    outMissingPluginWorkshopMods.clear();

    char baseDir[MAX_PATH] = {};
    char pluginDir[MAX_PATH] = {};
    if (!ResolvePluginBaseDir(baseDirOverride, baseDir, sizeof(baseDir)) ||
        !ResolvePluginDllDir(baseDirOverride, pluginDir, sizeof(pluginDir))) {
        SetModErrOut(errOut, errSize, "failed to resolve plugin base directory");
        return MOD_SYNC_CLIENT_ERROR;
    }

    const std::filesystem::path sessionIniDir = std::filesystem::path(baseDir) / "plugins" / ".mp_session_ini";
    std::error_code ec;
    auto cleanupSessionIni = [&]() {
        std::filesystem::remove_all(sessionIniDir, ec);
    };

    if (items.size() > MODSYNC_MAX_PLUGIN_COUNT) {
        cleanupSessionIni();
        SetModErrOut(errOut, errSize, "plugin count exceeds RPMPMOD4 maximum (32)");
        return MOD_SYNC_CLIENT_ERROR;
    }

    std::vector<std::string> seenIds;
    size_t totalIniBytes = 0;
    for (const auto& item : items) {
        if (!ValidateNextPluginEntryV4(item.entry, seenIds, &totalIniBytes, errOut, errSize)) {
            cleanupSessionIni();
            return MOD_SYNC_CLIENT_ERROR;
        }
        if (item.iniBytes.size() != static_cast<size_t>(item.entry.iniByteSize)) {
            cleanupSessionIni();
            SetModErrOut(errOut, errSize, "plugin .ini byte vector length mismatch");
            return MOD_SYNC_CLIENT_ERROR;
        }
    }

    if (!ValidateEnabledCsvAgainstPluginEntries(explicitEnabledCsv, items, outCanonicalEnabledCsv, errOut, errSize)) {
        cleanupSessionIni();
        return MOD_SYNC_CLIENT_ERROR;
    }

    const bool allowServiceLookup = (baseDirOverride == nullptr || baseDirOverride[0] == '\0');
    std::vector<PendingWorkshopPluginVerifyEntry> newPendingChecks;
    for (const auto& item : items) {
        if (PluginConflict_IsBlockedPluginId(item.entry.id) ||
            _stricmp(item.entry.id, "RepublicMP") == 0) {
            continue;
        }
        const ModSyncClientResult vres = VerifySingleClientPluginItem(
            item.entry, baseDir, baseDirOverride, pluginDir, allowServiceLookup,
            outMissingPluginWorkshopMods, newPendingChecks, errOut, errSize);
        if (vres == MOD_SYNC_CLIENT_ERROR) {
            cleanupSessionIni();
            return MOD_SYNC_CLIENT_ERROR;
        }
    }

    if (!outMissingPluginWorkshopMods.empty()) {
        cleanupSessionIni();
        LockMods();
        g_pendingWorkshopPluginChecks = std::move(newPendingChecks);
        UnlockMods();
        return MOD_SYNC_CLIENT_MISSING;
    }

    if (!StageVerifiedClientPluginInis(items, sessionIniDir, errOut, errSize)) {
        return MOD_SYNC_CLIENT_ERROR;
    }
    outSessionIniDir = sessionIniDir;
    return MOD_SYNC_CLIENT_OK;
}

static bool SendPluginEntriesV4(SOCKET sock, const std::vector<ModSyncPluginManifestItem>& items,
                                char* errOut, size_t errSize)
{
    for (const auto& item : items) {
        if (!NetworkSendExact(sock, &item.entry, sizeof(item.entry)) ||
            (item.entry.iniByteSize > 0 &&
             !NetworkSendExact(sock, item.iniBytes.data(), item.entry.iniByteSize))) {
            SetModErrOut(errOut, errSize, "lost connection sending RPMPMOD4 plugin entries");
            return false;
        }
    }
    return true;
}

static bool ReceivePluginEntriesV4FromSocket(SOCKET sock, uint32_t pluginCount,
                                             std::vector<ModSyncPluginManifestItem>& outItems,
                                             char* errOut, size_t errSize)
{
    outItems.clear();
    if (pluginCount > MODSYNC_MAX_PLUGIN_COUNT) {
        SetModErrOut(errOut, errSize, "plugin count exceeds RPMPMOD4 maximum (32)");
        return false;
    }
    outItems.reserve(pluginCount);
    std::vector<std::string> seenIds;
    size_t totalIniBytes = 0;
    for (uint32_t i = 0; i < pluginCount; ++i) {
        ModSyncPluginManifestItem item = {};
        if (!NetworkRecvExact(sock, &item.entry, sizeof(item.entry))) {
            SetModErrOut(errOut, errSize, "lost connection receiving RPMPMOD4 plugin header");
            return false;
        }
        if (!ValidateNextPluginEntryV4(item.entry, seenIds, &totalIniBytes, errOut, errSize)) {
            return false;
        }
        item.iniBytes.resize(item.entry.iniByteSize);
        if (item.entry.iniByteSize > 0 &&
            !NetworkRecvExact(sock, item.iniBytes.data(), item.entry.iniByteSize)) {
            SetModErrOut(errOut, errSize, "lost connection receiving RPMPMOD4 plugin .ini payload");
            return false;
        }
        outItems.push_back(std::move(item));
    }
    return true;
}

bool ModSync_SerializeRpmpMod4PluginsForTest(uint32_t packMode,
                                             const WireModEntry* mods, uint32_t modCount,
                                             const ModSyncPluginManifestItem* plugins, uint32_t pluginCount,
                                             std::vector<uint8_t>& outFrame,
                                             char* errOut, size_t errSize)
{
    outFrame.clear();
    SetModErrOut(errOut, errSize, "");
    if (modCount > MODSYNC_MAX_MOD_COUNT || (modCount > 0 && !mods)) {
        SetModErrOut(errOut, errSize, "invalid modCount in RPMPMOD4 serializer");
        return false;
    }
    if (pluginCount > MODSYNC_MAX_PLUGIN_COUNT || (pluginCount > 0 && !plugins)) {
        SetModErrOut(errOut, errSize, "invalid pluginCount in RPMPMOD4 serializer");
        return false;
    }

    std::vector<std::string> seenIds;
    size_t totalIniBytes = 0;
    std::string enabledCsv;
    for (uint32_t i = 0; i < pluginCount; ++i) {
        WirePluginEntryV4 normalized = plugins[i].entry;
        if (normalized.iniByteSize == 0 && !plugins[i].iniBytes.empty()) {
            if (plugins[i].iniBytes.size() > MODSYNC_MAX_PLUGIN_INI_BYTES) {
                SetModErrOut(errOut, errSize, "plugin .ini payload exceeds 64 KB limit");
                return false;
            }
            normalized.iniByteSize = static_cast<uint32_t>(plugins[i].iniBytes.size());
        }
        if (plugins[i].iniBytes.size() != static_cast<size_t>(normalized.iniByteSize)) {
            SetModErrOut(errOut, errSize, "plugin .ini size mismatch in RPMPMOD4 serializer");
            return false;
        }
        if (!ValidateNextPluginEntryV4(normalized, seenIds, &totalIniBytes, errOut, errSize)) {
            return false;
        }
        if (!PluginConflict_IsBlockedPluginId(normalized.id)) {
            if (!enabledCsv.empty()) enabledCsv += ",";
            enabledCsv += normalized.id;
        }
    }
    if (enabledCsv.size() >= sizeof(WireModManifestHeader::enabledPluginsCsv)) {
        SetModErrOut(errOut, errSize, "enabledPluginsCsv exceeds 255 bytes");
        return false;
    }

    WireModManifestHeader hdr = {};
    memcpy(hdr.magic, "RPMPMOD4", 8u);
    hdr.packMode = packMode;
    hdr.modCount = modCount;
    hdr.pluginCount = pluginCount;
    strncpy_s(hdr.enabledPluginsCsv, sizeof(hdr.enabledPluginsCsv), enabledCsv.c_str(), _TRUNCATE);

    const size_t totalBytes = sizeof(hdr) +
                              static_cast<size_t>(modCount) * sizeof(WireModEntry) +
                              static_cast<size_t>(pluginCount) * sizeof(WirePluginEntryV4) +
                              totalIniBytes;
    outFrame.resize(totalBytes);
    uint8_t* dst = outFrame.data();
    memcpy(dst, &hdr, sizeof(hdr));
    dst += sizeof(hdr);
    if (modCount > 0) {
        memcpy(dst, mods, static_cast<size_t>(modCount) * sizeof(WireModEntry));
        dst += static_cast<size_t>(modCount) * sizeof(WireModEntry);
    }
    for (uint32_t i = 0; i < pluginCount; ++i) {
        WirePluginEntryV4 entry = plugins[i].entry;
        entry.iniByteSize = static_cast<uint32_t>(plugins[i].iniBytes.size());
        memcpy(dst, &entry, sizeof(entry));
        dst += sizeof(entry);
        if (!plugins[i].iniBytes.empty()) {
            memcpy(dst, plugins[i].iniBytes.data(), plugins[i].iniBytes.size());
            dst += plugins[i].iniBytes.size();
        }
    }
    return true;
}

bool ModSync_ParseAndValidateRpmpMod4PluginsForTest(const void* frameData, size_t frameLen,
                                                    WireModManifestHeader* outHdr,
                                                    std::vector<WireModEntry>* outMods,
                                                    std::vector<ModSyncPluginManifestItem>& outPlugins,
                                                    char* errOut, size_t errSize)
{
    outPlugins.clear();
    if (outMods) outMods->clear();
    SetModErrOut(errOut, errSize, "");
    if (!frameData || frameLen < sizeof(WireModManifestHeader)) {
        SetModErrOut(errOut, errSize, "truncated RPMPMOD4 manifest header");
        return false;
    }

    const uint8_t* cur = static_cast<const uint8_t*>(frameData);
    size_t rem = frameLen;

    WireModManifestHeader hdr = {};
    memcpy(&hdr, cur, sizeof(hdr));
    cur += sizeof(hdr);
    rem -= sizeof(hdr);

    if (!ValidateRpmpMod4Header(hdr, errOut, errSize)) {
        return false;
    }

    const size_t modsBytes = static_cast<size_t>(hdr.modCount) * sizeof(WireModEntry);
    if (rem < modsBytes) {
        SetModErrOut(errOut, errSize, "truncated RPMPMOD4 mod entries");
        return false;
    }
    if (outMods && hdr.modCount > 0) {
        outMods->resize(hdr.modCount);
        memcpy(outMods->data(), cur, modsBytes);
        for (auto& wm : *outMods) {
            wm.title[sizeof(wm.title) - 1] = '\0';
        }
    }
    cur += modsBytes;
    rem -= modsBytes;

    outPlugins.reserve(hdr.pluginCount);
    std::vector<std::string> seenIds;
    size_t totalIniBytes = 0;
    for (uint32_t i = 0; i < hdr.pluginCount; ++i) {
        if (rem < sizeof(WirePluginEntryV4)) {
            outPlugins.clear();
            SetModErrOut(errOut, errSize, "truncated RPMPMOD4 plugin entry header");
            return false;
        }
        ModSyncPluginManifestItem item = {};
        memcpy(&item.entry, cur, sizeof(item.entry));
        cur += sizeof(item.entry);
        rem -= sizeof(item.entry);

        if (!ValidateNextPluginEntryV4(item.entry, seenIds, &totalIniBytes, errOut, errSize)) {
            outPlugins.clear();
            return false;
        }
        if (rem < static_cast<size_t>(item.entry.iniByteSize)) {
            outPlugins.clear();
            SetModErrOut(errOut, errSize, "truncated RPMPMOD4 plugin .ini payload");
            return false;
        }
        item.iniBytes.resize(item.entry.iniByteSize);
        if (item.entry.iniByteSize > 0) {
            memcpy(item.iniBytes.data(), cur, item.entry.iniByteSize);
            cur += item.entry.iniByteSize;
            rem -= item.entry.iniByteSize;
        }
        outPlugins.push_back(std::move(item));
    }

    if (rem != 0) {
        outPlugins.clear();
        SetModErrOut(errOut, errSize, "unexpected trailing bytes after RPMPMOD4 manifest");
        return false;
    }

    std::string canonicalCsv;
    if (!ValidateEnabledCsvAgainstPluginEntries(hdr.enabledPluginsCsv, outPlugins, canonicalCsv, errOut, errSize)) {
        outPlugins.clear();
        return false;
    }
    if (outHdr) *outHdr = hdr;
    return true;
}

static void ScheduleSessionWorkshopFilterLocked(const std::vector<uint64_t>& allowedIds)
{
    g_sessionAllowedIds = allowedIds;
    std::sort(g_sessionAllowedIds.begin(), g_sessionAllowedIds.end());
    g_sessionFilterActive = true;
    g_pendingMgrAction = MGR_ACTION_APPLY;
    UpdatePendingMainThreadWorkLocked();
}

static std::string FilterBlockedPluginsCsv(const std::string& csv, std::vector<std::string>* outFilteredIds)
{
    if (outFilteredIds) outFilteredIds->clear();
    std::string out;
    size_t start = 0;
    while (start <= csv.size()) {
        const size_t comma = csv.find(',', start);
        size_t segStart = start;
        size_t segEnd = (comma == std::string::npos) ? csv.size() : comma;
        while (segStart < segEnd && (csv[segStart] == ' ' || csv[segStart] == '\t')) ++segStart;
        while (segEnd > segStart && (csv[segEnd - 1] == ' ' || csv[segEnd - 1] == '\t')) --segEnd;
        if (segEnd > segStart) {
            const std::string tok = csv.substr(segStart, segEnd - segStart);
            if (PluginConflict_IsBlockedPluginId(tok.c_str())) {
                if (outFilteredIds) outFilteredIds->push_back(tok);
            } else {
                if (!out.empty()) out.push_back(',');
                out.append(tok);
            }
        }
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return out;
}

static void ExecutePluginOverrideCall(const std::string& iniDir, const std::string& enabledCsv)
{
    EnsurePluginManagerServices();
    if (g_pluginMgrV2) {
        g_pluginMgrV2->setSessionOverrideV2(iniDir.c_str(), enabledCsv.c_str());
        if (g_pluginMgrV2->reloadActiveSessionPlugins) {
            g_pluginMgrV2->reloadActiveSessionPlugins();
        }
        PluginConflict_RefreshUserPluginRanges(g_host);
    } else if (g_pluginMgr) {
        g_pluginMgr->setSessionOverride(iniDir.c_str(), enabledCsv.c_str());
    }
}

static void ExecutePluginClearCall(const std::string& clearIniDir)
{
    EnsurePluginManagerServices();
    if (g_pluginMgrV2) {
        g_pluginMgrV2->clearSessionOverrideV2();
        PluginConflict_RefreshUserPluginRanges(g_host);
    } else if (g_pluginMgr) {
        g_pluginMgr->clearSessionOverride();
    }
    if (!clearIniDir.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path(clearIniDir), ec);
    }
}

static void ApplyPendingPluginOverrideOnMainThread()
{
    bool doClear = false;
    bool doApply = false;
    std::string iniDir;
    std::string clearIniDir;
    std::string enabledCsv;
    std::vector<std::string> filteredOverrideIds;

    LockMods();
    if (g_pendingPluginClear) {
        doClear = true;
        clearIniDir = g_pendingClearSessionIniDir;
        g_pendingClearSessionIniDir.clear();
        g_pendingPluginClear = false;
        g_pendingPluginOverride = false;
        g_sessionPluginsOverridden = false;
        g_directMainThreadOverrideActive = false;
        g_pendingPluginIniDir.clear();
        g_pendingPluginEnabledCsv.clear();
    } else if (g_pendingPluginOverride && g_sessionFilterActive) {
        doApply = true;
        iniDir = g_pendingPluginIniDir;
        enabledCsv = FilterBlockedPluginsCsv(g_pendingPluginEnabledCsv, &filteredOverrideIds);
        g_activeSessionIniDir = iniDir;
        g_activeSessionPluginsCsv = enabledCsv;
        g_sessionPluginsOverridden = true;
        g_pendingPluginOverride = false;
    }
    UpdatePendingMainThreadWorkLocked();
    UnlockMods();

    LogBlockedModSyncPluginList("override", filteredOverrideIds);

    if (doClear) {
        ExecutePluginClearCall(clearIniDir);
    } else if (doApply) {
        ExecutePluginOverrideCall(iniDir, enabledCsv);
    }
}

ModSyncClientResult ModSync_VerifyClientPluginManifestForTest(const ModSyncPluginManifestItem* plugins,
                                                              size_t pluginCount,
                                                              const char* clientBaseDir,
                                                              char* errOut, size_t errSize,
                                                              bool applySessionOverride)
{
    SetModErrOut(errOut, errSize, "");
    if (pluginCount > 0 && !plugins) {
        SetModErrOut(errOut, errSize, "null plugins pointer with non-zero count");
        return MOD_SYNC_CLIENT_ERROR;
    }

    std::vector<ModSyncPluginManifestItem> items;
    if (pluginCount > 0) {
        items.assign(plugins, plugins + pluginCount);
    }
    std::filesystem::path sessionIniDir;
    std::string canonicalCsv;
    std::vector<WireModEntry> missingWsMods;
    const ModSyncClientResult res = VerifyAndStageClientPluginItems(
        items, nullptr, clientBaseDir, sessionIniDir, canonicalCsv, missingWsMods, errOut, errSize);
    if (res == MOD_SYNC_CLIENT_MISSING) {
        ModSync_QueueDownloadConsent(missingWsMods, 0, false);
        if (errOut && errSize > 0 && !errOut[0]) {
            _snprintf_s(errOut, errSize, _TRUNCATE, "%zu", missingWsMods.size());
        }
        return MOD_SYNC_CLIENT_MISSING;
    }
    if (res != MOD_SYNC_CLIENT_OK) {
        return res;
    }

    std::vector<std::string> filteredOverrideIds;
    const std::string cleanCsv = FilterBlockedPluginsCsv(canonicalCsv, &filteredOverrideIds);
    LogBlockedModSyncPluginList("override", filteredOverrideIds);
    (void)ModSync_CollectPluginOwnedWipModsAtRoot(clientBaseDir, cleanCsv.c_str(), nullptr, 0, true);

    LockMods();
    g_activeSessionIniDir = sessionIniDir.string();
    g_activeSessionPluginsCsv = cleanCsv;
    g_sessionPluginsOverridden = true;
    g_pendingPluginClear = false;
    if (applySessionOverride) {
        g_directMainThreadOverrideActive = true;
        g_pendingPluginOverride = false;
    } else {
        g_sessionFilterActive = true;
        g_pendingPluginOverride = true;
        g_pendingPluginIniDir = sessionIniDir.string();
        g_pendingPluginEnabledCsv = cleanCsv;
    }
    UpdatePendingMainThreadWorkLocked();
    UnlockMods();

    if (applySessionOverride) {
        ExecutePluginOverrideCall(sessionIniDir.string(), cleanCsv);
    }
    return MOD_SYNC_CLIENT_OK;
}

void ModSync_GetActiveSessionPluginsCsvForTest(char* outCsv, size_t outCap)
{
    if (!outCsv || outCap == 0) return;
    outCsv[0] = '\0';
    LockMods();
    strncpy_s(outCsv, outCap, g_activeSessionPluginsCsv.c_str(), _TRUNCATE);
    UnlockMods();
}

int ModSync_GetActiveThirdPartyPluginCount(int* outNonSdkCount, uint32_t* outCombinedRiskFlags)
{
    if (outNonSdkCount) *outNonSdkCount = 0;
    if (outCombinedRiskFlags) *outCombinedRiskFlags = 0u;

    char coopCsv[2048] = {};
    QueryCoopRegisteredPluginsCsv(coopCsv, sizeof(coopCsv));
    EnsurePluginManagerServices();

    int totalActive = 0;
    int nonSdkActive = 0;
    uint32_t combinedRisk = 0u;

    if (g_pluginMgrV2) {
        const int n = g_pluginMgrV2->count();
        for (int i = 0; i < n; ++i) {
            TsmPluginExtInfo ext = {};
            ext.structSize = sizeof(ext);
            if (!g_pluginMgrV2->getExtInfo(i, &ext) || !ext.id[0]) continue;
            if (_stricmp(ext.id, "RepublicMP") == 0 || PluginConflict_IsBlockedPluginId(ext.id)) continue;
            if (ext.effectiveEnabled == 0) continue;
            ++totalActive;
            if (!CsvContainsPluginId(coopCsv, ext.id)) {
                ++nonSdkActive;
                combinedRisk |= ext.riskFlags;
            }
        }
    } else if (g_pluginMgr) {
        const int n = g_pluginMgr->count();
        for (int i = 0; i < n; ++i) {
            char id[64] = {};
            char ini[260] = {};
            int locEn = 0, effEn = 0;
            if (!g_pluginMgr->getInfo(i, id, sizeof(id), ini, sizeof(ini), &locEn, &effEn) || !id[0]) continue;
            if (_stricmp(id, "RepublicMP") == 0 || PluginConflict_IsBlockedPluginId(id)) continue;
            if (effEn == 0) continue;
            ++totalActive;
            if (!CsvContainsPluginId(coopCsv, id)) {
                ++nonSdkActive;
            }
        }
    }

    if (outNonSdkCount) *outNonSdkCount = nonSdkActive;
    if (outCombinedRiskFlags) *outCombinedRiskFlags = combinedRisk;
    return totalActive;
}

int ModSync_QuarantineNonSdkSessionPlugins(void)
{
    char coopCsv[2048] = {};
    QueryCoopRegisteredPluginsCsv(coopCsv, sizeof(coopCsv));
    EnsurePluginManagerServices();

    int quarantined = 0;
    if (g_pluginMgrV2 && g_pluginMgrV2->quarantineNonCoopPlugins) {
        quarantined = g_pluginMgrV2->quarantineNonCoopPlugins(coopCsv);
        PluginConflict_RefreshUserPluginRanges(g_host);
    } else if (g_pluginMgr) {
        std::string keptCsv;
        const int n = g_pluginMgr->count();
        for (int i = 0; i < n; ++i) {
            char id[64] = {};
            char ini[260] = {};
            int locEn = 0, effEn = 0;
            if (!g_pluginMgr->getInfo(i, id, sizeof(id), ini, sizeof(ini), &locEn, &effEn) || !id[0]) continue;
            if (_stricmp(id, "RepublicMP") == 0 || PluginConflict_IsBlockedPluginId(id) || effEn == 0) continue;
            if (CsvContainsPluginId(coopCsv, id)) {
                if (!keptCsv.empty()) keptCsv += ",";
                keptCsv += id;
            } else {
                ++quarantined;
            }
        }
        if (quarantined > 0) {
            char baseDir[MAX_PATH] = {};
            std::string iniDir;
            if (ResolvePluginBaseDir(nullptr, baseDir, sizeof(baseDir))) {
                iniDir = (std::filesystem::path(baseDir) / "plugins" / ".mp_session_ini").string();
            }
            g_pluginMgr->setSessionOverride(iniDir.c_str(), keptCsv.c_str());
        }
    }

    if (quarantined > 0) {
        LockMods();
        g_sessionPluginsOverridden = true;
        std::string filteredActive;
        const std::string prevCsv = g_activeSessionPluginsCsv;
        size_t pos = 0;
        while (pos <= prevCsv.size()) {
            const size_t comma = prevCsv.find(',', pos);
            const std::string tok = prevCsv.substr(pos, (comma == std::string::npos) ? std::string::npos : (comma - pos));
            if (!tok.empty() && CsvContainsPluginId(coopCsv, tok.c_str())) {
                if (!filteredActive.empty()) filteredActive += ",";
                filteredActive += tok;
            }
            if (comma == std::string::npos) break;
            pos = comma + 1;
        }
        g_activeSessionPluginsCsv = filteredActive;
        UnlockMods();
        DiagLog_Printf("MOD_SYNC", "Quarantined %d non-SDK third-party DLL plugin(s) for active session (SDK=[%s])",
                       quarantined, coopCsv);
    }
    return quarantined;
}

bool ModSync_HasPendingMainThreadWork()
{
    return g_hasPendingMainThreadWork.load(std::memory_order_acquire) ||
           Determinism_IsCoopWorkshopConfigOverrideArmed() ||
           (g_pendingJointBboxSanitizePostLoad.load(std::memory_order_acquire) && !IsWorldLoadPending());
}

void ModSync_TickMainThread()
{
    if (!IsWorldLoadPending()) {
        Determinism_EndCoopWorkshopConfigOverrideForLoad(g_exeBase);
        (void)g_pendingJointBboxSanitizePostLoad.exchange(false, std::memory_order_acq_rel);
        if (g_exeBase) {
            (void)Purchase_SanitizeVehicleTypeJointBboxes(g_exeBase);
        }
    }
    if (Determinism_WorldLoading()) return;
    LockMods();
    const bool needApplyDlcMask = (g_pendingMgrAction == MGR_ACTION_APPLY && g_sessionFilterActive);
    UnlockMods();
    if (needApplyDlcMask) {
        SyncEngineDlcMaskFromSession();
    }
    bool restoreDlc = false;
    LockMods();
    const PendingWorkshopMgrAction action = g_pendingMgrAction;
    if (action != MGR_ACTION_NONE) {
        if (void* mgrPtr = SafeGetEngineWorkshopMgr()) {
            if (action == MGR_ACTION_RESTORE || !g_sessionFilterActive) {
                SafeRestoreWorkshopMgr(mgrPtr, &g_hiddenTailCount);
            } else if (action == MGR_ACTION_APPLY && g_sessionFilterActive) {
                ApplySessionWorkshopFilterAndLogLocked(mgrPtr);
            }
        }
        restoreDlc = (action == MGR_ACTION_RESTORE || !g_sessionFilterActive);
        g_pendingMgrAction = MGR_ACTION_NONE;
    }
    UpdatePendingMainThreadWorkLocked();
    UnlockMods();
    ApplyPendingPluginOverrideOnMainThread();
    if (restoreDlc) {
        ModSync_RestoreSessionDlcMask(g_exeBase);
    }
}

static std::string FormatModIdSample(const std::vector<WireModEntry>& mods, size_t maxShown)
{
    std::string idList;
    const size_t limit = mods.size() < maxShown ? mods.size() : maxShown;
    for (size_t i = 0; i < limit; ++i) {
        if (!idList.empty()) idList += ", ";
        char num[32] = {};
        _snprintf_s(num, sizeof(num), _TRUNCATE, "%llu", (unsigned long long)mods[i].id);
        idList += num;
    }
    if (mods.size() > limit) {
        char more[32] = {};
        _snprintf_s(more, sizeof(more), _TRUNCATE, " (+%zu)", mods.size() - limit);
        idList += more;
    }
    return idList;
}

static void RecordOfflineMissingModsWarning(const std::vector<WireModEntry>& missingMods, const char* contextTag)
{
    const std::string idList = FormatModIdSample(missingMods, 4);
    char warnBuf[256] = {};
    _snprintf_s(warnBuf, sizeof(warnBuf), _TRUNCATE,
                Tr("Steam Workshop недоступен: отсутствуют %zu модов [%s]",
                   "Steam Workshop offline: missing %zu required mod(s) [%s]"),
                missingMods.size(), idList.c_str());

    LockMods();
    SetOfflineWarningLocked(warnBuf);
    UnlockMods();

    DiagLog_Printf("MOD_SYNC", "[%s] %s", contextTag, warnBuf);
    SaveStatus("[%s] %s", contextTag, warnBuf);
    TwoStates_AddToast(warnBuf, 2);
}

// ---------------------------------------------------------------------------
// Pre-Save Handshake Protocol
// ---------------------------------------------------------------------------

void ModSync_BeforeWorldLoad(bool isHostStart, const char* saveDir)
{
    ModSync_SanitizeEarlyStartYearOnSaveLoad(g_exeBase);
    if (IsWorldLoadPending()) {
        g_pendingJointBboxSanitizePostLoad.store(true, std::memory_order_release);
    }
    if (g_exeBase) {
        (void)Purchase_SanitizeVehicleTypeJointBboxes(g_exeBase);
    }
    SyncEngineDlcMaskFromSession();
    ApplyPendingPluginOverrideOnMainThread();
    if (isHostStart) {
        LockMods();
        SetOfflineWarningLocked(nullptr);
        UnlockMods();

        ModSync_RefreshCatalog();
        std::vector<uint64_t> saveIds;
        if (saveDir && saveDir[0]) {
            InspectSaveModsInternal(saveDir, saveIds);
        }

        // If Host lacks mods from save (and isn't in Vanilla Only mode), request download consent when online
        if (!saveIds.empty() && ModSync_GetPackMode() != MOD_PACK_VANILLA_ONLY) {
            std::vector<WireModEntry> missingSaveMods;
            for (uint64_t id : saveIds) {
                char folder[MAX_PATH] = {};
                bool isWip = false;
                if (!FindLocalModFolder(id, folder, sizeof(folder), &isWip)) {
                    WireModEntry wm = {};
                    wm.id = id;
                    wm.isWip = 0;
                    wm.itemType = WORKSHOP_ITEMTYPE_UNKNOWN;
                    _snprintf_s(wm.title, sizeof(wm.title), _TRUNCATE, "Save Mod #%llu", (unsigned long long)id);
                    missingSaveMods.push_back(wm);
                }
            }
            if (!missingSaveMods.empty()) {
                if (IsEffectiveUgcOnline()) {
                    ModSync_QueueDownloadConsent(missingSaveMods, 0, true);
                } else {
                    RecordOfflineMissingModsWarning(missingSaveMods, "HOST");
                }
            }
        }

        LockMods();
        BuildHostActiveModListLocked(saveIds, g_sessionAllowedIds,
                                     g_lastAppliedDlcCommonMask, g_sessionDlcMaskApplied);
        g_sessionFilterActive = true;
        if (g_inWorkshopRefreshHook) {
            g_pendingHostSaveIds = saveIds;
            g_rebuildHostActiveOnRefresh = true;
        } else if (void* mgrPtr = SafeGetEngineWorkshopMgr()) {
            ApplySessionWorkshopFilterAndLogLocked(mgrPtr);
            g_pendingMgrAction = MGR_ACTION_NONE;
            UpdatePendingMainThreadWorkLocked();
        }
        UnlockMods();
        return;
    }

    if (g_inWorkshopRefreshHook) {
        return;
    }

    void* mgrPtr = SafeGetEngineWorkshopMgr();
    if (mgrPtr) {
        LockMods();
        if (g_sessionFilterActive) {
            ApplySessionWorkshopFilterAndLogLocked(mgrPtr);
        } else if (g_hiddenTailCount > 0) {
            SafeRestoreWorkshopMgr(mgrPtr, &g_hiddenTailCount);
        }
        g_pendingMgrAction = MGR_ACTION_NONE;
        UpdatePendingMainThreadWorkLocked();
        UnlockMods();
    }
}

static void LogLoadedWorkshopPlugins(const char* roleTag)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) return;

    MODULEENTRY32W me = {};
    me.dwSize = sizeof(me);
    std::string listStr;
    size_t count = 0;
    if (Module32FirstW(snap, &me)) {
        do {
            char modName[260] = {};
            ConvertUtf16ToUtf8(me.szModule, modName, sizeof(modName));
            if (_stricmp(modName, "RepublicMP.dll") == 0) continue;

            char pathBuf[MAX_PATH * 2] = {};
            ConvertUtf16ToUtf8(me.szExePath, pathBuf, sizeof(pathBuf));
            std::string path(pathBuf);
            for (char& ch : path) {
                if (ch == '\\') ch = '/';
                else if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
            }
            const size_t pos = path.find("/workshop/content/784150/");
            if (pos == std::string::npos) continue;
            const char* idStart = path.c_str() + pos + 25;
            const uint64_t wsId = _strtoui64(idStart, nullptr, 10);
            if (IsRepublicMpSelfId(wsId)) continue;
            char entry[300] = {};
            _snprintf_s(entry, sizeof(entry), _TRUNCATE, "%llu:%s", (unsigned long long)wsId, modName);
            if (!listStr.empty()) listStr += ",";
            listStr += entry;
            ++count;
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    if (count > 0) {
        DiagLog_Printf("MOD_SYNC", "[%s] Loaded Workshop DLL plugin(s) (%zu): [%s]",
                       roleTag ? roleTag : "SESSION", count, listStr.c_str());
    }
}

static void ResolveSaveDirForInspection(const char* saveDir, char* outResolved, size_t outCap)
{
    if (!outResolved || outCap == 0) return;
    outResolved[0] = '\0';
    if (!saveDir || !saveDir[0]) return;
    if (strchr(saveDir, '\\') || strchr(saveDir, '/')) {
        strncpy_s(outResolved, outCap, saveDir, _TRUNCATE);
        return;
    }
    char rootDir[MAX_PATH] = {};
    if (!GetExeRootDir(rootDir, sizeof(rootDir))) return;
    const bool bankMounted = TwoStates_IsCoopBankMounted();
    const char* primaryBank = bankMounted ? "save" : "save_coop";
    const char* fallbackBank = bankMounted ? "save_coop" : "save";
    _snprintf_s(outResolved, outCap, _TRUNCATE, "%s\\media_soviet\\%s\\%s", rootDir, primaryBank, saveDir);
    if (GetFileAttributesA(outResolved) == INVALID_FILE_ATTRIBUTES) {
        _snprintf_s(outResolved, outCap, _TRUNCATE, "%s\\media_soviet\\%s\\%s", rootDir, fallbackBank, saveDir);
    }
}

static bool BuildHostManifestSnapshotLocked(const std::vector<uint64_t>& saveIds,
                                            uint32_t commonDlcMask, bool dlcFiltered,
                                            SessionModManifestSnapshot* outSnap,
                                            std::vector<std::string>* outFilteredPluginIds,
                                            char* errOut, size_t errSize)
{
    if (!outSnap) return false;
    *outSnap = SessionModManifestSnapshot{};

    BuildHostActiveModListLocked(saveIds, outSnap->activeModIds, commonDlcMask, dlcFiltered);
    outSnap->mods.reserve(outSnap->activeModIds.size());
    for (uint64_t id : outSnap->activeModIds) {
        WireModEntry wm = {};
        wm.id = id;
        wm.itemType = static_cast<uint8_t>(WORKSHOP_ITEMTYPE_UNKNOWN);
        _snprintf_s(wm.title, sizeof(wm.title), _TRUNCATE, "Mod #%llu", static_cast<unsigned long long>(id));
        bool authoritativeNonWip = false;
        bool matchedCatalog = false;
        for (const auto& m : g_mods) {
            if (m.id == id) {
                matchedCatalog = true;
                wm.isWip = m.isWip ? 1 : 0;
                wm.itemType = static_cast<uint8_t>(m.itemType);
                strncpy_s(wm.title, sizeof(wm.title), m.title, _TRUNCATE);
                if (m.fromEngineMgr && !m.isWip) {
                    authoritativeNonWip = true;
                }
                break;
            }
        }
        bool diskWip = false;
        char folder[MAX_PATH] = {};
        if (!authoritativeNonWip && FindLocalModFolder(id, folder, sizeof(folder), &diskWip)) {
            wm.isWip = diskWip ? 1 : 0;
            if (!matchedCatalog && folder[0]) {
                int parsedType = WORKSHOP_ITEMTYPE_UNKNOWN;
                const std::filesystem::path cfgPath = std::filesystem::path(folder) / "workshopconfig.ini";
                ReadWorkshopConfigBasic(cfgPath.string().c_str(), wm.title, sizeof(wm.title), &parsedType);
                if (parsedType != WORKSHOP_ITEMTYPE_UNKNOWN) {
                    wm.itemType = static_cast<uint8_t>(parsedType);
                }
            }
        }
        outSnap->mods.push_back(wm);
    }

    std::string enabledCsv;
    std::vector<std::string> localFiltered;
    std::vector<std::string>& filteredRef = outFilteredPluginIds ? *outFilteredPluginIds : localFiltered;
    if (!CollectHostPluginsV4Locked(enabledCsv, outSnap->plugins, filteredRef, errOut, errSize)) {
        return false;
    }

    outSnap->header = WireModManifestHeader{};
    memcpy(outSnap->header.magic, "RPMPMOD4", 8u);
    outSnap->header.packMode = ModSync_EncodeWirePackMode(g_packMode, g_hostDlcMask);
    outSnap->header.modCount = static_cast<uint32_t>(outSnap->mods.size());
    outSnap->header.pluginCount = static_cast<uint32_t>(outSnap->plugins.size());
    strncpy_s(outSnap->header.enabledPluginsCsv, sizeof(outSnap->header.enabledPluginsCsv),
              enabledCsv.c_str(), _TRUNCATE);
    outSnap->commonDlcMask = commonDlcMask;
    outSnap->dlcFiltered = dlcFiltered;
    outSnap->valid = true;
    return true;
}

void ModSync_LockSessionDlcMasks(uint32_t hostMask, uint32_t commonMask)
{
    char errBuf[256] = {};
    LockMods();
    const uint32_t effHostMask = hostMask | g_hostDlcMask | commonMask;
    g_hostDlcMask = effHostMask;
    g_lockedHostDlcMaskAtomic.store(effHostMask, std::memory_order_release);
    g_activeCommonDlcMask = commonMask;
    g_lockedCommonDlcMaskAtomic.store(commonMask, std::memory_order_release);
    g_sessionDlcMaskLocked.store(true, std::memory_order_release);
    if (g_hostManifestSnapshot.valid) {
        const bool dlcFilter = (commonMask != g_hostDlcMask);
        SessionModManifestSnapshot rebuilt;
        if (BuildHostManifestSnapshotLocked(g_snapshotBaseSaveAndLiveIds, commonMask, dlcFilter,
                                            &rebuilt, nullptr, errBuf, sizeof(errBuf))) {
            g_hostManifestSnapshot = std::move(rebuilt);
            g_activeSessionPluginsCsv = g_hostManifestSnapshot.header.enabledPluginsCsv;
            ScheduleSessionWorkshopFilterLocked(g_hostManifestSnapshot.activeModIds);
        }
    } else if (g_sessionFilterActive && g_exeBase != nullptr) {
        std::vector<uint64_t> pruned;
        pruned.reserve(g_sessionAllowedIds.size());
        for (uint64_t id : g_sessionAllowedIds) {
            if (SafeIsWorkshopItemAllowedByCommonDlc(g_exeBase, id, commonMask, true)) {
                pruned.push_back(id);
            }
        }
        if (pruned.size() != g_sessionAllowedIds.size()) {
            ScheduleSessionWorkshopFilterLocked(pruned);
        }
    }
    UnlockMods();
    DiagLog_Printf("DLC", "Locked session DLC masks: host=0x%04X common=0x%04X", effHostMask, commonMask);
}

void ModSync_LockSessionDlcMask(uint32_t commonMask)
{
    ModSync_LockSessionDlcMasks(0u, commonMask);
}

static ModSyncHostResult TransmitHostManifestAndAwaitResponse(SOCKET sock,
                                                              const SessionModManifestSnapshot& snap,
                                                              size_t saveIdCount,
                                                              bool applyHostFilterOnOk,
                                                              char* errOut, size_t errSize)
{
    uint32_t loggedHostDlc = 0u;
    const ModPackMode loggedPackMode = ModSync_DecodeWirePackMode(snap.header.packMode, &loggedHostDlc, nullptr);
    LogLoadedWorkshopPlugins("HOST");
    DiagLog_Printf("MOD_SYNC", "[HOST] Sending RPMPMOD4 manifest: %zu host mod(s) (saveMods=%zu, packMode=%d, hostDlc=0x%04X), %zu plugin(s) [%s]",
                   snap.mods.size(), saveIdCount, static_cast<int>(loggedPackMode), loggedHostDlc,
                   snap.plugins.size(), snap.header.enabledPluginsCsv);

    if (!NetworkSendExact(sock, &snap.header, sizeof(snap.header))) {
        SetModErrOut(errOut, errSize, "lost connection while sending mod manifest");
        return MOD_SYNC_HOST_ERROR;
    }
    if (!snap.mods.empty() && !NetworkSendExact(sock, snap.mods.data(), snap.mods.size() * sizeof(WireModEntry))) {
        SetModErrOut(errOut, errSize, "lost connection while sending mod entries");
        return MOD_SYNC_HOST_ERROR;
    }
    if (!SendPluginEntriesV4(sock, snap.plugins, errOut, errSize)) {
        return MOD_SYNC_HOST_ERROR;
    }

    WireModSyncResponse resp = {};
    if (!NetworkRecvExact(sock, &resp, sizeof(resp)) || memcmp(resp.magic, "RPMPRESP", 8) != 0) {
        SetModErrOut(errOut, errSize, "lost connection waiting for client mod verification response");
        return MOD_SYNC_HOST_ERROR;
    }
    resp.details[sizeof(resp.details) - 1] = '\0';

    if (resp.status == MOD_SYNC_STATUS_MISSING) {
        if (errOut && errSize > 0) {
            _snprintf_s(errOut, errSize, _TRUNCATE, "%u", resp.missingCount);
        }
        DiagLog_Printf("MOD_SYNC", "[HOST] Client is missing %u mod(s) from Steam Workshop", resp.missingCount);
        return MOD_SYNC_HOST_CLIENT_MISSING;
    }
    if (resp.status != MOD_SYNC_STATUS_OK) {
        SetModErrOut(errOut, errSize, resp.details[0] ? resp.details : "client reported mod sync error");
        return MOD_SYNC_HOST_ERROR;
    }

    if (applyHostFilterOnOk) {
        LockMods();
        ScheduleSessionWorkshopFilterLocked(snap.activeModIds);
        g_activeSessionPluginsCsv = snap.header.enabledPluginsCsv;
        const size_t allowedCount = g_sessionAllowedIds.size();
        UnlockMods();
        DiagLog_Printf("MOD_SYNC", "[HOST] Pre-save mod handshake complete: %zu active session mods enabled",
                       allowedCount);
    }
    return MOD_SYNC_HOST_OK;
}

bool ModSync_RefreshHostManifestSnapshot(const char* saveDir)
{
    ModSync_RefreshCatalog();

    std::vector<uint64_t> baseIds;
    char resolvedDir[MAX_PATH] = {};
    ResolveSaveDirForInspection(saveDir, resolvedDir, sizeof(resolvedDir));
    if (resolvedDir[0]) {
        InspectSaveModsInternal(resolvedDir, baseIds);
    }
    InspectLiveWorldModsInternal(baseIds);

    uint32_t liveWorldDlcMask = 0u;
    if (g_exeBase && SaveSync_IsWorldLoaded()) {
        liveWorldDlcMask = ModSync_InspectLiveWorldRequiredDlcMask(g_exeBase);
    }

    char errBuf[256] = {};
    std::vector<std::string> filteredPluginIds;
    LockMods();
    if (!g_sessionDlcMaskLocked.load(std::memory_order_acquire)) {
        g_requiredSaveDlcMask = liveWorldDlcMask;
        RecomputeLobbyCommonDlcMaskLocked();
    }
    g_snapshotBaseSaveAndLiveIds = baseIds;
    const bool locked = g_sessionDlcMaskLocked.load(std::memory_order_acquire);
    const uint32_t commonMask = locked ? g_activeCommonDlcMask : g_hostDlcMask;
    const bool dlcFilter = locked && (commonMask != g_hostDlcMask);
    const bool ok = BuildHostManifestSnapshotLocked(
        g_snapshotBaseSaveAndLiveIds, commonMask, dlcFilter,
        &g_hostManifestSnapshot, &filteredPluginIds, errBuf, sizeof(errBuf));
    UnlockMods();

    LogBlockedModSyncPluginList("payload", filteredPluginIds);
    if (!ok) {
        DiagLog_Printf("MOD_SYNC", "[HOST] RefreshHostManifestSnapshot failed: %s", errBuf);
    }
    return ok;
}

bool ModSync_HasHostManifestSnapshot()
{
    LockMods();
    const bool valid = g_hostManifestSnapshot.valid;
    UnlockMods();
    return valid;
}

ModSyncHostResult ModSync_WriteHostManifestToSocket(SOCKET sock, char* errOut, size_t errSize,
                                                    uint32_t commonDlcMaskOverride,
                                                    bool useDlcMaskOverride)
{
    SetModErrOut(errOut, errSize, "");
    LockMods();
    SetOfflineWarningLocked(nullptr);
    UnlockMods();

    if (!ModSync_HasHostManifestSnapshot()) {
        ModSync_RefreshCatalogInternal(false);
    }

    SessionModManifestSnapshot localSnap;
    std::vector<std::string> filteredPluginIds;
    size_t saveIdCount = 0;
    bool applyFilterOnOk = true;

    LockMods();
    const bool locked = g_sessionDlcMaskLocked.load(std::memory_order_acquire);
    applyFilterOnOk = !locked;
    uint32_t effCommon = 0xFFFFFFFFu;
    bool effDlcFilter = false;
    if (locked) {
        effCommon = g_activeCommonDlcMask;
        effDlcFilter = (effCommon != g_hostDlcMask);
    } else if (useDlcMaskOverride) {
        effCommon = commonDlcMaskOverride;
        effDlcFilter = (effCommon != g_hostDlcMask);
    } else {
        uint32_t hMask = 0, cMask = 0;
        SaveSync_GetDlcMasks(&hMask, &cMask, &effCommon);
        effDlcFilter = (hMask != cMask);
    }

    saveIdCount = g_snapshotBaseSaveAndLiveIds.size();
    if (g_hostManifestSnapshot.valid &&
        g_hostManifestSnapshot.dlcFiltered == effDlcFilter &&
        (!effDlcFilter || g_hostManifestSnapshot.commonDlcMask == effCommon)) {
        localSnap = g_hostManifestSnapshot;
    } else {
        if (!BuildHostManifestSnapshotLocked(g_snapshotBaseSaveAndLiveIds, effCommon, effDlcFilter,
                                             &localSnap, &filteredPluginIds, errOut, errSize)) {
            UnlockMods();
            return MOD_SYNC_HOST_ERROR;
        }
        if (locked) {
            g_hostManifestSnapshot = localSnap;
        }
    }
    UnlockMods();

    LogBlockedModSyncPluginList("payload", filteredPluginIds);
    return TransmitHostManifestAndAwaitResponse(sock, localSnap, saveIdCount, applyFilterOnOk, errOut, errSize);
}

ModSyncHostResult ModSync_HostHandshake(SOCKET sock, const char* saveDir, char* errOut, size_t errSize)
{
    SetModErrOut(errOut, errSize, "");
    LockMods();
    SetOfflineWarningLocked(nullptr);
    UnlockMods();

    ModSync_RefreshCatalogInternal(false);

    std::vector<uint64_t> saveIds;
    char resolvedDir[MAX_PATH] = {};
    ResolveSaveDirForInspection(saveDir, resolvedDir, sizeof(resolvedDir));
    if (resolvedDir[0]) {
        InspectSaveModsInternal(resolvedDir, saveIds);
    }
    if (SaveSync_GetState() != SESSION_HOST_IN_GAME) {
        InspectLiveWorldModsInternal(saveIds);
    }

    uint32_t hostDlcMask = 0, clientDlcMask = 0, commonDlcMask = 0;
    SaveSync_GetDlcMasks(&hostDlcMask, &clientDlcMask, &commonDlcMask);
    const bool peerDlcMismatch = (hostDlcMask != clientDlcMask);

    SessionModManifestSnapshot localSnap;
    std::vector<std::string> filteredPayloadIds;
    LockMods();
    if (g_hostDlcMask == 0u && hostDlcMask != 0u) {
        g_hostDlcMask = hostDlcMask;
    }
    if (g_sessionDlcMaskLocked.load(std::memory_order_acquire)) {
        commonDlcMask = g_activeCommonDlcMask;
    }
    const bool builtOk = BuildHostManifestSnapshotLocked(
        saveIds, commonDlcMask, peerDlcMismatch || g_sessionDlcMaskLocked.load(std::memory_order_acquire),
        &localSnap, &filteredPayloadIds, errOut, errSize);
    UnlockMods();

    if (!builtOk) {
        return MOD_SYNC_HOST_ERROR;
    }
    LogBlockedModSyncPluginList("payload", filteredPayloadIds);
    return TransmitHostManifestAndAwaitResponse(sock, localSnap, saveIds.size(), true, errOut, errSize);
}

static ModPackMode ApplyWireHostDlcMaskFromHeader(uint32_t wirePackMode,
                                                  uint32_t* outHostDlcMask,
                                                  bool* outHasHostDlcMask)
{
    uint32_t wireHostDlc = 0u;
    bool hasWireHostDlc = false;
    const ModPackMode mode = ModSync_DecodeWirePackMode(wirePackMode, &wireHostDlc, &hasWireHostDlc);
    if (hasWireHostDlc) {
        LockMods();
        g_hostDlcMask = wireHostDlc;
        if (g_sessionDlcMaskLocked.load(std::memory_order_acquire)) {
            const uint32_t curCommon = g_lockedCommonDlcMaskAtomic.load(std::memory_order_acquire);
            g_lockedHostDlcMaskAtomic.store(wireHostDlc | curCommon, std::memory_order_release);
        }
        UnlockMods();
    }
    if (outHostDlcMask) *outHostDlcMask = wireHostDlc;
    if (outHasHostDlcMask) *outHasHostDlcMask = hasWireHostDlc;
    return mode;
}

static void SendClientModResponse(SOCKET sock, ModSyncStatus status, uint32_t missingCount, const char* details)
{
    WireModSyncResponse resp = {};
    memcpy(resp.magic, "RPMPRESP", 8);
    resp.status = (uint32_t)status;
    resp.missingCount = missingCount;
    if (details && details[0]) {
        strncpy_s(resp.details, sizeof(resp.details), details, _TRUNCATE);
    }
    (void)NetworkSendExact(sock, &resp, sizeof(resp));
}

ModSyncClientResult ModSync_ClientHandshake(SOCKET sock, char* errOut, size_t errSize)
{
    SetModErrOut(errOut, errSize, "");
    LockMods();
    SetOfflineWarningLocked(nullptr);
    UnlockMods();

    WireModManifestHeader hdr = {};
    if (!NetworkRecvExact(sock, &hdr, sizeof(hdr))) {
        SetModErrOut(errOut, errSize, "lost connection receiving mod manifest header from host");
        return MOD_SYNC_CLIENT_ERROR;
    }
    if (!ValidateRpmpMod4Header(hdr, errOut, errSize)) {
        SendClientModResponse(sock, MOD_SYNC_STATUS_ERROR, 0, errOut);
        return MOD_SYNC_CLIENT_ERROR;
    }

    std::vector<WireModEntry> hostWireMods(hdr.modCount);
    if (hdr.modCount > 0 && !NetworkRecvExact(sock, hostWireMods.data(), hdr.modCount * sizeof(WireModEntry))) {
        SetModErrOut(errOut, errSize, "lost connection receiving mod list from host");
        return MOD_SYNC_CLIENT_ERROR;
    }
    for (auto& wm : hostWireMods) {
        wm.title[sizeof(wm.title) - 1] = '\0';
    }

    uint32_t wireHostDlcMask = 0u;
    bool hasWireHostDlcMask = false;
    const ModPackMode hostPackMode = ApplyWireHostDlcMaskFromHeader(
        hdr.packMode, &wireHostDlcMask, &hasWireHostDlcMask);

    DiagLog_Printf("MOD_SYNC", "[CLIENT] Received RPMPMOD4 manifest from host: %u mod(s), packMode=%d, hostDlc=0x%04X(has=%d), %u plugin(s)",
                   hdr.modCount, static_cast<int>(hostPackMode), wireHostDlcMask,
                   hasWireHostDlcMask ? 1 : 0, hdr.pluginCount);

    std::vector<ModSyncPluginManifestItem> pluginItems;
    if (!ReceivePluginEntriesV4FromSocket(sock, hdr.pluginCount, pluginItems, errOut, errSize)) {
        SendClientModResponse(sock, MOD_SYNC_STATUS_ERROR, 0, errOut);
        return MOD_SYNC_CLIENT_ERROR;
    }

    std::filesystem::path sessionIniDir;
    std::string canonicalEnabledCsv;
    std::vector<WireModEntry> missingPluginWorkshopMods;
    const ModSyncClientResult plugRes = VerifyAndStageClientPluginItems(
        pluginItems, hdr.enabledPluginsCsv, nullptr,
        sessionIniDir, canonicalEnabledCsv, missingPluginWorkshopMods,
        errOut, errSize);
    if (plugRes == MOD_SYNC_CLIENT_ERROR) {
        SendClientModResponse(sock, MOD_SYNC_STATUS_ERROR, 0, errOut);
        return MOD_SYNC_CLIENT_ERROR;
    }

    auto cleanupStagedPlugins = [&]() {
        if (!sessionIniDir.empty()) {
            std::error_code rmEc;
            std::filesystem::remove_all(sessionIniDir, rmEc);
        }
    };

    if (g_restartRequiredAfterModDownload) {
        cleanupStagedPlugins();
        const char* restartErr = Tr(
            "Перезапустите игру перед подключением, чтобы загрузить скачанные моды Мастерской",
            "Restart the game before joining so newly downloaded Workshop mods load into the engine");
        SetModErrOut(errOut, errSize, restartErr);
        SendClientModResponse(sock, MOD_SYNC_STATUS_ERROR, 0, "client restart required for new mods");
        return MOD_SYNC_CLIENT_ERROR;
    }

    const bool ugcOnline = IsEffectiveUgcOnline();
    std::vector<WireModEntry> missingMods;
    std::vector<WireModEntry> unavailableWipMods;
    std::vector<uint64_t> locallyAvailableIds;
    locallyAvailableIds.reserve(hostWireMods.size());

    for (const auto& wm : hostWireMods) {
        if (wm.id == 0 || IsRepublicMpSelfId(wm.id)) continue;

        if (ugcOnline) {
            // Online: SOVIET64.exe RefreshItems (0x8825DD..0x8826B9) loads ONLY subscribed Steam UGC
            // items (k_EItemStateSubscribed) and media_soviet/workshop_subscribed; NEVER accept
            // unsubscribed orphaned folders in ../../workshop/content/784150 as engine-ready!
            if (wm.isWip == 0) {
                if (IsUgcItemInstalledSafe(wm.id) ||
                    (!IsUgcItemNeedsUpdateSafe(wm.id) && HasEngineSubscribedFolder(wm.id))) {
                    locallyAvailableIds.push_back(wm.id);
                    continue;
                }
            } else {
                char folder[MAX_PATH] = {};
                bool isWip = false;
                if (FindLocalModFolder(wm.id, folder, sizeof(folder), &isWip)) {
                    locallyAvailableIds.push_back(wm.id);
                    continue;
                }
            }
        } else {
            char folder[MAX_PATH] = {};
            bool isWip = false;
            if (FindLocalModFolder(wm.id, folder, sizeof(folder), &isWip)) {
                locallyAvailableIds.push_back(wm.id);
                continue;
            }
        }
        if (wm.isWip != 0 || !IsValidWorkshopModId(wm.id)) {
            unavailableWipMods.push_back(wm);
            continue;
        }
        missingMods.push_back(wm);
    }

    for (const auto& pwm : missingPluginWorkshopMods) {
        const bool alreadyListed = std::any_of(
            missingMods.begin(), missingMods.end(),
            [&pwm](const WireModEntry& existing) { return existing.id == pwm.id; });
        if (!alreadyListed) {
            missingMods.push_back(pwm);
        }
    }

    if (!missingMods.empty() || !unavailableWipMods.empty()) {
        cleanupStagedPlugins();
        const uint32_t totalMissing = (uint32_t)(missingMods.size() + unavailableWipMods.size());

        if (ugcOnline && !missingMods.empty()) {
            const std::string idSample = FormatModIdSample(missingMods, 10);
            DiagLog_Printf("MOD_SYNC", "[CLIENT] Missing %zu downloadable mod(s) [%s] (+%zu WIP/unavailable) — opening consent modal",
                           missingMods.size(), idSample.c_str(), unavailableWipMods.size());
            ModSync_QueueDownloadConsent(missingMods, (int)unavailableWipMods.size(), false);

            char details[64] = {};
            _snprintf_s(details, sizeof(details), _TRUNCATE, "%zu mods missing", missingMods.size());
            SendClientModResponse(sock, MOD_SYNC_STATUS_MISSING, (uint32_t)missingMods.size(), details);

            if (errOut && errSize > 0) {
                _snprintf_s(errOut, errSize, _TRUNCATE, "%zu", missingMods.size());
            }
            return MOD_SYNC_CLIENT_MISSING;
        }

        if (missingMods.empty() && !unavailableWipMods.empty()) {
            if (!ugcOnline) {
                RecordOfflineMissingModsWarning(unavailableWipMods, "CLIENT");
            }
            char msg[256] = {};
            FormatMissingClientWipModsError(canonicalEnabledCsv.c_str(), unavailableWipMods, msg, sizeof(msg));
            SetModErrOut(errOut, errSize, msg);
            SendClientModResponse(sock, MOD_SYNC_STATUS_ERROR, totalMissing,
                                  canonicalEnabledCsv.empty()
                                      ? "host local WIP mods unavailable"
                                      : "client missing required DLL generated workshop_wip folders");
            return MOD_SYNC_CLIENT_ERROR;
        }

        // Steam Workshop offline & Client is missing >= 1 required Host mod -> REFUSE cleanly!
        std::vector<WireModEntry> allMissing = missingMods;
        allMissing.insert(allMissing.end(), unavailableWipMods.begin(), unavailableWipMods.end());
        RecordOfflineMissingModsWarning(allMissing, "CLIENT");
        const std::string idSample = FormatModIdSample(allMissing, 6);

        char msg[256] = {};
        _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                    Tr("Steam Workshop недоступен: отсутствуют обязательные моды хоста (%u): [%s]",
                       "Steam Workshop offline: missing %u required host mod(s): [%s]"),
                    totalMissing, idSample.c_str());
        SetModErrOut(errOut, errSize, msg);

        char details[64] = {};
        _snprintf_s(details, sizeof(details), _TRUNCATE, "offline missing %u mod(s): %s",
                    totalMissing, idSample.c_str());
        SendClientModResponse(sock, MOD_SYNC_STATUS_ERROR, totalMissing, details);
        return MOD_SYNC_CLIENT_ERROR;
    }

    WireModSyncResponse resp = {};
    memcpy(resp.magic, "RPMPRESP", 8);
    resp.status = MOD_SYNC_STATUS_OK;
    resp.missingCount = 0;
    if (!NetworkSendExact(sock, &resp, sizeof(resp))) {
        cleanupStagedPlugins();
        SetModErrOut(errOut, errSize, "lost connection sending mod sync response to host");
        return MOD_SYNC_CLIENT_ERROR;
    }

    const std::string cleanClientCsv = FilterBlockedPluginsCsv(canonicalEnabledCsv, nullptr);
    (void)ModSync_VerifyClientRequiredPluginWipModsAtRoot(
        nullptr, cleanClientCsv.c_str(), hostWireMods.data(), hostWireMods.size(), nullptr, 0, true);
    if (!cleanClientCsv.empty() && hostPackMode != MOD_PACK_VANILLA_ONLY) {
        WireModEntry localOwnedWips[kMaxAllowedGenWipFolders] = {};
        const int localOwnedCount = ModSync_CollectPluginOwnedWipModsAtRoot(
            nullptr, cleanClientCsv.c_str(), localOwnedWips, kMaxAllowedGenWipFolders, false);
        for (int i = 0; i < localOwnedCount && i < kMaxAllowedGenWipFolders; ++i) {
            const uint64_t wipId = localOwnedWips[i].id;
            if (wipId != 0 && !IsRepublicMpSelfId(wipId) &&
                std::find(locallyAvailableIds.begin(), locallyAvailableIds.end(), wipId) == locallyAvailableIds.end()) {
                locallyAvailableIds.push_back(wipId);
            }
        }
    }

    LockMods();
    g_sessionPackMode = hostPackMode;
    g_hasSessionPackMode = true;
    ScheduleSessionWorkshopFilterLocked(locallyAvailableIds);
    g_pendingPluginClear = false;
    g_pendingPluginOverride = true;
    g_directMainThreadOverrideActive = false;
    g_pendingPluginIniDir = sessionIniDir.string();
    g_pendingPluginEnabledCsv = canonicalEnabledCsv;
    g_activeSessionIniDir = sessionIniDir.string();
    g_activeSessionPluginsCsv = canonicalEnabledCsv;
    UpdatePendingMainThreadWorkLocked();
    size_t allowedCount = g_sessionAllowedIds.size();
    UnlockMods();

    DiagLog_Printf("MOD_SYNC", "[CLIENT] Pre-save mod handshake complete: all %zu host mods present (packMode=%d)",
                   allowedCount, (int)hostPackMode);
    LogLoadedWorkshopPlugins("CLIENT");
    return MOD_SYNC_CLIENT_OK;
}

void ModSync_OnPartnerDisconnected()
{
    LockMods();
    SetOfflineWarningLocked(nullptr);
    UnlockMods();
    DiagLog_Printf("MOD_SYNC", "Partner disconnected while Host remains listening — preserving live Co-op mod filter");
}

void ModSync_EndSession()
{
    bool wasActive = false;
    bool executeImmediatePluginClear = false;
    std::string immediateClearIniDir;

    EnsurePluginManagerServices();

    LockMods();
    SetOfflineWarningLocked(nullptr);
    g_pendingWorkshopPluginChecks.clear();
    const bool hadLockedDlcOrSnap = g_sessionDlcMaskLocked.load(std::memory_order_acquire) ||
                                    g_hostManifestSnapshot.valid ||
                                    g_hostDlcMask != 0u;
    ResetSessionDlcAndSnapshotLocked();
    const bool hasPluginSessionState = g_pendingPluginOverride || g_sessionPluginsOverridden ||
                                       !g_activeSessionIniDir.empty() || !g_activeSessionPluginsCsv.empty() ||
                                       (g_autoPluginGeneratedWipSnap.count > 0);
    const bool alreadyRestoring = (!g_sessionFilterActive &&
                                   g_pendingMgrAction == MGR_ACTION_RESTORE &&
                                   !g_sessionDlcMaskApplied &&
                                   !hasPluginSessionState &&
                                   !hadLockedDlcOrSnap);
    if (!alreadyRestoring &&
        (g_sessionFilterActive || g_hiddenTailCount > 0 ||
         g_pendingMgrAction == MGR_ACTION_APPLY || g_sessionDlcMaskApplied ||
         g_hasSessionPackMode || hasPluginSessionState)) {
        wasActive = true;
        g_sessionFilterActive = false;
        g_hasSessionPackMode = false;
        g_sessionAllowedIds.clear();
        memset(&g_autoPluginGeneratedWipSnap, 0, sizeof(g_autoPluginGeneratedWipSnap));
        RebuildCombinedAllowedGenWipLocked();
        g_pendingMgrAction = MGR_ACTION_RESTORE;

        std::string iniDirToClear = !g_activeSessionIniDir.empty()
                                    ? g_activeSessionIniDir
                                    : g_pendingPluginIniDir;
        g_activeSessionIniDir.clear();
        g_activeSessionPluginsCsv.clear();
        g_pendingPluginOverride = false;
        g_pendingPluginIniDir.clear();
        g_pendingPluginEnabledCsv.clear();

        if (g_directMainThreadOverrideActive || (!g_pluginMgrV2 && !g_pluginMgr)) {
            executeImmediatePluginClear = true;
            immediateClearIniDir = std::move(iniDirToClear);
            g_pendingPluginClear = false;
            g_sessionPluginsOverridden = false;
            g_directMainThreadOverrideActive = false;
        } else {
            g_pendingPluginClear = true;
            g_pendingClearSessionIniDir = std::move(iniDirToClear);
        }
        UpdatePendingMainThreadWorkLocked();
    }
    UnlockMods();
    ResetBlockedPluginLogCache();

    if (executeImmediatePluginClear) {
        ExecutePluginClearCall(immediateClearIniDir);
    }

    if (!Determinism_WorldLoading()) {
        ModSync_RestoreSessionDlcMask(g_exeBase);
    }

    if (wasActive) {
        Logf("republicmp  MOD_SYNC: session ended, singleplayer mods & plugins restored");
    }
}

// ---------------------------------------------------------------------------
// Layer 2: Workshop Action Hook Guards
// ---------------------------------------------------------------------------

uint64_t ModSync_ParseWorkshopIdFromTypeName(const char* typeName)
{
    if (!typeName || !typeName[0]) return 0;
    const char* p = typeName;
    if (_strnicmp(p, "MIRRORZ_", 8) == 0) {
        p += 8;
    }
    if (_strnicmp(p, "media_soviet/", 13) == 0 || _strnicmp(p, "media_soviet\\", 13) == 0) {
        p += 13;
    }
    if (_strnicmp(p, "workshop_subscribed/", 20) == 0 || _strnicmp(p, "workshop_subscribed\\", 20) == 0) {
        p += 20;
    } else if (_strnicmp(p, "workshop_wip/", 13) == 0 || _strnicmp(p, "workshop_wip\\", 13) == 0) {
        p += 13;
    } else if (_strnicmp(p, "workshop/", 9) == 0 || _strnicmp(p, "workshop\\", 9) == 0) {
        p += 9;
    }
    const char* s1 = strchr(p, '/');
    const char* s2 = strchr(p, '\\');
    const char* slash = (!s1) ? s2 : (!s2 ? s1 : (s1 < s2 ? s1 : s2));
    if (!slash || slash <= p || (slash - p) > 20) return 0;

    for (const char* c = p; c < slash; ++c) {
        if (*c < '0' || *c > '9') return 0;
    }
    return _strtoui64(p, nullptr, 10);
}

static uint64_t ParseWorkshopIdFromTypeName(const char* typeName)
{
    return ModSync_ParseWorkshopIdFromTypeName(typeName);
}

bool ModSync_IsModIdAllowedInSession(uint64_t modId)
{
    if (!g_sessionFilterActive) return true;
    if (modId == 0 || IsRepublicMpSelfId(modId)) return true;

    LockMods();
    bool allowed = std::binary_search(g_sessionAllowedIds.begin(), g_sessionAllowedIds.end(), modId);
    UnlockMods();
    return allowed;
}

bool ModSync_CheckBuildingTypeAllowed(const char* typeName)
{
    if (!g_sessionFilterActive) return true;
    if (ModSync_IsGeneratedWipFolderAllowed(typeName)) return true;
    uint64_t wsId = ParseWorkshopIdFromTypeName(typeName);
    if (wsId == 0) return true;

    if (!ModSync_IsModIdAllowedInSession(wsId)) {
        static ULONGLONG s_lastBuildingToastMs = 0;
        ULONGLONG now = GetTickCount64();
        if (now - s_lastBuildingToastMs >= 1500) {
            s_lastBuildingToastMs = now;
            TwoStates_AddToast(Tr("Постройка заблокирована: этот мод Мастерской не установлен на сервере Хоста",
                                  "Construction blocked: this Workshop mod is not installed on the Host server"), 3);
        }
        return false;
    }
    return true;
}

bool ModSync_CheckVehicleTypeAllowed(const void* vehicleTypePtr)
{
    if (!Purchase_CheckVehicleDlcAllowed(vehicleTypePtr)) {
        return false;
    }
    if (!vehicleTypePtr || !g_sessionFilterActive) return true;
    char pathName[64] = {};
    if (SafeReadAsciiDirect((const char*)vehicleTypePtr, pathName, sizeof(pathName)) &&
        pathName[0] && ModSync_IsGeneratedWipFolderAllowed(pathName)) {
        return true;
    }
    char typeName[64] = {};
    if (!SafeReadAsciiDirect((const char*)vehicleTypePtr + VEH_TYPE_SCRIPT_NAME_OFFSET, typeName, sizeof(typeName)) || !typeName[0]) {
        return true;
    }
    if (ModSync_IsGeneratedWipFolderAllowed(typeName)) return true;

    uint64_t wsId = ParseWorkshopIdFromTypeName(typeName);
    if (wsId == 0) return true;

    if (!ModSync_IsModIdAllowedInSession(wsId)) {
        static ULONGLONG s_lastVehicleToastMs = 0;
        ULONGLONG now = GetTickCount64();
        if (now - s_lastVehicleToastMs >= 1500) {
            s_lastVehicleToastMs = now;
            TwoStates_AddToast(Tr("Покупка заблокирована: эта техника из Мастерской не установлена на сервере Хоста",
                                  "Purchase blocked: this Workshop vehicle is not installed on the Host server"), 3);
        }
        return false;
    }
    return true;
}

void ModSync_SetTestSessionFilter(bool active, const uint64_t* allowedIds, int count)
{
    LockMods();
    g_sessionFilterActive = active;
    g_sessionAllowedIds.clear();
    if (active && allowedIds && count > 0) {
        for (int i = 0; i < count; ++i) {
            g_sessionAllowedIds.push_back(allowedIds[i]);
        }
        std::sort(g_sessionAllowedIds.begin(), g_sessionAllowedIds.end());
    }
    UnlockMods();
}
