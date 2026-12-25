// SPDX-License-Identifier: GPL-3.0-only
// Two-States mode ("Два государства") & Map Border / World Size expansion.
//
// Gameplay modes:
//   0 = COOP_MODE_ONE_STATE  ("Одно государство" - shared republic, shared treasury, full map)
//   1 = COOP_MODE_TWO_STATES ("Два государства"  - West Republic [Host] & East Republic [Client],
//                             separate Ruble/Dollar treasuries, X=0 border with shared border zone,
//                             building/network ownership protection, inter-state money transfers)
//
// Map expansion:
//   - Runtime C3D_TERRAIN::GetTerrainBoundary* IAT hooks + script.ini patcher to unlock the 2 km
//     restricted buffer around standard 20x20 km maps (256 km^2 -> ~388 km^2 playable area).
//   - 30x30 km (900 km^2) expanded map generator from any loaded map/save.
#pragma once

#include "tesmio_plugin.h"
#include "../core/engine_rva.h"
#include "../core/version.h"

static constexpr int TWO_STATES_MAX_PLAYER_SLOTS = REPUBLICMP_MAX_ONE_STATE_PLAYERS;

struct SavedPlayerCam {
    bool  valid = false;
    float pos[3] = { 0.0f, 0.0f, 0.0f };
    float look[3] = { 0.0f, 0.0f, 0.0f };
    char  playerId[64] = "";
};

enum CoopStateMode {
    COOP_MODE_ONE_STATE = 0,
    COOP_MODE_TWO_STATES = 1,
};

enum CoopSpeedControlMode : int {
    COOP_SPEED_HOST_ONLY     = 0,
    COOP_SPEED_CLIENT_PAUSE  = 1,
    COOP_SPEED_CLIENT_NORMAL = 2,
    COOP_SPEED_FULL_EQUAL    = 3,
};

inline constexpr int ClampCoopSpeedControlMode(int mode)
{
    return (mode < COOP_SPEED_HOST_ONLY)
        ? COOP_SPEED_HOST_ONLY
        : ((mode > COOP_SPEED_FULL_EQUAL) ? COOP_SPEED_FULL_EQUAL : mode);
}

enum TwoStatesBorderOrientation {
    COOP_BORDER_VERTICAL = 0, // Center vertical border X = 0 (West X < 0 vs East X > 0)
    COOP_BORDER_DIAGONAL = 1, // Bottom-left (-X,-Z) to top-right (+X,+Z) diagonal X = Z
};

enum LsLoanOp {
    LOAN_OP_BORROW        = 1,
    LOAN_OP_REPAY_PARTIAL = 2,
    LOAN_OP_REPAY_FULL    = 3,
};

#pragma pack(push, 1)
struct LsStateTransfer {
    int fromState; // 1 = Host (West), 2 = Client (East)
    int toState;   // 1 = Host (West), 2 = Client (East)
    double rubles;
    double dollars;
};

struct LsLoanCommand {
    int32_t    op;           // LsLoanOp: 1 = borrow, 2 = partial repay, 3 = full repay
    int32_t    ownerSubType; // 0 = State 1 (West SSR), 1 = State 2 (East SSR)
    int32_t    ownerLoanOrd; // 0..M-1 index among ownerSubType's loans (for repay)
    SovietLoan loan;         // 40-byte loan record (new loan on borrow, updated/repaid loan on repay)
    double     dRub;         // treasury delta in RUB (+amount on borrow, -repay on repay)
    double     dUsd;         // treasury delta in USD (+amount on borrow, -repay on repay)
    float      dStats[4];    // delta of world + 0x11718..0x11724 ($Loan_Ballance_USD, $Loan_Interest_USD, $Loan_Ballance_RUB, $Loan_Interest_RUB)
};
#pragma pack(pop)
static_assert(sizeof(LsLoanCommand) == 84, "LsLoanCommand wire size must be 84 bytes");

