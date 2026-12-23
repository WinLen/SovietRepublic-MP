// SPDX-License-Identifier: GPL-3.0-only
// RepublicMP - TesmioLoader plugin entry points.
#include "tesmio_plugin.h"
#include "../world_sync/local_builds.h"
#include "../game/present_hook.h"
#include "../session/game_speed.h"
#include "../session/money.h"
#include "../game/save_load.h"
#include "../game/imgui_hook.h"
#include "../world_sync/terrain/terrain_hook.h"
#include "../world_sync/buildings/demolish_hook.h"
#include "../world_sync/buildings/placement_collision.h"
#include "../game/session_patches.h"
#include "../world_sync/view_list_scope.h"
#include "../game/input_block.h"
#include "../determinism/state_hash.h"
#include "../determinism/determinism.h"
#include "../determinism/sim_patches.h"
#include "../determinism/probe_trace.h"
#include "../determinism/probe_watch.h"
#include "../save/save_zip.h"
#include "../save/save_delta.h"
#include "../transport/network.h"
#include "../transport/lan_discovery.h"
#include "../transport/steam_p2p.h"
#include "../session/save_sync.h"
#include "../world_sync/buildings/build_sync.h"
#include "../world_sync/networks/road_sync.h"
#include "../world_sync/terrain/terrain_sync.h"
#include "../session/sync_check.h"
#include "../session/settings_sync.h"
#include "../session/weather.h"
#include "../session/achievements.h"
#include "../session/two_states.h"
#include "../session/mod_sync.h"
#include "../session/coop_plugin_sync.h"
#include "../session/updater.h"
#include "../ui/native_menu.h"
#include "diag_log.h"
#include "c3d_guards.h"
#include "plugin_conflict.h"
#include "crash_upload.h"
#include "safe_mem.h"
#include "version.h"

static constexpr uint32_t kSupportedExePeStamp     = 0x6B05A574u; // SOVIET64.exe v1.2.0.9
static constexpr uint32_t kMinRequiredExeImageSize = 0xAA0000u;   // Covers all hardcoded RVAs (up to 0xA9EF70+)

