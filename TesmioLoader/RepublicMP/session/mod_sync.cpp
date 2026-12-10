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
static Fn_ISteamUGC_GetNumSubscribedItems pUGC_GetNumSubscribedItems = nullptr;
static Fn_ISteamUGC_GetSubscribedItems    pUGC_GetSubscribedItems    = nullptr;
static Fn_ISteamUGC_GetItemState          pUGC_GetItemState          = nullptr;
static Fn_ISteamUGC_GetItemInstallInfo    pUGC_GetItemInstallInfo    = nullptr;
static Fn_ISteamUGC_GetItemDownloadInfo   pUGC_GetItemDownloadInfo   = nullptr;
static Fn_ISteamUGC_SubscribeItem         pUGC_SubscribeItem         = nullptr;
static Fn_ISteamUGC_DownloadItem          pUGC_DownloadItem          = nullptr;

// TesmioLoader plugin manager service
static const TsmPluginManagerApi* g_pluginMgr = nullptr;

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
    char id[64];
    char iniPath[260];
    bool localEnabled;
};

static ModPackMode g_packMode = MOD_PACK_HOST_ONLY;
static ModPackMode g_sessionPackMode = MOD_PACK_HOST_ONLY;
static bool        g_hasSessionPackMode = false;
static bool        g_engineMgrSeen = false;
static std::vector<LocalModEntry> g_mods;
static std::vector<uint64_t> g_lastSaveUsedIds;
static std::vector<InternalPluginEntry> g_plugins;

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
static std::string g_pendingPluginIniDir;
static std::string g_pendingPluginEnabledCsv;
static std::atomic<bool> g_hasPendingMainThreadWork{false};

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
    TsmBind(host);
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
    if (g_baseDir && g_baseDir[0]) {
        size_t len = strlen(g_baseDir);
        while (len > 0 && (g_baseDir[len - 1] == '\\' || g_baseDir[len - 1] == '/')) {
            if (len == 3 && g_baseDir[1] == ':') break;
            --len;
        }
        if (len > 0 && len < outSize) {
            memcpy(outDir, g_baseDir, len);
            outDir[len] = '\0';
            return true;
        }
    }
    return TryModuleExeDir(nullptr, outDir, outSize);
}

static void ClearSteamUgcPointersLocked()
{
    s_hSteamUgcDll = nullptr;
    s_pSteamUGC = nullptr;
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
    HMODULE hSteam = GetModuleHandleA("steam_api64.dll");
    if (!hSteam || s_hSteamUgcDll == nullptr || hSteam != s_hSteamUgcDll ||
        !s_pSteamUGC || !pUGC_GetItemState || !pUGC_GetItemInstallInfo) {
        ClearSteamUgcPointersLocked();
        return false;
    }
    return true;
}