#ifndef TRACKER_HEALTH_CAUSE_COUNT
#define TRACKER_HEALTH_CAUSE_COUNT 12
#endif
#ifndef TRACKER_HAPPY_CAUSE_COUNT
#define TRACKER_HAPPY_CAUSE_COUNT  23
#endif

struct StateTrackerSlice {
    float   healthSum[TRACKER_HEALTH_CAUSE_COUNT];
    int32_t healthCnt[TRACKER_HEALTH_CAUSE_COUNT];
    float   happySum[TRACKER_HAPPY_CAUSE_COUNT];
    int32_t happyCnt[TRACKER_HAPPY_CAUSE_COUNT];
};

void TwoStates_Bind(const TsmHost* host);
bool TwoStates_Install();
void TwoStates_RequestSessionHooksInstall();
void TwoStates_CancelPendingSessionHooksInstall();
bool TwoStates_HasPendingSessionHooksInstall();
bool TwoStates_AreSessionHooksInstalled();
int  TwoStates_InstallPendingSessionHooksOnMainThread();
bool TwoStates_IsWorldLoadPrepared();
bool TwoStates_ShouldBlockUnloadedWorldAccessForTest(bool persistenceHooksInstalled, bool econHooksInstalled, bool worldLoaded);
void TwoStates_ResetLazyHooksStateForTest();

// Host choice before starting a session (propagated to the client in SessionWelcomeV74).
void TwoStates_SetMode(int mode);
int TwoStates_GetMode();
bool TwoStates_IsActive(); // true while a session (or local test) has COOP_MODE_TWO_STATES active

// Mode=0 max players (2..10, default 10) & mid-game hot-join policy (default true).
// TwoStates_GetEffectiveMaxPlayers() strictly returns 2 when TwoStates_GetMode() == COOP_MODE_TWO_STATES.
void TwoStates_SetMaxPlayers(int maxPlayers);
int  TwoStates_GetMaxPlayers();
int  TwoStates_GetEffectiveMaxPlayers();
void TwoStates_SetAllowHotJoin(bool allow);
bool TwoStates_GetAllowHotJoin();

int  TwoStates_GetSpeedControlMode();
void TwoStates_SetSpeedControlMode(int mode);
int  TwoStates_CycleSpeedControlMode();
bool TwoStates_ApplyAutoSpeedModeEnv();

// 10-slot player camera persistence (slot 1..10; slots 1 & 2 stay mirrored with cam1/cam2).
void TwoStates_SetSavedSlotCamera(int slot, const float pos[3], const float look[3], const char* playerId = nullptr);
bool TwoStates_GetSavedSlotCamera(int slot, float outPos[3], float outLook[3],
                                  char* outPlayerId = nullptr, size_t playerIdCap = 0);
void TwoStates_SetLocalPlayerSlotHint(int slot);
int  TwoStates_GetLocalPlayerSlotHint();

// Half-width of the shared border strip around X = 0 (default 250.0f meters -> 500m strip [-250..+250]).
void TwoStates_SetBorderHalfWidth(float meters);
float TwoStates_GetBorderHalfWidth();

// Border orientation: 0 = center vertical (X = 0), 1 = diagonal SW-NE (X = Z).
void  TwoStates_SetBorderOrientation(int orient);
int   TwoStates_GetBorderOrientation();
float TwoStates_BorderSignedDistance(float x, float z);
void  TwoStates_NotePreloadBorderSettingEdited(bool editedOrient, bool editedWidth);
void  TwoStates_NotePreloadMaxPlayersEdited();
void  TwoStates_NotePreloadSpeedModeEdited();
bool  TwoStates_TakePreloadSpeedModeEdited();

// Whether each state receives 100% of the save's starting money (true, default) or splits 50/50 (false).
void TwoStates_SetFullStartingCapital(bool full);
bool TwoStates_GetFullStartingCapital();

// Local player's state index: 1 = West Republic (Host), 2 = East Republic (Client).
int TwoStates_LocalState();
const char* TwoStates_StateName(int state);

