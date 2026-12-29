// SPDX-License-Identifier: GPL-3.0-only
// RepublicMP Automated Unit & Integration Test Suite with Mock Engine Harness.
// Verifies refactored modules and all critical invariants from AGENTS.md without launching SOVIET64.exe.

#include "test_harness.h"
#include "../../src/tesmio_crypto.h"
#include "../core/version.h"
#include "../core/crash_upload.h"
#include "../transport/lan_discovery.h"
#include "../transport/network.h"

#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <filesystem>
#include <thread>

#if defined(__SANITIZE_ADDRESS__)
extern "C" __declspec(dllexport) const char* __asan_default_options();
extern "C" __declspec(dllexport) const char* __asan_default_options()
{
    // Preserve custom __try/__except SEH handlers inside SafeReadPod / engine probe tests.
    return "handle_segv=0:allow_user_segv_handler=1:halt_on_error=1:abort_on_error=0:check_initialization_order=1";
}
#endif

// ---------------------------------------------------------------------------
// Test Runner Entry Point
// ---------------------------------------------------------------------------

struct TestCase {
    const char* name;
    bool (*fn)();
};

// Names the faulting module + RVA and a short unwound call chain for any uncaught fault,
// so a CI crash log points straight at the culprit (e.g. a test probe DLL vs. RepublicMP).
static void PrintCodeAddress(const char* tag, DWORD64 pc)
{
    HMODULE mod = nullptr;
    char path[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(pc), &mod) != FALSE && mod) {
        (void)GetModuleFileNameA(mod, path, MAX_PATH);
    }
    const char* base = strrchr(path, '\\');
    printf("[CRASH] %s %s+0x%llX\n", tag, base ? base + 1 : path,
           static_cast<unsigned long long>(pc - reinterpret_cast<DWORD64>(mod)));
}

static LONG WINAPI ReportUnhandledTestFault(EXCEPTION_POINTERS* ep)
{
    if (!ep || !ep->ExceptionRecord || !ep->ContextRecord) return EXCEPTION_CONTINUE_SEARCH;
    printf("[CRASH] code=0x%08lX\n", static_cast<unsigned long>(ep->ExceptionRecord->ExceptionCode));
    CONTEXT ctx = *ep->ContextRecord;
    PrintCodeAddress("at", ctx.Rip);
    for (int frame = 0; frame < 12 && ctx.Rip != 0; ++frame) {
        DWORD64 imageBase = 0;
        PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &imageBase, nullptr);
        if (!fn) break;
        void* handlerData = nullptr;
        DWORD64 establisher = 0;
        (void)RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip, fn, &ctx, &handlerData, &establisher, nullptr);
        if (ctx.Rip != 0) PrintCodeAddress("by", ctx.Rip);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static bool TestMatchesFilter(const char* name)
{
    char filter[128] = {};
    const DWORD n = GetEnvironmentVariableA("REPUBLICMP_TEST_FILTER", filter, sizeof(filter));
    return n == 0 || n >= sizeof(filter) || strstr(name, filter) != nullptr;
}

bool Test_PacingAndHeldFrameSmoothness();
bool Test_V1818_ConflictDeterminismAndDesyncDumps();
bool Test_V1818_SteamGnsSaveTransferE2E();
bool Test_V1822_LargeMapSoftSyncAndQuantizedStorageHash();
bool Test_V1822_DlcRoadRollbackAndBaseAllowance();
bool Test_V1822_CrashFixes();
bool Test_V1823_RailBlockLifetimeAndNetworksDeterminism();
bool Test_V1823_SoftSyncBoundaryRefreshAndRollover();
bool Test_V1823_LoadingScreenPostLoadRaceGuard();
bool Test_V1823_ModSyncWipTextDupAndLoadClear();
bool Test_V1824_FiveCrashFixes();
bool Test_V1825_Wave2Part1Fixes();
bool Test_V1829_Mode0CitizenShiftAndBuildModeSync();