static bool InitSteamUGC()
{
    LockMods();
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

    if (s_hSteamUgcDll == hSteam && s_pSteamUGC && pUGC_GetItemState && pUGC_GetItemInstallInfo) {
        UnlockMods();
        return true;
    }

    Fn_SteamInternal_FindOrCreateUserInterface fnFindIface =
        (Fn_SteamInternal_FindOrCreateUserInterface)GetProcAddress(hSteam, "SteamInternal_FindOrCreateUserInterface");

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
    if (!s_pSteamUGC) {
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

bool ModSync_ApplySessionDlcMask(BYTE* exeBase, uint32_t hostMask, uint32_t clientMask, bool sessionActive)
{
    if (!exeBase) return false;

    LockMods();
    const bool shouldMask = sessionActive && (hostMask != clientMask);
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

    const uint32_t commonMask = hostMask & clientMask;
    BYTE masked[kEngineDlcCount] = {};
    for (unsigned i = 0; i < kEngineDlcCount; ++i) {
        masked[i] = (g_origDlcOwned[i] != 0 && ((commonMask >> i) & 1u) != 0) ? 1u : 0u;
    }
    const bool wrote = SafeMemcpyPod(exeBase + kEngineDlcOwnedFlagsRva, masked, sizeof(masked));
    if (wrote) {
        if (!g_sessionDlcMaskApplied || g_lastAppliedDlcCommonMask != commonMask) {
            Logf("republicmp  DLC_SYNC: masked engine owned-DLC flags for co-op (host=0x%04X client=0x%04X common=0x%04X -> [%u,%u,%u,%u,%u])",
                 hostMask, clientMask, commonMask,
                 masked[0], masked[1], masked[2], masked[3], masked[4]);
            DiagLog_Printf("DLC", "Engine DLC ownership masked to common=0x%04X (orig=[%u,%u,%u,%u,%u] -> active=[%u,%u,%u,%u,%u])",
                           commonMask,
                           g_origDlcOwned[0], g_origDlcOwned[1], g_origDlcOwned[2], g_origDlcOwned[3], g_origDlcOwned[4],
                           masked[0], masked[1], masked[2], masked[3], masked[4]);
        }
        g_sessionDlcMaskApplied = true;
        g_lastAppliedDlcCommonMask = commonMask;
    }
    UnlockMods();
    return wrote;
}

void ModSync_RestoreSessionDlcMask(BYTE* exeBase)
{
    (void)ModSync_ApplySessionDlcMask(exeBase, 0, 0, false);
}

void ModSync_ResetDlcMaskCacheForTest()
{
    LockMods();
    g_origDlcOwnedCaptured = false;
    memset(g_origDlcOwned, 0, sizeof(g_origDlcOwned));
    g_sessionDlcMaskApplied = false;
    g_lastAppliedDlcCommonMask = 0xFFFFFFFFu;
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
    (void)ModSync_ApplySessionDlcMask(g_exeBase, hostMask, clientMask, inPeerSession);
}

bool ModSync_SanitizeEarlyStartYearOnSaveLoad(BYTE* exeBase)
{
    if (!exeBase) return false;
    BYTE terrainFlag = 0;
    if (!SafeReadPod(exeBase + TERRAIN_FLAG_DAT_RVA, &terrainFlag) || terrainFlag != 0) {
        return false; // New game: preserve chosen Early Start year mode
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
            DiagLog_Printf("ECONOMY", "Sanitized stale WORLD+0xD98 startYearMode=%d -> %d before save load (TERRAIN_FLAG=0)",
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

static bool IsWorkshopIdInRange(BYTE* const* begin, int count, uint64_t id)
{
    for (int k = 0; k < count; ++k) {
        if (SafeGetRawItemId(begin[k]) == id) return true;
    }
    return false;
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
// allowedIds (plus subscribed localization items, WORKSHOP_ITEMTYPE_TEXT == 0)
// remain in [begin .. begin + kept) in ascending ID order, excluding disabled,
// duplicate, unsubscribed WIP text, and DLC-incompatible items, while excluded
// items are preserved in [kept .. total).
static int SafeFilterAndSortWorkshopMgrEx(void* mgrPtr, const uint64_t* allowedIds, int allowedCount,
                                          int* ioHiddenTail, BYTE* exeBase,
                                          uint32_t commonDlcMask, bool dlcMaskActive,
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

                    const uint64_t id = SafeGetRawItemId(item);
                    if (id == 0) {
                        ++skippedZero;
                        continue;
                    }
                    if (IsRepublicMpSelfId(id)) {
                        ++skippedSelf;
                        continue;
                    }
                    if (!SafeIsWorkshopItemAllowedByCommonDlc(exeBase, id, commonDlcMask, dlcMaskActive)) {
                        continue;
                    }
                    const int itemType = SafeGetRawItemType(item);
                    const bool inAllowed = IsIdInArray(id, allowedIds, allowedCount);
                    const bool isWip = (*(const uint8_t*)(item + ITEM_IS_SUBSCRIBED_OFF) == 0);
                    const bool isSubscribedText = (itemType == WORKSHOP_ITEMTYPE_TEXT) && !isWip;
                    if (!inAllowed && !isSubscribedText) continue;
                    if (IsWorkshopIdInRange(begin, kept, id)) {
                        ++skippedDup;
                        continue;
                    }
                    if (!inAllowed) ++keptText;
                    if (kept != i) {
                        BYTE* tmp = begin[kept];
                        begin[kept] = begin[i];
                        begin[i] = tmp;
                    }
                    ++kept;
                }

                // Insertion sort [0 .. kept - 1] by Workshop ID so Host and Client register
                // building and vehicle types in the exact same deterministic order.
                for (int i = 1; i < kept; ++i) {
                    BYTE* keyItem = begin[i];
                    uint64_t keyId = SafeGetRawItemId(keyItem);
                    int j = i - 1;
                    while (j >= 0 && SafeGetRawItemId(begin[j]) > keyId) {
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
    return SafeFilterAndSortWorkshopMgrEx(mgrPtr, allowedIds, allowedCount, ioHiddenTail,
                                          g_exeBase, g_lastAppliedDlcCommonMask, g_sessionDlcMaskApplied,
                                          outCounts);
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

    // 3. Refresh TesmioLoader plugins (for transparent ini sync if any are enabled in tesmioloader.ini)
    g_plugins.clear();
    std::vector<std::string> filteredCatalogIds;
    if (!g_pluginMgr && g_host && g_host->consume) {
        g_pluginMgr = (const TsmPluginManagerApi*)g_host->consume(TSM_SERVICE_PLUGINS, TSM_PLUGINS_VERSION);
    }
    if (g_pluginMgr) {
        int n = g_pluginMgr->count();
        for (int i = 0; i < n; ++i) {
            InternalPluginEntry pe = {};
            int locEn = 0, effEn = 0;
            if (g_pluginMgr->getInfo(i, pe.id, sizeof(pe.id), pe.iniPath, sizeof(pe.iniPath), &locEn, &effEn)) {
                if (PluginConflict_IsBlockedPluginId(pe.id)) {
                    filteredCatalogIds.emplace_back(pe.id);
                    continue;
                }
                pe.localEnabled = (locEn != 0);
                g_plugins.push_back(pe);
            }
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
    if (g_host && g_host->consume) {
        g_pluginMgr = (const TsmPluginManagerApi*)g_host->consume(TSM_SERVICE_PLUGINS, TSM_PLUGINS_VERSION);
    }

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
    if (!IsValidPackModeValue(mode)) mode = (int)MOD_PACK_HOST_ONLY;
    g_packMode = (ModPackMode)mode;
    DiagLog_Printf("MOD_SYNC", "Loaded settings from [%s]: auto_sync_mode=%d", iniPath, (int)g_packMode);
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
// Wire Protocol for Bidirectional Auto-Sync Handshake (Host <-> Client)
// ---------------------------------------------------------------------------

#pragma pack(push, 1)
struct WireModManifestHeader {
    char     magic[8];       // "RPMPMOD3"
    uint32_t packMode;       // ModPackMode (0=HostOnly, 1=SaveOnly, 2=VanillaOnly)
    uint32_t modCount;       // Number of WireModEntry records from Host
    uint32_t pluginCount;    // Number of WirePluginIniHeader records from Host
    char     enabledPluginsCsv[256];
};

struct WireModEntry {
    uint64_t id;
    uint8_t  isWip;
    uint8_t  itemType;
    char     title[64];
};

struct WirePluginIniHeader {
    char     id[64];
    uint32_t byteSize;
};

enum ModSyncStatus : uint32_t {
    MOD_SYNC_STATUS_OK      = 0,
    MOD_SYNC_STATUS_MISSING = 1,
    MOD_SYNC_STATUS_ERROR   = 2,
};

struct WireModSyncResponse {
    char     magic[8];       // "RPMPRESP"
    uint32_t status;        // ModSyncStatus
    uint32_t missingCount;  // N missing mods
    char     details[64];
};
#pragma pack(pop)

static bool IsRegularFile(const std::filesystem::path& p)
{
    DWORD attr = GetFileAttributesA(p.string().c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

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

static void BuildHostActiveModListLocked(const std::vector<uint64_t>& saveIds, std::vector<uint64_t>& outActiveIds,
                                         uint32_t commonDlcMask, bool dlcMaskActive)
{
    outActiveIds.clear();
    if (g_packMode == MOD_PACK_VANILLA_ONLY) {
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
    std::sort(outActiveIds.begin(), outActiveIds.end());
}

void ModSync_ResetCatalogForTest()
{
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

        if (ModSync_IsUgcStateInstalledAndCurrent(st) && !activeTransfer) {
            item.installed = true;
            g_restartRequiredAfterModDownload = true;
            batchMadeProgress = true;
            ++finishedCount;
            DiagLog_Printf("MOD_SYNC", "Workshop mod downloaded & installed: #%llu (%s)",
                           (unsigned long long)item.id, item.title);
            continue;
        }

        if (!useMock && !needsUpdate && !activeTransfer && HasEngineSubscribedFolder(item.id)) {
            item.installed = true;
            g_restartRequiredAfterModDownload = true;
            batchMadeProgress = true;
            ++finishedCount;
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
// Plugin config serialization helpers
// ---------------------------------------------------------------------------

struct PluginPayload {
    WirePluginIniHeader hdr;
    std::vector<BYTE>   data;
};

static void CollectPluginPayloads(std::string& outEnabledCsv, std::vector<PluginPayload>& outPayloads,
                                  std::vector<std::string>& outFilteredIds)
{
    outEnabledCsv.clear();
    outPayloads.clear();
    outFilteredIds.clear();
    for (const auto& pe : g_plugins) {
        if (!pe.localEnabled) continue;
        if (PluginConflict_IsBlockedPluginId(pe.id)) {
            outFilteredIds.emplace_back(pe.id);
            continue;
        }
        if (!outEnabledCsv.empty()) outEnabledCsv += ",";
        outEnabledCsv += pe.id;

        FILE* f = nullptr;
        if (pe.iniPath[0] && fopen_s(&f, pe.iniPath, "rb") == 0 && f) {
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (sz > 0 && sz <= 256 * 1024) {
                PluginPayload pp = {};
                strncpy_s(pp.hdr.id, sizeof(pp.hdr.id), pe.id, _TRUNCATE);
                pp.hdr.byteSize = (uint32_t)sz;
                pp.data.resize((size_t)sz);
                fread(pp.data.data(), 1, (size_t)sz, f);
                outPayloads.push_back(std::move(pp));
            }
            fclose(f);
        }
    }
}

static bool SendPluginPayloads(SOCKET sock, const std::vector<PluginPayload>& payloads, char* errOut, size_t errSize)
{
    for (const auto& pp : payloads) {
        if (!NetworkSendExact(sock, &pp.hdr, sizeof(pp.hdr)) ||
            (pp.hdr.byteSize > 0 && !NetworkSendExact(sock, pp.data.data(), pp.hdr.byteSize))) {
            _snprintf_s(errOut, errSize, _TRUNCATE, "lost connection sending plugin configs");
            return false;
        }
    }
    return true;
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

static bool IsSafePluginId(const char* id)
{
    if (!id || !id[0] || id[0] == '.') return false;
    size_t len = 0;
    char prev = '\0';
    for (const char* p = id; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        bool okChar = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                      (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if (!okChar) return false;
        if (c == '.' && prev == '.') return false;
        prev = (char)c;
        ++len;
        if (len >= 64) return false;
    }
    if (prev == '.') return false;
    const char* dot = strchr(id, '.');
    size_t stemLen = dot ? (size_t)(dot - id) : len;
    return !IsWindowsReservedDeviceStem(id, stemLen);
}

static void SetModErrOut(char* errOut, size_t errSize, const char* msg)
{
    if (errOut && errSize > 0) {
        strncpy_s(errOut, errSize, msg ? msg : "", _TRUNCATE);
    }
}

static bool IsValidEnabledPluginsCsv(const char* csv)
{
    if (!csv || !csv[0]) return true;
    const char* p = csv;
    for (;;) {
        const char* comma = strchr(p, ',');
        const size_t tokLen = comma ? (size_t)(comma - p) : strlen(p);
        if (tokLen == 0 || tokLen >= 64) return false;
        char tok[64] = {};
        memcpy(tok, p, tokLen);
        tok[tokLen] = '\0';
        if (!IsSafePluginId(tok)) return false;
        if (!comma) break;
        p = comma + 1;
    }
    return true;
}

static bool VerifyRequiredPluginsInstalled(const char* enabledCsv, char* missingOut, size_t missingCap)
{
    if (missingOut && missingCap > 0) missingOut[0] = '\0';
    if (!enabledCsv || !enabledCsv[0]) return true;
    if (!g_pluginMgr && g_host && g_host->consume) {
        g_pluginMgr = (const TsmPluginManagerApi*)g_host->consume(TSM_SERVICE_PLUGINS, TSM_PLUGINS_VERSION);
    }
    if (!g_pluginMgr) return true; // no plugin manager service active (e.g., standalone test harness)

    std::vector<std::string> installedIds;
    const int n = g_pluginMgr->count();
    for (int i = 0; i < n; ++i) {
        char id[64] = {};
        char ini[260] = {};
        int locEn = 0, effEn = 0;
        if (g_pluginMgr->getInfo(i, id, sizeof(id), ini, sizeof(ini), &locEn, &effEn) && id[0]) {
            installedIds.emplace_back(id);
        }
    }

    const char* p = enabledCsv;
    for (;;) {
        const char* comma = strchr(p, ',');
        const char* tokStart = p;
        const char* tokEnd = comma ? comma : (p + strlen(p));
        while (tokStart < tokEnd && (*tokStart == ' ' || *tokStart == '\t')) ++tokStart;
        while (tokEnd > tokStart && (tokEnd[-1] == ' ' || tokEnd[-1] == '\t')) --tokEnd;
        std::string req(tokStart, static_cast<size_t>(tokEnd - tokStart));
        if (PluginConflict_IsBlockedPluginId(req.c_str())) {
            LogBlockedModSyncPluginOnce("required", req.c_str());
            if (!comma) break;
            p = comma + 1;
            continue;
        }
        bool found = false;
        for (const auto& inst : installedIds) {
            if (_stricmp(inst.c_str(), req.c_str()) == 0) {
                found = true;
                break;
            }
        }
        if (!found) {
            if (missingOut && missingCap > 0) {
                strncpy_s(missingOut, missingCap, req.c_str(), _TRUNCATE);
            }
            return false;
        }
        if (!comma) break;
        p = comma + 1;
    }
    return true;
}

static bool ReceivePluginPayloads(SOCKET sock, uint32_t pluginCount, const char* enabledCsv,
                                  std::filesystem::path& outSessionIniDir, char* errOut, size_t errSize)
{
    char rootDir[MAX_PATH] = {};
    if (!GetExeRootDir(rootDir, sizeof(rootDir)) || !rootDir[0]) {
        SetModErrOut(errOut, errSize, "failed to resolve game root directory");
        return false;
    }
    if (!IsValidEnabledPluginsCsv(enabledCsv)) {
        SetModErrOut(errOut, errSize, "invalid enabled plugin list");
        return false;
    }
    std::error_code ec;
    std::filesystem::path sessionIniDir = std::filesystem::path(rootDir) / "plugins" / ".mp_session_ini";
    std::filesystem::path normSessionIniDir = sessionIniDir.lexically_normal();
    std::filesystem::remove_all(sessionIniDir, ec);
    std::filesystem::create_directories(sessionIniDir, ec);

    auto failCleanup = [&](const char* errMsg) -> bool {
        SetModErrOut(errOut, errSize, errMsg);
        std::filesystem::remove_all(sessionIniDir, ec);
        return false;
    };

    for (uint32_t i = 0; i < pluginCount; ++i) {
        WirePluginIniHeader ph = {};
        if (!NetworkRecvExact(sock, &ph, sizeof(ph)) || ph.byteSize > 256 * 1024) {
            return failCleanup("lost connection receiving plugin config header");
        }
        ph.id[sizeof(ph.id) - 1] = '\0';
        if (!IsSafePluginId(ph.id)) {
            return failCleanup("invalid plugin config identifier");
        }
        std::vector<BYTE> data(ph.byteSize);
        if (ph.byteSize > 0 && !NetworkRecvExact(sock, data.data(), ph.byteSize)) {
            return failCleanup("lost connection receiving plugin config data");
        }
        std::filesystem::path iniFile = sessionIniDir / (std::string(ph.id) + ".ini");
        if (iniFile.lexically_normal().parent_path() != normSessionIniDir) {
            return failCleanup("invalid plugin config path");
        }
        FILE* f = nullptr;
        if (fopen_s(&f, iniFile.string().c_str(), "wb") != 0 || !f) {
            return failCleanup("failed writing plugin config file");
        }
        bool writeOk = data.empty() || (fwrite(data.data(), 1, data.size(), f) == data.size());
        if (fclose(f) != 0 || !writeOk) {
            return failCleanup("failed flushing plugin config file");
        }
    }

    char missingPlugin[64] = {};
    if (!VerifyRequiredPluginsInstalled(enabledCsv, missingPlugin, sizeof(missingPlugin))) {
        char msg[160] = {};
        _snprintf_s(msg, sizeof(msg), _TRUNCATE, "missing required host plugin: %s", missingPlugin);
        return failCleanup(msg);
    }

    outSessionIniDir = sessionIniDir;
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

static void ApplyPendingPluginOverrideOnMainThread()
{
    bool doClear = false;
    bool doApply = false;
    std::string iniDir;
    std::string enabledCsv;
    std::vector<std::string> filteredOverrideIds;

    LockMods();
    if (g_pendingPluginClear) {
        doClear = true;
        g_pendingPluginClear = false;
        g_pendingPluginOverride = false;
        g_pendingPluginIniDir.clear();
        g_pendingPluginEnabledCsv.clear();
    } else if (g_pendingPluginOverride && g_sessionFilterActive) {
        doApply = true;
        iniDir = g_pendingPluginIniDir;
        enabledCsv = FilterBlockedPluginsCsv(g_pendingPluginEnabledCsv, &filteredOverrideIds);
        g_pendingPluginOverride = false;
    }
    UpdatePendingMainThreadWorkLocked();
    UnlockMods();

    LogBlockedModSyncPluginList("override", filteredOverrideIds);

    if (!doClear && !doApply) return;
    if (!g_pluginMgr && g_host && g_host->consume) {
        g_pluginMgr = (const TsmPluginManagerApi*)g_host->consume(TSM_SERVICE_PLUGINS, TSM_PLUGINS_VERSION);
    }
    if (!g_pluginMgr) return;
    if (doClear) {
        g_pluginMgr->clearSessionOverride();
    } else if (doApply) {
        g_pluginMgr->setSessionOverride(iniDir.c_str(), enabledCsv.c_str());
    }
}

bool ModSync_HasPendingMainThreadWork()
{
    return g_hasPendingMainThreadWork.load(std::memory_order_acquire) ||
           Determinism_IsCoopWorkshopConfigOverrideArmed();
}

void ModSync_TickMainThread()
{
    if (!IsWorldLoadPending()) {
        Determinism_EndCoopWorkshopConfigOverrideForLoad(g_exeBase);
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

ModSyncHostResult ModSync_HostHandshake(SOCKET sock, const char* saveDir, char* errOut, size_t errSize)
{
    SetModErrOut(errOut, errSize, "");
    LockMods();
    SetOfflineWarningLocked(nullptr);
    UnlockMods();

    ModSync_RefreshCatalogInternal(false);

    std::vector<uint64_t> saveIds;
    if (saveDir && saveDir[0]) {
        char resolvedDir[MAX_PATH] = {};
        if (strchr(saveDir, '\\') || strchr(saveDir, '/')) {
            strncpy_s(resolvedDir, sizeof(resolvedDir), saveDir, _TRUNCATE);
        } else {
            char rootDir[MAX_PATH] = {};
            if (GetExeRootDir(rootDir, sizeof(rootDir))) {
                const bool bankMounted = TwoStates_IsCoopBankMounted();
                if (bankMounted) {
                    _snprintf_s(resolvedDir, sizeof(resolvedDir), _TRUNCATE, "%s\\media_soviet\\save\\%s", rootDir, saveDir);
                    if (GetFileAttributesA(resolvedDir) == INVALID_FILE_ATTRIBUTES) {
                        _snprintf_s(resolvedDir, sizeof(resolvedDir), _TRUNCATE, "%s\\media_soviet\\save_coop\\%s", rootDir, saveDir);
                    }
                } else {
                    _snprintf_s(resolvedDir, sizeof(resolvedDir), _TRUNCATE, "%s\\media_soviet\\save_coop\\%s", rootDir, saveDir);
                    if (GetFileAttributesA(resolvedDir) == INVALID_FILE_ATTRIBUTES) {
                        _snprintf_s(resolvedDir, sizeof(resolvedDir), _TRUNCATE, "%s\\media_soviet\\save\\%s", rootDir, saveDir);
                    }
                }
            }
        }
        if (resolvedDir[0]) {
            InspectSaveModsInternal(resolvedDir, saveIds);
        }
    }
    // Also inspect live loaded WORLD buildings/vehicles/scripts (catches newly placed mods
    // on New Game or after load without ever falling back to an unrelated previous save!).
    InspectLiveWorldModsInternal(saveIds);

    uint32_t hostDlcMask = 0, clientDlcMask = 0, commonDlcMask = 0;
    SaveSync_GetDlcMasks(&hostDlcMask, &clientDlcMask, &commonDlcMask);
    const bool peerDlcMismatch = (hostDlcMask != clientDlcMask);

    LockMods();
    std::vector<uint64_t> hostActiveIds;
    BuildHostActiveModListLocked(saveIds, hostActiveIds, commonDlcMask, peerDlcMismatch);

    std::vector<WireModEntry> hostWireMods;
    hostWireMods.reserve(hostActiveIds.size());
    for (uint64_t id : hostActiveIds) {
        WireModEntry wm = {};
        wm.id = id;
        wm.itemType = (uint8_t)WORKSHOP_ITEMTYPE_UNKNOWN;
        _snprintf_s(wm.title, sizeof(wm.title), _TRUNCATE, "Mod #%llu", (unsigned long long)id);
        bool authoritativeNonWip = false;
        for (const auto& m : g_mods) {
            if (m.id == id) {
                wm.isWip = m.isWip ? 1 : 0;
                wm.itemType = (uint8_t)m.itemType;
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
        }
        hostWireMods.push_back(wm);
    }

    std::string enabledCsv;
    std::vector<PluginPayload> pluginPayloads;
    std::vector<std::string> filteredPayloadIds;
    CollectPluginPayloads(enabledCsv, pluginPayloads, filteredPayloadIds);
    ModPackMode packMode = g_packMode;
    UnlockMods();
    LogBlockedModSyncPluginList("payload", filteredPayloadIds);
    LogLoadedWorkshopPlugins("HOST");

    DiagLog_Printf("MOD_SYNC", "[HOST] Sending manifest: %zu host mod(s) (saveMods=%zu, packMode=%d), %zu plugin(s) [%s]",
                   hostWireMods.size(), saveIds.size(), (int)packMode, pluginPayloads.size(), enabledCsv.c_str());

    WireModManifestHeader hdr = {};
    memcpy(hdr.magic, "RPMPMOD3", 8);
    hdr.packMode = (uint32_t)packMode;
    hdr.modCount = (uint32_t)hostWireMods.size();
    hdr.pluginCount = (uint32_t)pluginPayloads.size();
    strncpy_s(hdr.enabledPluginsCsv, sizeof(hdr.enabledPluginsCsv), enabledCsv.c_str(), _TRUNCATE);

    if (!NetworkSendExact(sock, &hdr, sizeof(hdr))) {
        SetModErrOut(errOut, errSize, "lost connection while sending mod manifest");
        return MOD_SYNC_HOST_ERROR;
    }
    if (!hostWireMods.empty() && !NetworkSendExact(sock, hostWireMods.data(), hostWireMods.size() * sizeof(WireModEntry))) {
        SetModErrOut(errOut, errSize, "lost connection while sending mod entries");
        return MOD_SYNC_HOST_ERROR;
    }
    if (!SendPluginPayloads(sock, pluginPayloads, errOut, errSize)) {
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

    LockMods();
    ScheduleSessionWorkshopFilterLocked(hostActiveIds);
    size_t allowedCount = g_sessionAllowedIds.size();
    UnlockMods();

    DiagLog_Printf("MOD_SYNC", "[HOST] Pre-save mod handshake complete: %zu active session mods enabled",
                   allowedCount);
    return MOD_SYNC_HOST_OK;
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
    if (!NetworkRecvExact(sock, &hdr, sizeof(hdr)) || memcmp(hdr.magic, "RPMPMOD3", 8) != 0 ||
        hdr.modCount > 4096 || hdr.pluginCount > 64) {
        SetModErrOut(errOut, errSize, "invalid or incompatible mod manifest from host");
        return MOD_SYNC_CLIENT_ERROR;
    }
    hdr.enabledPluginsCsv[sizeof(hdr.enabledPluginsCsv) - 1] = '\0';

    std::vector<WireModEntry> hostWireMods(hdr.modCount);
    if (hdr.modCount > 0 && !NetworkRecvExact(sock, hostWireMods.data(), hdr.modCount * sizeof(WireModEntry))) {
        SetModErrOut(errOut, errSize, "lost connection receiving mod list from host");
        return MOD_SYNC_CLIENT_ERROR;
    }
    for (auto& wm : hostWireMods) {
        wm.title[sizeof(wm.title) - 1] = '\0';
    }

    DiagLog_Printf("MOD_SYNC", "[CLIENT] Received manifest from host: %u mod(s), packMode=%u, %u plugin config(s)",
                   hdr.modCount, hdr.packMode, hdr.pluginCount);

    std::filesystem::path sessionIniDir;
    if (!ReceivePluginPayloads(sock, hdr.pluginCount, hdr.enabledPluginsCsv, sessionIniDir, errOut, errSize)) {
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

        if (ugcOnline && missingMods.empty() && !unavailableWipMods.empty()) {
            const std::string wipIds = FormatModIdSample(unavailableWipMods, 6);
            char msg[256] = {};
            _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                        Tr("У хоста включены локальные WIP-моды, недоступные в Steam Workshop: [%s]",
                           "Host has local WIP mods unavailable on Steam Workshop: [%s]"),
                        wipIds.c_str());
            SetModErrOut(errOut, errSize, msg);
            SendClientModResponse(sock, MOD_SYNC_STATUS_ERROR, totalMissing, "host local WIP mods unavailable");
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

    const ModPackMode hostPackMode = IsValidPackModeValue((int)hdr.packMode)
                                     ? (ModPackMode)hdr.packMode : MOD_PACK_HOST_ONLY;
    LockMods();
    g_sessionPackMode = hostPackMode;
    g_hasSessionPackMode = true;
    ScheduleSessionWorkshopFilterLocked(locallyAvailableIds);
    g_pendingPluginClear = false;
    g_pendingPluginOverride = true;
    g_pendingPluginIniDir = sessionIniDir.string();
    g_pendingPluginEnabledCsv = hdr.enabledPluginsCsv;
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
    LockMods();
    SetOfflineWarningLocked(nullptr);
    const bool alreadyRestoring = (!g_sessionFilterActive &&
                                   g_pendingMgrAction == MGR_ACTION_RESTORE &&
                                   !g_sessionDlcMaskApplied);
    if (!alreadyRestoring &&
        (g_sessionFilterActive || g_hiddenTailCount > 0 ||
         g_pendingMgrAction == MGR_ACTION_APPLY || g_sessionDlcMaskApplied ||
         g_hasSessionPackMode || g_pendingPluginOverride)) {
        wasActive = true;
        g_sessionFilterActive = false;
        g_hasSessionPackMode = false;
        g_sessionAllowedIds.clear();
        g_pendingMgrAction = MGR_ACTION_RESTORE;
        g_pendingPluginOverride = false;
        g_pendingPluginClear = true;
        g_pendingPluginIniDir.clear();
        g_pendingPluginEnabledCsv.clear();
        UpdatePendingMainThreadWorkLocked();
    }
    UnlockMods();
    ResetBlockedPluginLogCache();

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
    char typeName[64] = {};
    if (!SafeReadAsciiDirect((const char*)vehicleTypePtr + 0x200, typeName, sizeof(typeName)) || !typeName[0]) {
        return true;
    }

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