// Session lifecycle (called by save_sync and determinism load hook).
void TwoStates_CaptureLobbyBaseMoney();
void TwoStates_PrepareHostSave(bool isResync, double* outRub, double* outUsd);
void TwoStates_ReapplyWaitingLobbySettings();
bool TwoStates_IsLoadedFromCoopSave();
void TwoStates_OnSessionJoined(bool isHost, int mode, float borderHalfWidth, bool expandBorders,
                               const double stateRub[2], const double stateUsd[2],
                               int borderOrientation = -1);
void TwoStates_OnWorldLoaded();
void TwoStates_OnSessionEnded();
bool TwoStates_ShouldApplyLiveWorldOnJoin(bool hasExeBase, bool beforeLoadPrepared,
                                          bool worldLoading, bool unloadedRealWorld);

// Per-state treasury access (state: 1 or 2).
double TwoStates_GetRubles(int state);
double TwoStates_GetDollars(int state);
double TwoStates_LocalRubles();
double TwoStates_LocalDollars();
void TwoStates_SyncBalancesFromHost(double r1, double r2, double u1, double u2);

// Deterministic Lockstep hooks:
//   - Around Apply(const Command& c) in commands.cpp
void TwoStates_BeginCommand(int ownerState);
void TwoStates_EndCommand(int ownerState);
int  TwoStates_GetCommandOwner();
void TwoStates_CloseDenominationPopups(BYTE* world);
void TwoStates_ApplyDenomination(BYTE* world);
void TwoStates_GetNetTradeForTest(int state, double* outRub, double* outUsd);
bool TwoStates_ApplyTransferCommand(const LsStateTransfer& t);
void TwoStates_RequestTransfer(double rubles, double dollars);
bool TwoStates_ApplyLoanCommand(const LsLoanCommand& cmd);
void TwoStates_GetLoanDebt(int state, double* outRubDebt, double* outUsdDebt, int* outLoanCount = nullptr);
bool TwoStates_SubmitSmokeLoan(int stateOwner, bool isBorrow, bool isUsd, double amount);

//   - Around simulation step (HookedSimStep .. Determinism_AfterLate)
void TwoStates_BeforeSubStep(BYTE* world, bool isEarly);
void TwoStates_AfterSubStep(BYTE* world, bool isEarly);
void TwoStates_BeforeStep(BYTE* world);
void TwoStates_AfterStep(BYTE* world);

//   - Around local UI / tool frames so the game HUD and windows show the local state's balance
void TwoStates_UiBegin();
void TwoStates_UiEnd();
void TwoStates_RestoreUiMoneySwap();
void TwoStates_ToolMoneyBegin(double* outSavedSimRub, double* outSavedSimUsd);
void TwoStates_ToolMoneyEnd(double savedSimRub, double savedSimUsd);

// Territory, building & vehicle ownership checks:
int  TwoStates_BuildingPosKey(float x, float z);
void TwoStates_RegisterBuildingOwner(int buildingId, int ownerState);
int  TwoStates_GetBuildingOwner(int buildingId, float x, float z);
int  TwoStates_GetBuildingOwnerSlot(const BYTE* buildingPtr);
void TwoStates_RegisterVehicleOwner(int vehicleId, int ownerState);
void TwoStates_RegisterVehiclePtrOwner(const BYTE* vehiclePtr, int ownerState);
void TwoStates_UnregisterVehiclePtrOwner(const BYTE* vehiclePtr, int erasedVecSlot);
int  TwoStates_GetVehicleOwner(int vehicleId, const BYTE* vehiclePtr);
void TwoStates_RecordAutoReplaceRule(int stateOwner, const char* targetScript, const char* newScript);
void TwoStates_MountAutoReplaceRulesForState(BYTE* world, int stateOwner);
int  TwoStates_GetReplaceSpawnOwner();
int  TwoStates_GetAutoReplaceFilterOwner();