bool RepublicMP_ReadExePeInfo(const BYTE* exeBase, uint32_t* outStamp, uint32_t* outSizeOfImage)
{
    if (outStamp) *outStamp = 0;
    if (outSizeOfImage) *outSizeOfImage = 0;
    if (!exeBase) return false;

    IMAGE_DOS_HEADER dos = {};
    if (!SafeMemcpyPod(&dos, exeBase, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE) {
        return false;
    }
    if (dos.e_lfanew < static_cast<LONG>(sizeof(IMAGE_DOS_HEADER)) || dos.e_lfanew > 0x1000) {
        return false;
    }

    IMAGE_NT_HEADERS64 nt = {};
    if (!SafeMemcpyPod(&nt, exeBase + dos.e_lfanew, sizeof(nt)) ||
        nt.Signature != IMAGE_NT_SIGNATURE ||
        nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return false;
    }

    if (outStamp) *outStamp = nt.FileHeader.TimeDateStamp;
    if (outSizeOfImage) *outSizeOfImage = nt.OptionalHeader.SizeOfImage;
    return true;
}

bool RepublicMP_IsExePeSupported(bool hasValidPe, uint32_t peTimeDateStamp, uint32_t peSizeOfImage)
{
    return hasValidPe &&
           peSizeOfImage >= kMinRequiredExeImageSize &&
           peTimeDateStamp == kSupportedExePeStamp;
}

bool RepublicMP_ShouldProceedWithStartup(bool peSupported, bool okUniversal)
{
    return peSupported && okUniversal;
}

void RepublicMP_BindForTest(const TsmHost* host)
{
    TsmBind(host);
    SafeMem_BindOriginalCode(host);
    CoopPluginSync_Bind(host);
    (void)CoopPluginSync_ProvideService(host);
    (void)Determinism_BindSandboxToHost(host);
}

// Upstream TesmioLoader 0.4.5+ launcher reads this export from disk without loading the DLL.
extern "C" __declspec(dllexport) const char TsmPluginTargetVersion[] = "0.4.6";

// RepublicMP only accesses v3 TsmHost fields unconditionally; v4 (vfsRoot via structSize)
// and v5 services (original_code, plugin_manager_v2, det_sandbox via host->consume) are
// discovered dynamically with safe fallbacks, keeping compatibility across v0.3.3–v0.4.6+.
extern "C" __declspec(dllexport) unsigned TsmPluginApiVersion(void)
{
    return TSM_API_VERSION_MIN;
}

// Binds every module to the loader's host API.
extern "C" __declspec(dllexport) int TsmPluginInit(const TsmHost* origHost, TsmPluginInfo* info)
{
    const TsmHost* host = DiagLog_InitAndWrapHost(origHost);
    TsmBind(host);
    SafeMem_BindOriginalCode(host);
    CoopPluginSync_Bind(host);
    (void)CoopPluginSync_ProvideService(host);
    C3dGuards_Bind(host);
    LocalBuilds_Bind(host);
    PresentHook_Bind(host);
    GameSpeed_Bind(host);
    Money_Bind(host);
    TwoStates_Bind(host);
    ModSync_Bind(host);
    SaveLoad_Bind(host);
    SaveZip_Bind(host);
    SaveDelta_Bind(host);
    Network_Bind(host);
    SteamP2P_Bind(host);
    SaveSync_Bind(host);
    BuildSync_Bind(host);
    RoadSync_Bind(host);
    ImGuiHook_Bind(host);
    TerrainHook_Bind(host);
    TerrainSync_Bind(host);
    DemolishHook_Bind(host);
    PlacementCollision_Bind(host);
    SessionPatches_Bind(host);
    ViewListScope_Bind(host);
    InputBlock_Bind(host);
    StateHash_Bind(host);
    Determinism_Bind(host);
    SimPatches_Bind(host);
    ProbeTrace_Bind(host);
    ProbeWatch_Bind(host);
    SyncCheck_Bind(host);
    Weather_Bind(host);
    Achievements_Bind(host);
    SettingsSync_Bind(host);
    Updater_Bind(host);
    NativeMenu_Bind(host);
    (void)Determinism_BindSandboxToHost(host);
    info->name    = "republicmp";
    info->version = REPUBLICMP_VERSION;
    return 0;
}

// Installs the engine hooks and starts the background threads.
extern "C" __declspec(dllexport) int TsmPluginStart(void)
{
    Logf("republicmp  version=%s", REPUBLICMP_VERSION);

    uint32_t peStamp = 0;
    uint32_t peSizeOfImage = 0;
    const bool hasValidPe = RepublicMP_ReadExePeInfo(g_exeBase, &peStamp, &peSizeOfImage);
    const bool peSupported = RepublicMP_IsExePeSupported(hasValidPe, peStamp, peSizeOfImage);
    if (!peSupported) {
        DiagLog_LogStartupSummary();
        Logf("republicmp  UNSUPPORTED GAME BUILD: SOVIET64.exe PE valid=%d TimeDateStamp=0x%08X SizeOfImage=0x%X "
             "(expected v1.2.0.9 TimeDateStamp=0x%08X, min SizeOfImage=0x%X) - disabling RepublicMP cleanly",
             (int)hasValidPe, peStamp, peSizeOfImage, kSupportedExePeStamp, kMinRequiredExeImageSize);
        DiagLog_Printf("STARTUP",
                       "UNSUPPORTED GAME BUILD: PE valid=%d TimeDateStamp=0x%08X SizeOfImage=0x%X "
                       "(expected v1.2.0.9 TimeDateStamp=0x%08X, min SizeOfImage=0x%X) - RepublicMP disabled cleanly",
                       (int)hasValidPe, peStamp, peSizeOfImage, kSupportedExePeStamp, kMinRequiredExeImageSize);
        return 1;
    }

    DiagLog_LogStartupSummary();
    PluginConflict_RunStartupScan(H);

    bool okUniversal = InstallInlineHook(g_exeBase + HOOK_UNIVERSAL_RVA, (void*)HookedUniversal,
                                          (void**)&g_origUniversal, kUniversalExpect,
                                          sizeof(kUniversalExpect), "republicmp universal");
    Logf("republicmp  universal hook: %d", okUniversal);
    if (!RepublicMP_ShouldProceedWithStartup(peSupported, okUniversal)) {
        Logf("republicmp  CRITICAL HOOK FAILED (universal hook=0) - incompatible or modified SOVIET64.exe build; "
             "disabling RepublicMP cleanly before starting UI/render threads");
        DiagLog_Printf("STARTUP",
                       "CRITICAL HOOK FAILED (universal hook=0) - RepublicMP disabled cleanly (no PresentHookThread)");
        return 1;
    }

    (void)C3dGuards_Install();

    bool okRoadCommit = InstallInlineHook(g_exeBase + HOOK_ROAD_COMMIT_RVA, (void*)HookedRoadCommit,
                                           (void**)&g_origRoadCommit, kRoadCommitExpect,
                                           sizeof(kRoadCommitExpect), "republicmp road commit");
    Logf("republicmp  road commit hook: %d%s", okRoadCommit,
         okRoadCommit ? "" : " - infrastructure will NOT be synced");

    // The sync screen relies on these to actually stop the game's input.
    bool okInput = InstallInputBlockHooks();
    Logf("republicmp  input block hooks: %d%s", okInput, okInput ? "" : " - the join screen will NOT fully lock input");

    bool okDemolish = InstallDemolishHook();
    Logf("republicmp  demolish hook: %d%s", okDemolish, okDemolish ? "" : " - demolitions will NOT be synced");

    bool okPlanStart = RoadSync_InstallPlanStartHooks();
    Logf("republicmp  plan start hooks: %d%s", okPlanStart,
         okPlanStart ? "" : " - starting planned roads/rails will NOT be synced");

    bool okGroupTool = RoadSync_InstallGroupToolHook();
    Logf("republicmp  group tool hook: %d%s", okGroupTool,
         okGroupTool ? "" : " - the group construction tools will NOT be synced");

    bool okCollision = InstallPlacementCollisionHook();
    Logf("republicmp  placement collision hook: %d%s", okCollision,
         okCollision ? "" : " - access roads may take a different route on each PC");

    bool okTerrain = InstallTerrainHooks();
    Logf("republicmp  terrain hooks: %d%s", okTerrain, okTerrain ? "" : " - terrain will NOT be fully synced");

    // Fixed timer, call-site random numbers, pinned math - inactive until used.
    bool okDeterminism = Determinism_Install();
    (void)Determinism_BindSandboxToHost(H);
    Logf("republicmp  determinism layer: %d%s", okDeterminism, okDeterminism ? "" : " - the determinism probe is unavailable");
    SyncCheck_Install();
    SettingsSync_InstallHooks();
    Weather_Install();
    Achievements_Install();
    TwoStates_Install();
    ModSync_Init();
    NativeMenu_Install();
    NetworkInit();
    LanDiscovery_Init();
    ImGuiHook_InstallExitProcessHooks();
    Updater_Init();
    CrashUpload_InitAndCheckPrevCrashAsync();

    HANDLE presentHook = CreateThread(nullptr, 0, PresentHookThread, nullptr, 0, nullptr);
    Logf("republicmp  present hook thread started: %d", presentHook != nullptr);
    if (presentHook) {
        CloseHandle(presentHook);
    }

    return 0;
}

// Note: Do NOT call LanDiscovery_Shutdown() or SaveSync_Shutdown() inside DllMain(DLL_PROCESS_DETACH) —
// joining worker threads or tearing down Winsock under the OS Loader Lock risks deadlocks.
// Pre-exit teardown runs before Loader Lock via ImGuiHook_InstallExitProcessHooks() / WM_DESTROY;
// DiagLog_OnProcessDetach() uses TryEnterCriticalSection + WriteFile only (loader-lock safe & idempotent).
BOOL APIENTRY DllMain(HMODULE, DWORD reason, LPVOID lpvReserved)
{
    if (reason == DLL_PROCESS_DETACH) {
        DiagLog_OnProcessDetach(lpvReserved == nullptr);
    }
    return TRUE;
}