int main()
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    SetUnhandledExceptionFilter(&ReportUnhandledTestFault);
    printf("================================================================\n");
    printf(" RepublicMP Automated Unit & Integration Test Suite (v%s)\n", REPUBLICMP_VERSION);
    printf("================================================================\n");

    InitMockHarness();
    LanDiscovery_SetLoopbackOnlyForTest(true);
    Network_SetLoopbackOnlyForTest(true);
    // Warm up WinSock, IPHelper, USER32/Win32k, WinHTTP, and WinMM MMIO one-time OS subsystems before capturing the baseline handle count.
    NetworkInit();
    (void)LanDiscovery_GetLocalAdapters(false);
    LanDiscovery_Shutdown();
    {
        HWND hWarmWnd = CreateWindowExW(0, L"STATIC", L"", WS_POPUP,
                                        0, 0, 1, 1, nullptr, nullptr,
                                        GetModuleHandleW(nullptr), nullptr);
        if (hWarmWnd) {
            DestroyWindow(hWarmWnd);
        }
    }
    {
        SOCKET listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listenSock != INVALID_SOCKET) {
            sockaddr_in addr = {};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr.sin_port = 0;
            socklen_t addrLen = static_cast<socklen_t>(sizeof(addr));
            if (bind(listenSock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0 &&
                getsockname(listenSock, reinterpret_cast<sockaddr*>(&addr), &addrLen) == 0 &&
                listen(listenSock, 2) == 0) {
                std::thread warmSrv([listenSock]() {
                    SOCKET cli = accept(listenSock, nullptr, nullptr);
                    if (cli != INVALID_SOCKET) {
                        char tmp[1024];
                        (void)recv(cli, tmp, sizeof(tmp), 0);
                        const char* resp = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
                        (void)send(cli, resp, static_cast<int>(strlen(resp)), 0);
                        shutdown(cli, SD_SEND);
                        closesocket(cli);
                    }
                });
                char warmUrl[64] = {};
                _snprintf_s(warmUrl, sizeof(warmUrl), _TRUNCATE, "http://127.0.0.1:%u/warmup",
                            static_cast<unsigned>(ntohs(addr.sin_port)));
                CrashUploadMeta warmMeta = {};
                unsigned long warmStatus = 0;
                const unsigned char warmByte = 0;
                (void)CrashUpload_PostZipToUrl(warmUrl, "", warmMeta, &warmByte, 1, &warmStatus);
                closesocket(listenSock);
                warmSrv.join();
            } else {
                closesocket(listenSock);
            }
        }
    }
    {
        // Warm up mswsock.dll concurrent thread-helper handles before baseline handle count.
        SOCKET warmListen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (warmListen != INVALID_SOCKET) {
            sockaddr_in addr = {};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr.sin_port = 0;
            socklen_t addrLen = static_cast<socklen_t>(sizeof(addr));
            if (bind(warmListen, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0 &&
                getsockname(warmListen, reinterpret_cast<sockaddr*>(&addr), &addrLen) == 0 &&
                listen(warmListen, 16) == 0) {
                std::thread workers[9];
                for (int i = 0; i < 9; ++i) {
                    workers[i] = std::thread([addr]() {
                        SOCKET cs = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                        if (cs != INVALID_SOCKET) {
                            if (connect(cs, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0) {
                                fd_set rfds;
                                FD_ZERO(&rfds);
                                FD_SET(cs, &rfds);
                                timeval tv = { 0, 1000 };
                                (void)select(0, &rfds, nullptr, nullptr, &tv);
                            }
                            closesocket(cs);
                        }
                    });
                }
                for (int i = 0; i < 9; ++i) {
                    SOCKET acc = accept(warmListen, nullptr, nullptr);
                    if (acc != INVALID_SOCKET) {
                        closesocket(acc);
                    }
                }
                for (int i = 0; i < 9; ++i) {
                    workers[i].join();
                }
            }
            closesocket(warmListen);
        }
    }
    {
        char warmWav[16] = {};
        MMIOINFO warmMi = {};
        warmMi.fccIOProc = FOURCC_MEM;
        warmMi.pchBuffer = warmWav;
        warmMi.cchBuffer = static_cast<LONG>(sizeof(warmWav));
        HMMIO hWarm = mmioOpenA(nullptr, &warmMi, MMIO_READ);
        if (hWarm) {
            (void)mmioClose(hWarm, 0);
        }
        (void)timeBeginPeriod(1);
        (void)timeEndPeriod(1);
    }
    {
        // Warm up Windows CNG (\Device\CNG) one-time provider handles before baseline handle count.
        unsigned char warmSha[32] = {};
        unsigned char warmPub[64] = {};
        unsigned char warmSig[64] = {};
        unsigned warmRng = 0u;
        (void)TsmCrypto_Sha256Buffer("warmup", 6u, warmSha);
        (void)TsmCrypto_GenerateTestKeyAndSignSha256(warmSha, warmPub, warmSig);
        (void)TsmCrypto_VerifyEcdsaP256Sha256(warmPub, warmSha, warmSig);
        (void)BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&warmRng), sizeof(warmRng),
                              BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        // Warm up KERNELBASE!BaseDllInitializeIniFileMappings one-time \Registry\...\IniFileMapping handles.
        const std::string warmIniPath = (std::filesystem::path(g_mockBaseDir) / "warmup_ini_map.ini").string();
        char warmIniBuf[16] = {};
        (void)GetPrivateProfileIntA("warmup", "k", 0, warmIniPath.c_str());
        (void)GetPrivateProfileStringA("warmup", "k", "", warmIniBuf,
                                       static_cast<DWORD>(sizeof(warmIniBuf)), warmIniPath.c_str());
    }
    DWORD handlesBefore = 0;
    const bool hasBaselineHandles = (GetProcessHandleCount(GetCurrentProcess(), &handlesBefore) != FALSE);
    TEST_CHECK(HeapValidate(GetProcessHeap(), 0, nullptr) != FALSE);

    const TestCase kTests[] = {
        { "RvaAndSafeMem (Invariants #1, #12, #16, InitOnce)",   &Test_RvaAndSafeMem },
        { "WorldRefs (Buildings, Constructions, Vehicles, Net)", &Test_WorldRefs },
        { "StateHash (Determinism, Mutation, Corrupted Bounds)", &Test_StateHash },
        { "TwoStates_ZonesAndEconomy (Zones, Split, Inv #10)",   &Test_TwoStates_ZonesAndEconomy },
        { "TwoStates_SaveMetaAndScriptIni (Inv #4 & #5)",        &Test_TwoStates_SaveMetaAndScriptIniSafety },
        { "ModSync_HeaderBinAndWorkshopFilter (Inv #6 & #9)",    &Test_ModSync_HeaderBinAndWorkshopFilter },
        { "BuildingSwitches_Commands_SaveZip (Inv #12, Zip)",    &Test_BuildingSwitches_Commands_SaveZip },
        { "WaitingLobbyAndActionLock (Pause, Lock, Inspect)",    &Test_WaitingLobbyAndActionLock },
        { "TwoStates_Loans (Borrow Ceiling, UI Swap, Daily)",    &Test_TwoStates_Loans },
        { "TwoStates_EconomyStats (Ledgers, UI Swap, Rollover)", &Test_TwoStates_EconomyStats },
        { "SingleplayerIsolationAndReset (Dormancy, Reset, SP)", &Test_SingleplayerIsolationAndReset },
        { "VehicleDlcFilter_ScriptName_DiagLog (DLC, Remap, Diag)", &Test_VehicleDlcFilter_ScriptName_DiagLog },
        { "VehicleCargoAndScheduleSync (Train/BldSoftSync, Sched)", &Test_VehicleCargoAndScheduleSync },
        { "CameraPersistenceAndFraming (SaveMeta, Resync, Init)", &Test_CameraPersistenceAndFraming },
        { "RemoteSoundAndWarningIsolation (Sound2D/3D, Popups)", &Test_RemoteSoundAndWarningIsolation },
        { "E2E_Tier1_FeatureCoverage_R1_to_R6 (LinearBuild, Customs, BldNames, Finance, DlcRoads, Cities)", &Test_E2E_Tier1_FeatureCoverage_R1_to_R6 },
        { "E2E_Tier1_FeatureCoverage_R7_to_R12 (Transfer%, Budgets, Justice, Vehicles, Sound, Health)", &Test_E2E_Tier1_FeatureCoverage_R7_to_R12 },
        { "E2E_Tier1_FeatureCoverage_R13_to_R18 (Stability, ResearchConcurrent, ResearchSync, Footpaths, OilPump, ModModal)", &Test_E2E_Tier1_FeatureCoverage_R13_to_R18 },
        { "E2E_Tier2_BoundaryCases_R1_to_R6 (Limits, 0-Values, Unshared DLCs, Empty Strings, Rapid Fire)", &Test_E2E_Tier2_BoundaryCases_R1_to_R6 },
        { "E2E_Tier2_BoundaryCases_R7_to_R12 (Large Saves, Debt, Capacity Caps, Passenger Sync, Mute Safety)", &Test_E2E_Tier2_BoundaryCases_R7_to_R12 },
        { "E2E_Tier2_BoundaryCases_R13_to_R18 (Disconnects, Double Teardown, Extreme Brush, Orphan Techs)", &Test_E2E_Tier2_BoundaryCases_R13_to_R18 },
        { "E2E_Tier3_CrossFeatureInteractions (Pairwise Combinations Across R1..R18)", &Test_E2E_Tier3_CrossFeatureInteractions },
        { "E2E_Tier4_RealWorldScenarios (Multi-Step Workloads, Industrial, Urban, Research, Recovery)", &Test_E2E_Tier4_RealWorldScenarios },
        { "Stress_M1_Challenger_R1_R4_R5_R16 (DragContinuity, ComplexFootpaths, DlcFiltering, Finance)", &Test_Stress_M1_Challenger_R1_R4_R5_R16 },
        { "Stress_M4_Challenger_R3_R10_R11_R17 (SmoothingEMA, AudioMute, OilPumpRestoration, BadgeCharset)", &Test_Stress_M4_Challenger_R3_R10_R11_R17 },
        { "Stress_M4_Challenger2 (PlacementConcurrency, RenderPassDeterminism, SoftSyncWireFuzz)", &Test_Stress_M4_Challenger2 },
        { "Stress_M4_Challenger1_Iter2 (Charset, Concurrency, 50kmSnapping, SEHRecovery)", &Test_Stress_M4_Challenger1_Iter2 },
        { "Stress_M1_Challenger2 (InterleavedDragContinuity, SnapshotRouteMemorySafety, MultiThreadConcurrency)", &Test_Stress_M1_Challenger2 },
        { "Stress_M1_Challenger1_Iter2 (RouteBufferBitExact, SEHFootpathUpgrade, DlcBoundaryCheck)", &Test_Stress_M1_Challenger1_Iter2 },
        { "Stress_M3_Challenger2 (CivicSegregation, CrimeTourism, DemographicWeights, SingleplayerIsolation)", &Test_Stress_M3_Challenger2 },
        { "Stress_M3_Challenger1_R9_R12 (CivicSegregation, ZeroFacilities, wCit0Demographics, HealthHooks)", &Test_Stress_M3_Challenger1_R9_R12 },
        { "Stress_M5_Challenger2 (ResearchConcurrency, 32SlotSat, CityDoubleDelete, TransferJitter)", &Test_Stress_M5_Challenger2 },
        { "Stress_M5_Challenger1_R6_R7_R14_R15_R18 (TechIsolation, AsymmetricProgress, CityBounds, Telemetry)", &Test_Stress_M5_Challenger1_R6_R7_R14_R15_R18 },
        { "Stress_M6_Challenger1_R13 (TeardownSafety, MaterialValidation, BrushThrottling)", &Test_Stress_M6_Challenger1_R13 },
        { "Stress_M6_Challenger2 (TeardownConcurrency, MaterialBoundaryFuzz, BrushRecovery)", &Test_Stress_M6_Challenger2 },
        { "SettingsSync_MediaPrisonOrphanageAlerts (R2/R3 Broadcast, Upbringing, Alerts, Clamping)", &Test_SettingsSync_MediaPrisonOrphanageAlerts },
        { "Stress_Gen6_Challenger1 (FloatFuzzing, MalformedPackets, CheckboxBoundaries, StudioResilience)", &Test_Stress_Gen6_Challenger1 },
        { "JoinHubDistOfficeCarrierAndStorageVisuals (JoinHubAll, DistLinks, CarrierRecovery, StorageVis)", &Test_JoinHubDistOfficeCarrierAndStorageVisuals },
        { "CrashFixesAndRcoTrackBuilder (SafeSeh, CourtCase, DepotStopGuard, RcoTrackBuilder)", &Test_CrashFixesAndRcoTrackBuilder },
        { "SystemUiInterceptionAndNetworkTools_M9_1 (WheelScroll, PtrFilter, BlindBytes, SanitizeCheat, AreaCloneBlock)", &Test_SystemUiInterceptionAndNetworkTools_M9_1 },
        { "Stress_M9_1_Challenger1 (WheelScrollFuzz, PtrFilterBoundaries, SwitchRollback, BlindBytes, CheatSanitize)", &Test_Stress_M9_1_Challenger1 },
        { "MissingUiElementsAndBufferSafety_M9_2 (Features 26-31)", &Test_MissingUiElementsAndBufferSafety_M9_2 },
        { "Stress_M9_2_Challenger2 (GameCallsSites, WasteSlotBoundaries, CityReassignReplay, LsMaxPayload16MB)", &Test_Stress_M9_2_Challenger2 },
        { "Stress_M9_2_Challenger1 (Waypoints5Nets, StorageEmptyOscillation, BufferBoundsDestinationsSlots)", &Test_Stress_M9_2_Challenger1 },
        { "SaveSyncAndEconStatePersistence_M9_3 (Features 32-36)", &Test_SaveSyncAndEconStatePersistence_M9_3 },
        { "Stress_M9_3_Challenger1 (AutosaveCadence, TrackerFuzz, PruningStress)", &Test_Stress_M9_3_Challenger1 },
        { "Stress_M9_3_Challenger2 (SettingsIsolation, CamBranching, OwnershipPreservation, BackupIntegrity, Int64Limits)", &Test_Stress_M9_3_Challenger2 },
        { "StateHashAndTwoStates_M9_4 (Features 37-40)", &Test_StateHashAndTwoStates_M9_4 },
        { "Stress_M9_4_Challenger1 (14NetsSensitivity, FalseNegatives, FuelSpeedFuzz, 4Passengers, MachinerySync)", &Test_Stress_M9_4_Challenger1 },
        { "Stress_M9_4_Challenger2 (ResearchSwitchAntiExploit, BorderDemolition, TouristEdgeCases, StrictResearchIsolation, LegacyModeElimination)", &Test_Stress_M9_4_Challenger2 },
        { "R2Bugs_DenomReplaceAutoReplaceLineSet (M1 Bugs #1-#4)", &Test_R2Bugs_DenomReplaceAutoReplaceLineSet },
        { "R3Bugs_PersonalCarAutoBuyFactoryQueue (M2 Bugs #5-#7)", &Test_R3Bugs_PersonalCarAutoBuyFactoryQueue },
        { "R1SecondPass_WasteSetForBioCrossroadEditor (M3 R1-1A..2B)", &Test_R1SecondPass_WasteSetForBioCrossroadEditor },
        { "HookFixesAndRunAudit_M1 (Removed9, FireDispatch, AssignCo, RunAudit)", &Test_HookFixesAndRunAudit_M1 },
        { "Audit7Fixes_M1 (Bugs #1-#7 Sync, Skip, CopyWeights, Pre-GameRules)", &Test_Audit7Fixes_M1 },
        { "LanDiscoveryAndAddressNormalization_M1 (F1-F5)", &Test_LanDiscoveryDirectSmoke_M1 },
        { "SteamFreeSessionAndModSync_M2 (F6-F8)", &Test_SteamFreeSessionAndModSyncDirectSmoke_M2 },
        { "LanUiBrowserHostIpAndToasts_M3 (F9-F11)", &Test_LanUiBrowserHostIpAndToastsDirectSmoke_M3 },
        { "LanE2eSuite_M4 (145 Cases: F1-F11, Tiers 1-5)", &Test_LanE2eSuite_M4 },
        { "HotfixV171_CrashesHostLostSteamFriendsAckSpeed (Issues #1-#4)", &Test_HotfixV171_All },
        { "RcoRailConstructionFixes (Bugs #1-#6: SiteStopFilter, DemolArg6, RailChain, QueueReorder, 0x7D8BE8)", &Test_RcoRailConstructionFixes_All },
        { "TwoStatesResearchDesyncFixes (HashResearch, MidStep DailyUpdate/Customs, BeforeStep Idempotency)", &Test_TwoStatesResearchDesyncFixes },
        { "RcoRefuelHeldFrameAndSoftSyncFixes (VehicleRefuel float ABI, HeldFrame SameTick Refresh, SoftSync Exact Cargo, DesyncBreakdown)", &Test_RcoRefuelHeldFrameAndSoftSyncFixes },
        { "Perf_BldPtrOwnerCacheParityAndInvalidation (1A: 512+ Overflow, Gen Bumps, SessionRunning Gate)", &TestPerf_BldPtrOwnerCacheParityAndInvalidation },
        { "Perf_SinglePassDemographicsAndUiCacheParity (1B+1D: Early/Late SubStep, 3 Predicates, Held UI Cache, Backfill, 365 Hist SEH)", &TestPerf_SinglePassDemographicsAndUiCacheParity },
        { "Perf_InPlaceEconAttributionAndNestedVehicleOverride (1E: Zero-Delta, 5-memcmp, Nested Vehicle Scope, Illness Direct, Scratch)", &TestPerf_InPlaceEconAttributionAndNestedVehicleOverride },
        { "Perf_ResearchAndVehLicenseMountCache (1C: VehKey Cache, Mask Equivalence Skip, hasUnresolvedBldPtr, 7+ Invalidations)", &TestPerf_ResearchAndVehLicenseMountCache },
        { "Perf_SiteRandFlatTableAndSwitchInPlaceCompare (2A-2C: SiteRand 2048 Flat, KeyDown/SetEvent Cache, Switch In-Place & Backoff, Coalesced SEH)", &TestPerf_SiteRandFlatTableAndSwitchInPlaceCompare },
        { "Perf_TcpNoDelayAndSteamP2PRingBuffer (3A-3B: TCP_NODELAY, 16MB Power-of-2 Ring Buffer, Scratch Reuse, s_dataCv)", &TestPerf_TcpNoDelayAndSteamP2PRingBuffer },
        { "Perf_M6TsUiAndHeldFrameOptimizations (M6: CitLifespan Dirty Hook, AfterSubStep UI Cache, Hist Dirty Mask, Loan Fast-Path, HeldFrame Coalesced SEH)", &TestPerf_M6TsUiAndHeldFrameOptimizations },
        { "SpaceProgramPhase2_DeterminismOrbitsSoftSyncMixedDlc (RNG Sites, hashSpace, SoftSync Exclusion, -119 VehicleType ScriptName, orbits.dta Zip)", &Test_SpaceProgramPhase2_DeterminismOrbitsSoftSyncMixedDlc },
        { "SpaceProgramPhase3_MutatorsPadSwitchesAndCameraIsolation (4 Space kSites, Zero-Pre-Mutation Deorbit/Reentry/Abort, Pad 0xCD8/0xE34, VehicleSwitches, Tools/WORLD+0x14)", &Test_SpaceProgramPhase3_MutatorsPadSwitchesAndCameraIsolation },
        { "SpaceProgramPhase4_TwoStatesSpaceRace (Milestones, $REQUIRE_MISSION, CommercialPayout, OrbitOwners, MissionControlUI, BorderUnion, Persistence)", &Test_SpaceProgramPhase4_TwoStatesSpaceRace },
        { "CrashUpload_ZipBundleDedupAndHttpPost (ZIP, Dedup, Settings, WinHTTP POST)", &Test_CrashUpload_ZipBundleDedupAndHttpPost },
        { "NetworkFramingAndConcurrencyStress (ACK-Paced Sentinel, 1B/7B TCP, LockstepNet MT)", &Test_NetworkFramingAndConcurrencyStress },
        { "V186DesyncFixes_BuildRayRoadLinkAndBldDump (CameraRayGuard, RoadEdgeGeoFallback, BldDumpNoBlindSpot)", &Test_V186DesyncFixes_BuildRayRoadLinkAndBldDump },
        { "LiveE2eGameplayHelpers_ProbeParityAndBootstrap (MenuScan, PosKeyDepot, LoanCmd, BorderPlaceRefusal)", &Test_LiveE2eGameplayHelpers_ProbeParityAndBootstrap },
        { "SessionTransitionFixes_BudgetCameraPlanLogAndTelemetry (StaleUnlimited, NewGameCam, LockstepPlanLog, TelemetryReset)", &Test_SessionTransitionFixes_BudgetCameraPlanLogAndTelemetry },
        { "V189DesyncAndCrashFixes (BuildCurvePickModes, MidDayTimerReset, HoverNodeDemolish, C3dMeshRender)", &Test_V189DesyncAndCrashFixes },
        { "ChaosPropertyFuzz_DirtyGlobalsCaptureAndInterleaving (500x Poison/Timer, C3dMeshFuzz, SwitchCapture, TwoStates)", &Test_ChaosPropertyFuzz },
        { "PacingAndHeldFrameSmoothness (AdaptiveWindow, ProportionalPacing, ClientFlush, HeldFrameDecay)", &Test_PacingAndHeldFrameSmoothness },
        { "V1817_ForkliftJoinHubAndSaveDelta (CargoDtor0x124C10, ZeroInit, VehicleCopy, JoinHubBMod, SaveDelta, P2PBulk)", &Test_V1817_ForkliftJoinHubAndSaveDelta },
        { "V1818_ConflictDeterminismAndDesyncDumps (PluginConflict, VehSuppress, StateHashUtils, DesyncBuckets, Visibility)", &Test_V1818_ConflictDeterminismAndDesyncDumps },
        { "Wave2_BuildingDemolitionFixes (Dialog424UiGate, SwitchMask0xEB1, Drain0x150420, Dedup350ms, Idempotency)", &Test_Wave2_BuildingDemolitionFixes },
        { "Wave2_F1DeterminismAndPickModes (RenderWorldTerrainRestore, ClearHover0xA2E658, BuildModePick, RoadSnapFlags, PoisonWidth)", &Test_Wave2_F1DeterminismAndPickModes },
        { "Wave2_SettingsSyncAndCoMoveIn (CoPositiveB00, PassiveBorderClamp, AutoPurchaseFilter, StateHashBldFields)", &Test_Wave2_SettingsSyncAndCoMoveIn },
        { "Wave2_InviteAndWorkerRelocateGuards (InviteCitizensValidation, UnlimitedMoney0x5A0, WorkerRelocateGuards)", &Test_Wave2_InviteAndWorkerRelocateGuards },
        { "V1818_SteamGnsSaveTransferE2E (GNS Handshake, Cold/Warm SaveDelta, AckBatching, Disconnect, TCP E2E)", &Test_V1818_SteamGnsSaveTransferE2E },
        { "V1820_Bug1And3_RoadCrashAndOneWayTwoWay (OneWayTwoWayUpgrade, DragNode+0x428/+0x430, ConcurrentPlace)", &Test_V1820_Bug1And3_RoadCrashAndOneWayTwoWay },
        { "V1820_Bug2And4_SaveLoadAndModalUi (LoadGenVerify, Rearm/Timeout, WndProcOverlay, SyncBlockDimmer)", &Test_V1820_Bug2And4_SaveLoadAndModalUi },
        { "V1820_Bug5_DecorPavementsAndTrees (SecondRoadCarried/0xF6CC, TreeTimer/StepPress/MultiBatchSaplings)", &Test_V1820_Bug5_DecorPavementsAndTrees },
        { "V1820_Bug6_ClientToolcoAndAutoSearchPreservation (ToolCOLive0xD4E8/0xD0, FingerprintCache, AutoSearch0xC838)", &Test_V1820_Bug6_ClientToolcoAndAutoSearchPreservation },
        { "V1822_DesyncAndDlcFixes (1665-Bld SoftSync Sweep, 0.01t BldStorage Hash, BaseEletricUhigh & DLC Rollback)", &Test_V1822_LargeMapSoftSyncAndQuantizedStorageHash },
        { "V1822_DlcRoadRollbackAndBaseAllowance (eletric_uhigh0 typeId=20, HookedRoadCommit & Drag Abort)", &Test_V1822_DlcRoadRollbackAndBaseAllowance },
        { "V1822_CrashFixes (0x6F09F0 HeldFrame Bypass + VectorGuard & DestroyBuilding/Dtor Citizen Scrub)", &Test_V1822_CrashFixes },
        { "V1823_RailBlockLifetimeAndNetworksDeterminism (0x238E80/0x23E210/0x2431F0 +0x710 Scrub, Upgrade Isolation, 3D Demol)", &Test_V1823_RailBlockLifetimeAndNetworksDeterminism },
        { "V1823_SoftSyncBoundaryRefreshAndRollover (Boundary Veh/Bld/Rollover +0xDE0/+0xDE8, Despawn, 532-Bld Sweep)", &Test_V1823_SoftSyncBoundaryRefreshAndRollover },
        { "V1823_LoadingScreenPostLoadRaceGuard (C3DDLL64 StartLoadingScreen..StopLoadingScreen WorldLoading Guard)", &Test_V1823_LoadingScreenPostLoadRaceGuard },
        { "V1823_ModSyncWipTextDupAndLoadClear (WIP TEXT Exclusion, Dup Dedup, TickMainThread DLC Mask, EndSession Parity)", &Test_V1823_ModSyncWipTextDupAndLoadClear },
        { "Perf_StateHashHeldFrameAndDiagLog (Raw Net/Space/Util Cache, Flat ViewHash, 2-Pass Restore, 16KB/200ms DiagLog)", &Test_Perf_StateHashHeldFrameAndDiagLog },
        { "Perf_SoftSyncScratchMissMapAndResCache (HostTick Scratch, MissIdTable, Raw Space Check, ResHash Cache)", &Test_Perf_SoftSyncScratchMissMapAndResCache },
        { "Perf_CommandsSboMemoAndRoadSyncAtomicQueue (128B SBO, Skip Deletes, Tool Memo, RailBlock LoadGuard & Memmove)", &Test_Perf_CommandsSboMemoAndRoadSyncAtomicQueue },
        { "Perf_LsMessageSsoBulkAndSaveDeltaSinglePass (64B SSO, Batch Poll, Chunked Bulk, SinglePass >80% Abort, 256KB Recv)", &Test_Perf_LsMessageSsoBulkAndSaveDeltaSinglePass },
        { "Perf_TwoStatesOverlayCacheAndZeroVirtualQuery (81pt BorderCache, CountLimitCache, VQ==0 Mode=1, Minimized Ticks)", &Test_Perf_TwoStatesOverlayCacheAndZeroVirtualQuery },
        { "V1824_FiveCrashFixes (WaveReadMMIO, RenderBMF, LoadingQuiesce, OpenWinReplay, SiteOfficeScrub, WorkshopUAF)", &Test_V1824_FiveCrashFixes },
        { "V1825_Wave2Part1Fixes (Mode0ResearchIso, CityDelRetAndWnd, VehWndClear, LineAcceptGate, FactoryDirGate)", &Test_V1825_Wave2Part1Fixes },
        { "V1827_AudioUafPrevCrashAndPostLoadRngVis (C3D_SOUND3D/2D Voice UAF, CleanShutdown & Desync PrevFilter, Whitelist SiteRand & OffCam Vis)", &Test_AudioUafAndPrevCrashCleanShutdown },
        { "V1827_TerraformingBrushAndSecondRoadParity (PressOrder, StepLatch, Level2Lock, ExcavatorRelease, DemolishGround, FoliageResnap, SecondRoad)", &Test_TerraformingBrushAndSecondRoadPlacementParity },
        { "V1827_LargeMapSoftSyncAndMode1DepotPurchase (1721-Bld Adaptive Sweep/Cadence Convergence, Mode=1 ID-Owned CO/Depot Purchase)", &Test_LargeMapSoftSyncHealAndMode1DepotPurchase },
        { "V1828_Step7StartupAndHandoff (24s Join/GNS Budget, Load Heartbeats Sliding Deadline, Single-Port Upgrade/Fallback, Live Step7 UI)", &Test_V1828_Step7StartupAndHandoff },
        { "V1828_TreePlantingAndFoliageSync (TreeBrush Species/Radius/66ms Timer/StepTap, C3D_FOREST SimThread Sync, FoliageGrid 0x60F980, Clearing)", &Test_V1828_TreePlantingAndFoliageSync },
        { "V1828_ClientSteamAchievements ($ProgressIdent Client Wipe Restore, SP/Cheat Isolation, Mode=0 Parity & Mode=1 West/East Entity/Trabi/Space Eval)", &Test_V1828_ClientSteamAchievements },
        { "V1829_Mode0CitizenShiftAndBuildModeSync (Mode0 BuildMode/AutoSearch Parity, Citizen +0x670 ShiftMul, VisualMesh PrivateRng, PackMode Env)", &Test_V1829_Mode0CitizenShiftAndBuildModeSync },
        { "DllSync_OriginalCodeAndHookChainPermutations (Snapshot RO, RIP Relocator, 6-Arg Chain, 3! SHA-256 Perms, 200x Toggle Fuzz)", &Test_DllSync_OriginalCodeAndHookChainPermutations },
        { "DllSync_RawTextPatchTrackingAndRollback (blackbox_probe VirtualProtect Patch, Disable/Quarantine Rollback, Hook Overlap)", &Test_DllSync_RawTextPatchTrackingAndRollback },
        { "DllSync_CryptoSha256AndEcdsaSignatureSecurity (NIST FIPS 180-4 SHA-256, >128KB Stream, CNG ECDSA P-256 Tamper Matrix)", &Test_DllSync_CryptoSha256AndEcdsaSignatureSecurity },
        { "DllSync_RpmpMod4FuzzAntiRceAndVirtualIni (500+ RPMPMOD4 Fuzz, Anti-RCE, SHA-256 Mismatch, coop_probe Virtual .ini VFS)", &Test_DllSync_RpmpMod4FuzzAntiRceAndVirtualIni },
        { "DllSync_IatDeterminismSandboxAndEngineIsolation (ASLR Dual-Base 1000-Tick Bit Equality, 0-Bit Engine SiteRand Drift)", &Test_DllSync_IatDeterminismSandboxAndEngineIsolation },
        { "DllSync_CoopSdkTwoStatesSaveDeltaAndDesyncAttribution (LS_CMD_PLUGIN_OPAQUE, TwoStates Policies, RPMPPLG1 SaveDelta, DESYNC_DUMP & VEH)", &Test_DllSync_CoopSdkTwoStatesSaveDeltaAndDesyncAttribution },
        { "DllSync_FrontlineMultiRootWipAndCustomResources (FrontlineLoader/rml Multi-Root & .ini VFS, .frontline-owned 9100000001/2 WIP, 65+ Custom Resources)", &Test_DllSync_FrontlineMultiRootWipAndCustomResources },
        { "TesmioLoaderBackcompat_V3V4V5 (Exports v3/0.4.6, Page-Guarded v3 Host, v4 Host Fallback, Bundled v5 Interop, Sidebar Icon Self-Sync)", &Test_TesmioLoaderBackcompat_V3V4V5 },
        { "V1833_BrushViewScopeAndStepTapTarget (Brush Replay ViewListScope, Shortlist Clear, 2ndRail, Step-Tap Target)", &Test_V1833_BrushViewScopeAndStepTapTarget },
        { "V1833_ShutdownPresentAndVehBypass (WM_DESTROY PresentHook Bypass, External LdrShutdown VEH Guard)", &Test_V1833_ShutdownPresentAndVehBypass },
        { "TenPlayerOneStateHub_Wave3 (RPMPANN2, 64SlotP2P, 10PeerStarLockstep, HostOnlySpeed, SinglePeerDesync, TJoinHotJoin)", &Test_TenPlayerOneStateHub },
        { "V1837_AutoConnExitCrashDlcAndSoftSyncFixes (A1/A2/D2 AutoConn+Ctrl+400mScope, C1 SteamShutdown+LastCrash, C2 CityDelete, D1 cwc+LockedDlc, D3..D5)", &Test_V1837_AutoConnExitCrashDlcAndSoftSyncFixes },
        { "TwoStatesVehicleOwnershipAndAutoReplace (PtrMap, Shift/0x41E054, v2Save/LegacyHeal, NoBorderFlip, CreateVeh a7=0, AutoReplaceIso+PfFilter)", &Test_TwoStatesVehicleOwnershipAndAutoReplace },
        { "V1839_PlayerBugsAndCrashGuards (covered_mck 49B CRLF, 1920-1950 Pre-Made Map, Shortlist Fast-Path, P1..P5 Crash Guards)", &Test_V1839_PlayerBugsAndCrashGuards },
        { "V1839_DesyncFixesAndSoftSync (D1a/D1b/E01 Cit+Customs+Lobby, D3/A3/D4 Place+Demol+Ped, A1/D2a-c/D5 Research+Bay+CO+Container+Sweep)", &Test_V1839_DesyncFixesAndSoftSync },
        { "V1839_FarmFieldsEndToEnd (Placement/Constructions Vis+Dedup, TwoStates 1x Weight, SoftSync List0+Parked+CropStage)", &Test_V1839_FarmFieldsEndToEnd },
        { "V1841_TelemetryFixesAndGuards (Goldberg/DX11, DO+0xFC0, Step7Barrier, Road+0x798/Cargo/CO, Cam/Timer/Footpath/endPort, CitSample)", &Test_V1841_TelemetryFixesAndGuards },
    };

    for (const auto& tc : kTests) {
        if (!TestMatchesFilter(tc.name)) continue;
        ++g_totalTests;
        DWORD hStart = 0;
        const bool hasHStart = (GetProcessHandleCount(GetCurrentProcess(), &hStart) != FALSE);
        printf("[RUN ] %s ...\n", tc.name);
        bool ok = tc.fn();
        if (ok && HeapValidate(GetProcessHeap(), 0, nullptr) == FALSE) {
            printf("[FAIL] %s: process heap corruption detected by HeapValidate!\n", tc.name);
            ++g_failedAssertions;
            ok = false;
        }
        ResetMockWorldMemory();
        DWORD hEnd = 0;
        if (hasHStart && GetProcessHandleCount(GetCurrentProcess(), &hEnd) != FALSE && hEnd > hStart + 8u) {
            printf("[WARN] %s: handle count increased +%llu (%lu -> %lu)\n",
                   tc.name, static_cast<unsigned long long>(hEnd - hStart),
                   static_cast<unsigned long>(hStart), static_cast<unsigned long>(hEnd));
        }
        if (ok) {
            ++g_passedTests;
            printf("[PASS] %s\n", tc.name);
        } else {
            printf("[FAIL] %s\n", tc.name);
        }
    }

    ResetMockWorldMemory();

    DWORD handlesAfter = 0;
    if (hasBaselineHandles && GetProcessHandleCount(GetCurrentProcess(), &handlesAfter) != FALSE) {
        const long long handleDelta = static_cast<long long>(handlesAfter) - static_cast<long long>(handlesBefore);
        printf("[CHK ] Process handles: before=%lu, after=%lu, delta=%lld\n",
               static_cast<unsigned long>(handlesBefore),
               static_cast<unsigned long>(handlesAfter),
               handleDelta);
        if (handlesAfter > handlesBefore + 24u) {
            printf("[FAIL] Handle leak detected across test suites: delta=%lld (> 24)\n", handleDelta);
            ++g_failedAssertions;
        }
    }

    // Cleanup temporary test directory
    if (g_mockBaseDir[0]) {
        std::error_code ec;
        std::filesystem::remove_all(g_mockBaseDir, ec);
    }
    if (g_mockExeBuffer) {
        VirtualFree(g_mockExeBuffer, 0, MEM_RELEASE);
        g_mockExeBuffer = nullptr;
    }

    printf("================================================================\n");
    printf(" Result: %d / %d test suites passed (%d failed assertions)\n",
           g_passedTests, g_totalTests, g_failedAssertions);
    printf("================================================================\n");

    int code = (g_passedTests == g_totalTests && g_failedAssertions == 0) ? 0 : 1;
    return code;
}