// Zone at world X: 1 = West territory, 0 = Shared Border Zone, 2 = East territory.
int TwoStates_GetZoneAt(float x, float z);
int TwoStates_GetStateAtWorldPos(float x, float z);
bool TwoStates_SampleTerrainHeight(float wx, float wz, float* outY);
bool TwoStates_CanBuildAt(float x, float z, int state = 0);
bool TwoStates_CanDemolishAt(float x, float z, int state = 0);
bool TwoStates_CanControlBuilding(int buildingId, float x, float z, int state = 0);
bool TwoStates_CanControlVehicle(const BYTE* vehiclePtr, int state = 0);

// Checks with rate-limited Russian UI log + on-screen Toast notification when refused.
bool TwoStates_CheckBuildAllowed(float x, float z, const char* actionDesc);
bool TwoStates_CheckDemolishAllowed(float x, float z, const char* actionDesc);
bool TwoStates_CheckBuildingControlAllowed(int buildingId, float x, float z, const char* actionDesc);
bool TwoStates_CheckBuildingControlAllowed(const BYTE* buildingPtr, const char* actionDesc = nullptr);
bool TwoStates_CheckVehicleControlAllowed(const BYTE* vehiclePtr, const char* actionDesc);

// Current cursor & camera position in the world (for HUD & partner sync).
bool TwoStates_GetCursorWorldPos(float* outX, float* outY, float* outZ);
bool TwoStates_GetCameraPos(float* outX, float* outY, float* outZ);
bool TwoStates_GetCameraLookAt(float* outX, float* outY, float* outZ);
bool TwoStates_GetCameraView(float pos[3], float lookAt[3]);
bool TwoStates_ApplyCameraView(const float pos[3], const float lookAt[3]);
void TwoStates_ComputeInitialFramingFallback(bool isHost, bool isTwoStates, float outPos[3], float outLook[3]);
void TwoStates_ApplyInitialFraming(bool isHost, bool isTwoStates, float outPos[3] = nullptr, float outLook[3] = nullptr);
void TwoStates_CapturePreResyncCamera();
bool TwoStates_HasCapturedResyncCamera();
bool TwoStates_JumpCameraTo(float wx, float wz);
bool TwoStates_JumpCameraToPartner();
bool TwoStates_JumpCameraToSlot(int slot);
void TwoStates_GetPlayerColorRgba(int colorIdx, uint8_t* outR, uint8_t* outG, uint8_t* outB);
void TwoStates_TickPendingCameraRestore();
bool TwoStates_GetPendingCameraRestoreForTest(float outPos[3], float outLook[3], int* outRemaining, int* outFrameCount);
bool TwoStates_TestMinimapRotResetForTest();

// Minimap geometry & camera yaw helpers (shared between HUD minimap & camera view)
float MinimapCameraYaw(float posX, float posZ, float lookX, float lookZ);
float MinimapCameraYaw(const float pos[3], const float look[3]);
bool  MinimapWorldToPx(float worldX, float worldZ, float cx, float cy, float mapSize,
                       float* outPx, float* outPy, float margin = 2.0f);

// 3D World Overlays, Native Minimap Borders & Toast notifications:
void TwoStates_SetShow3DBorder(bool on);
bool TwoStates_GetShow3DBorder();
void TwoStates_SetShowMinimapBorders(bool on);
bool TwoStates_GetShowMinimapBorders();
void TwoStates_PingAtCursor();
void TwoStates_AddToast(const char* text, int colorKind = 0);
void TwoStates_AddToastAtTickForTest(const char* text, int colorKind, unsigned long long createdMs);
void TwoStates_ClearToastsForTest();
int TwoStates_GetToastCountForTest();
bool TwoStates_GetToastForTest(int index, char* outText, size_t outCap,
                               int* outColorKind, unsigned long long* outDurationMs);
void TwoStates_DrawOverlay();

// Map expansion: unlock 2km border buffer on all maps (20x20 km full area)
void TwoStates_SetExpandBorders(bool on);
bool TwoStates_GetExpandBorders();
bool TwoStates_GetChosenExpandBorders();
void TwoStates_ApplyClientSessionExpandBorders(bool expandBorders);
void TwoStates_ApplyExpandedTerrainBorders();
bool TwoStates_PatchSaveScriptIni(const char* saveDir, float customWorldSizeMeters = 0.0f);

// Persistent global Co-op settings (republicmp_settings.ini)
void TwoStates_LoadSettings();
void TwoStates_SaveSettings();
const char* TwoStates_GetSavedJoinAddress();
void TwoStates_SetSavedJoinAddress(const char* addr);
bool TwoStates_GetSendClientLogs();
void TwoStates_SetSendClientLogs(bool send);
bool TwoStates_GetUploadCrashReports();
void TwoStates_SetUploadCrashReports(bool enabled);
const char* TwoStates_GetCrashUploadUrl();

// Separate Singleplayer vs Co-op Save Banks (media_soviet\save <-> save_sp / save_coop)
bool TwoStates_MountSaveBank(bool wantCoop);
bool TwoStates_IsCoopBankMounted();
bool TwoStates_GetLatestCoopSaveName(char* outName, size_t outSize);
bool TwoStates_PromoteStagingSavesInDir(const char* saveBankDir);
void TwoStates_SetImportingSpSave(bool importing);
bool TwoStates_IsImportingSpSave();

// Per-save Co-op metadata (republicmp_coop.ini) & save/load hooks
void TwoStates_BeforeAnyWorldLoad();
void TwoStates_OnAnyWorldLoaded(bool isLockstepSessionLoad);
bool TwoStates_TriggerQuickCoopSave();
bool TwoStates_IsSaveInProgress();
unsigned long long TwoStates_GetCompletedSaveCount();

// Feature 32: Deterministic Co-op Autosaves & Client Backup
#define COOP_AUTOSAVE_INTERVAL_SECONDS 600
#define COOP_AUTOSAVE_INTERVAL_TICKS   (COOP_AUTOSAVE_INTERVAL_SECONDS * 30) // 18,000 ticks at 30 TPS

bool TwoStates_IsAutosaveTick(unsigned long long stepCount, unsigned long long intervalTicks = COOP_AUTOSAVE_INTERVAL_TICKS);
const char* TwoStates_GetAutosaveRelPath(bool isHost);
bool TwoStates_CheckAndTriggerAutosave(BYTE* world, unsigned long long stepCount, bool isHost);

// Testable domain helpers (used by runtime and unit test suite)
bool   TwoStates_IsSafeSaveScriptPath(const char* saveDir);
double TwoStates_ComputeStepWeightState1(int countState1, int countState2);
bool   TwoStates_WriteSaveMetaToDir(const char* fullSaveDir);
bool   TwoStates_ReadSaveMetaFromDir(const char* fullSaveDir, bool updateBudgetsAndMode);
float  TwoStates_CalcMaxAvailableBorrow(BYTE* world, int loanType, int state);
void   TwoStates_StepOneLoanDayForTest(BYTE* world, SovietLoan* loan);
void   TwoStates_ResetEconStatsForTest(BYTE* world);
void   TwoStates_LedgerAddForTest(BYTE* world, const SovietStatResEntry* row, BYTE* ledgerVec, float mult = 1.0f);
void   TwoStates_ConstructStepBatchForTest(BYTE* world, BYTE* building, const SovietStatResEntry* entries,
                                           const int* vecIdxs, int count);
void   TwoStates_ForeignPowerTradeForTest(BYTE* world, BYTE* building, uintptr_t elEnergyResPtr,
                                          float mwh, float costVal, bool isUsd, bool isExport);
void   TwoStates_StatRecordClearForTest(BYTE* world, BYTE* rec);
bool   TwoStates_GetStateEconResEntry(int state, int vecIdx, uintptr_t resourcePtr, float* outTons, float* outValue);
void   TwoStates_GetStateEconFloat4ForTest(int state, bool loansSlice, float outVals[4]);
int    TwoStates_GetStateEconHistoryCount(int state);
void   TwoStates_CalcStoredResourcesForTest(BYTE* world, int* outBuildingCount, int* outVehicleCount);
bool   TwoStates_GetSavedCameraForTest(int state, float outPos[3], float outLook[3]);
void   TwoStates_SetSavedCameraForTest(int state, const float pos[3], const float look[3]);
void   TwoStates_RestoreOrFrameCameraForTest(bool isHost);
void   TwoStates_ScheduleCameraRestoreForTest(bool isHost);
void*  TwoStates_BuildRegPreservingRelayStub(void* targetCppFn, bool keepXmm0Result, bool zeroRcxOnExit);

// University & per-state engine research vector (world + 0x1175C..0x11780) isolation and Lockstep sync
bool   TwoStates_ApplyUnivResearchSelection(BYTE* world, BYTE* building, int ownerState, int techIdx);
int    TwoStates_GetUnivResearchIdxForBuilding(const BYTE* world, const BYTE* building, int stateOwner = 0);
float  TwoStates_GetEngineResearchProgress(const BYTE* world, int stateOwner, int techIdx);
uint8_t TwoStates_GetEngineResearchUnlockByte(const BYTE* world, int stateOwner, unsigned byteIdx);
void   TwoStates_SetEngineResearchUnlockByteForTest(int stateOwner, unsigned byteIdx, uint8_t val);
bool   TwoStates_HashEngineResearch(unsigned long long* inOutHash);
void   TwoStates_UnivResearchPanelForTest(BYTE* world, BYTE* building, int clickTechIdx, float clickRatio);
void   TwoStates_BldUnivStepForTest(BYTE* world, BYTE* building);
void   TwoStates_ResearchDailyUpdateForTest(BYTE* world);
void   TwoStates_RecomputeEngineResearchForTest(BYTE* world);
bool   TwoStates_MatchesResearchRecomputePrologueForTest(const BYTE* bytes, size_t len);
bool   TwoStates_IsDemolitionOfficeOrSite(const BYTE* officeBld, const BYTE* targetBld);
bool   TwoStates_AssignConstructionOfficeForTest(BYTE* world, BYTE* officeBld, BYTE* targetBld, float dist,
                                                 unsigned char checkFilters, unsigned char triggerImmediateScan,
                                                 uintptr_t callerRvaOverride = 0);

// Per-state vehicle production license isolation (world + 0x12840, stride 0x9F08, byte +0x9C88)
void   TwoStates_NotifyVehicleLicenseChanged(BYTE* world);
bool   TwoStates_IsVehicleLicenseOwned(const BYTE* world, int stateOwner, int typeIdx);
bool   TwoStates_SetVehicleLicenseOwnedForTest(BYTE* world, int stateOwner, int typeIdx, bool owned);
void   TwoStates_VehicleSaleForTest(BYTE* world, BYTE* vehicle, float customSalePrice, float defaultDepreciatedPrice);
void   TwoStates_CitizenEvalNeedsForTest(BYTE* world, BYTE* citizen, int healthCauseIdx, float healthDelta,
                                         int happyCauseIdx, float happyDelta);
int32_t TwoStates_GetStateEconExtraCountForTest(int state, int idx);
void    TwoStates_SetStateEconExtraCountForTest(int state, int idx, int32_t val);
float   TwoStates_GetStateEconExtraFloatForTest(int state, int idx);
void    TwoStates_SetStateEconExtraFloatForTest(int state, int idx, float val);
float   TwoStates_GetStateEconTourismFloatForTest(int state, int idx);
void    TwoStates_CitizenCommitCrimeForTest(BYTE* world, BYTE* citizen, int32_t severity);
void    TwoStates_BldHotelStepForTest(BYTE* world, BYTE* building, int tourismIdx, float spendAmount, bool isUsd);
float   TwoStates_WaterHealthStepForTest(BYTE* world, BYTE* building, float waterNeeded,
                                         unsigned char flag4, BYTE* citizen,
                                         unsigned char flag6, float factor7, float spendRub);
void    TwoStates_CitizenStarveStepForTest(BYTE* world, BYTE* citizen);
bool    TwoStates_CitizenCanMoveToBldForTest(BYTE* world, BYTE* targetBld, BYTE* citizen);
void    TwoStates_CitizenMoveToBldForTest(BYTE* world, BYTE* citizen, BYTE* targetBld);
void    TwoStates_CitizenSevereIllnessTickForTest(BYTE* world, float delta, BYTE* citizen);
void    TwoStates_CitizenRemoveDeathForTest(BYTE* world, BYTE* citizen, float orphanHappyDelta, float parentGriefDelta);
BYTE*   TwoStates_CitizenStudioSelectForTest(BYTE* world, BYTE* citizen);
void    TwoStates_CitizenStudioEffectForTest(BYTE* world, BYTE* studio, BYTE* citizen, float happyDelta);
void    TwoStates_CalcCustomsTouristSpawnForTest(BYTE* world, BYTE* customsBld, float* outAvgRating, int32_t* outSpawnCount);
void    TwoStates_BldCustomsTouristStepForTest(BYTE* world, BYTE* customsBld);
int     TwoStates_ResolveCitizenOwnerForTest(const BYTE* citizen);
int     TwoStates_ResolveCrimeCaseOwnerForTest(const BYTE* caseObj);
bool    TwoStates_CheckBuildingCountLimitForTest(const BYTE* world, const BYTE* limitTableVec,
                                                 const BYTE* btype, int stateOverride = 0);
bool    TwoStates_GetBuildingCountLimitEntryForTest(const BYTE* world, const BYTE* limitTableVec,
                                                    const BYTE* btype, int stateOverride,
                                                    int32_t* outCur, int32_t* outMax);
const BYTE* TwoStates_ResolveTooltipCountLimitForTest(const BYTE* world, const BYTE* btype,
                                                      int stateOverride,
                                                      int32_t* outCur, int32_t* outMax);

// Feature 35 & 36 helpers
void    TwoStates_PruneDeadEntities(bool checkWorldLoaded = true);
bool    TwoStates_GetStateTrackerSliceForTest(int state, bool isOld, StateTrackerSlice* out);
void    TwoStates_SetStateTrackerSliceForTest(int state, bool isOld, const StateTrackerSlice& in);

// Crash B (Filling worker UAF on vehicle sale) helpers
bool    TwoStates_PtrInStdVector(const void* vecHeader, const void* targetPtr);
size_t  TwoStates_ErasePtrFromStdVector(void* vecHeader, const void* targetPtr);

// VehicleRefuel ABI return-value test seam
typedef float (__fastcall* TwoStatesVehicleRefuelTestFn)(BYTE* vehicle, float a2, unsigned char a3, uintptr_t a4, uintptr_t a5, uintptr_t a6);
float   TwoStates_InvokeVehicleRefuelHookForTest(BYTE* vehicle, TwoStatesVehicleRefuelTestFn origFn,
                                                 float a2, unsigned char a3);

// Phase 1 cache, sub-step, demographics, and econ observability test seams
uint64_t TwoStates_GetOwnerMapGenForTest();
uint64_t TwoStates_GetBldPtrCacheRebuildCountForTest();
bool     TwoStates_IsInSimStepForTest();
int      TwoStates_LookupBuildingOwnerCachedForTest(const BYTE* bld);
int      TwoStates_ResolveCitizenOwnerCachedForTest(const BYTE* cit);
uint64_t TwoStates_GetUiCitizenCacheBuildCountForTest();
uint64_t TwoStates_GetHistBackfillScanCountForTest();
void     TwoStates_ComputeDemographicsParityForTest(const BYTE* world, int* outPopS1, int* outPopS2,
                                                    float* outSatS1, float* outSatS2,
                                                    bool* outExactMatchBoth);
void     TwoStates_FlushUnattributedScalarsForTest(const BYTE* world);
void     TwoStates_NestedVehicleOverrideForTest(BYTE* world, BYTE* outerBld, BYTE* vehMid,
                                                BYTE* vehInner, BYTE* vehSameOwner);
uint64_t TwoStates_GetResearchMountGenForTest();
int      TwoStates_GetResearchMountStateForTest();
uint64_t TwoStates_GetResearchMountApplyCountForTest();
int      TwoStates_GetVehLicenseMountStateForTest();
uint64_t TwoStates_GetVehLicenseMountApplyCountForTest();
void     TwoStates_MasterSaveForTest(BYTE* world);

typedef void (__fastcall* TwoStatesCitComputeLifespanTestFn)(BYTE* world, BYTE* cit);
void     TwoStates_SetCitComputeLifespanTestHook(TwoStatesCitComputeLifespanTestFn origFn);
void     TwoStates_InvokeCitComputeLifespanHookForTest(BYTE* world, BYTE* cit);
size_t   TwoStates_GetUiSavedLifespanCountForTest();
size_t   TwoStates_GetUiDirtyLifespanCountForTest();
uint64_t TwoStates_GetHistSwapGenForTest();

// Phase 4: True Space Race (dlc5) per-state milestones, orbit ownership & UI isolation
int      TwoStates_GetOrbitOwner(int orbitIdx);
void     TwoStates_OnOrbitsCreated(size_t countBefore, size_t countAfter, int ownerState);
void     TwoStates_OnOrbitRemoved(int orbitIdx);
int      TwoStates_GetSpaceActiveOwner();
bool     TwoStates_GetUnfilteredWorldVecRange(size_t vecOffset, uintptr_t* outBegin, uintptr_t* outEnd);
bool     TwoStates_HashSpaceMilestones(unsigned long long* ioHash);
void     TwoStates_HashOrbitOwners(unsigned long long* ioHash);
void     TwoStates_LogSpaceDesyncDetails();

void     TwoStates_ResetSpaceForTest();
void     TwoStates_SetOrbitOwnersForTest(const int* owners, size_t count);
size_t   TwoStates_GetOrbitOwnerCountForTest();
void     TwoStates_SetSpaceMilestoneForTest(int state, const char* scriptName, int built, int orbit, int reentry);
bool     TwoStates_GetSpaceMilestoneForTest(int state, const char* scriptName, int* outBuilt, int* outOrbit, int* outReentry);
int      TwoStates_GetSpaceMilestoneMountStateForTest();
void     TwoStates_InvokeProdLineStepForTest(BYTE* world, BYTE* bld, void (*origFn)(BYTE*, BYTE*));
BYTE*    TwoStates_InvokeCreateVehicleForTest(BYTE* world, BYTE* vt, BYTE* bld, unsigned char factoryBuilt,
                                              BYTE* (*origFn)(BYTE*, BYTE*, BYTE*, uintptr_t, uintptr_t, uintptr_t,
                                                              uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t));
void     TwoStates_InvokeSpaceOrbitStepForTest(BYTE* veh, void (*origFn)(BYTE*));
void     TwoStates_InvokeSpaceReentryStepForTest(BYTE* veh, void (*origFn)(BYTE*));
void     TwoStates_InvokeRemoveOrbitForTest(BYTE* world, int orbitIdx, void (*origFn)(BYTE*, int));
void     TwoStates_InvokeSpawnSpaceCargoForTest(BYTE* world, void (*origFn)(BYTE*));
void     TwoStates_InvokeMissionControlWinForTest(BYTE* world, BYTE* window, void (*origFn)(BYTE*, BYTE*));
void     TwoStates_InvokeTopBarHudDrawForTest(BYTE* world, void (*origFn)(BYTE*));
void     TwoStates_BindLoadedVehiclesForTest(const BYTE* world);
void     TwoStates_FilterAutoReplacePfResultNodesForTest(BYTE* pf, int owner);
void     TwoStates_SetReplaceSpawnOwnerForTest(int owner);
void     TwoStates_ResetAutoReplaceSlicesForTest();
unsigned char TwoStates_InvokeAutoReplaceStepForTest(BYTE* mgr, BYTE* oldVeh,
                                                     unsigned char (*origFn)(BYTE*, BYTE*));

