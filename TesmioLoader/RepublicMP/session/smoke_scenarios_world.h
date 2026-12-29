// SPDX-License-Identifier: GPL-3.0-only
// World-level live E2E gameplay scenarios (placements, borders, construction, roads, terrain).
#pragma once

#include "../world_sync/networks/road_sync.h"

enum SmokeWorldStepPhase {
    SW_PENDING = 0,
    SW_SUBMITTED = 1,
    SW_DONE = 2,
};

struct SmokeMultiNetStep {
    int stage; // 0=pending_build, 1=wait_build, 2=wait_demolish, 3=done
    int category;
    int beforeCount;
    int builtCount;
    int typeId;
    int variant;
    float midPos[3];
    unsigned long long waitTick;
};

struct SmokeRoadJoinSignStep {
    int stage; // 0=main_road, 1=path_split, 2=demolish_path, 3=join_hub, 4=verify_join_place_sign,
               // 5=toggle_sign, 6=erase_sign, 7=verify_erase_cleanup, 8=done
    int beforeRoads;
    int beforePaths;
    float seg1Start[3];
    float joinMid[3];
    float seg2End[3];
    float branchEnd[3];
    float actualMid[3];
    float alongDir[3];
    float perpDir[3];
    float signNodePos[3];
    unsigned long long waitTick;
    unsigned long long submitMs;
    bool joinVerified;
};

struct SmokeTerrainSeqState {
    int stage; // 0=pending_raise, 1=wait_raise, 2=wait_smooth, 3=wait_level, 4=wait_lower, 5=done
    float pos[3];
    float origCenterH;
    float dRaise;
    float dSmooth;
    float dLevel;
    float dLower;
    unsigned long long stageTick;
    unsigned long long submitMs;
    unsigned int lastHashQ;
    float prevHeights[25];
    int prevValidCount;
};

struct SmokeTreeSeqState {
    int stage; // 0=pending, 1=wait_preclear, 2=wait_plant, 3=hold_for_parity, 4=wait_clear, 5=done
    float pos[3];
    int beforeCount;
    int afterPlant;
    int afterClear;
    int totalBefore;
    int totalAfterPlant;
    int totalAfterClear;
    int sapBefore;
    int sapAfterPlant;
    int sapAfterClear;
    unsigned long long stageTick;
    unsigned long long submitMs;
};

struct SmokeCompletedBldSnap {
    int cat;
    float x;
    float z;
};

struct SmokeWorldScenarios {
    int generation;
    bool camerasDiverged;

    // Placed depot/building handles for downstream vehicle buy + final demolish cleanup
    int placeHostPhase;
    int placeHostTryIdx;
    int placeHostBldBefore;
    float placeHostCand[4][3];
    int placeHostCandCount;
    bool hasHostDepot;
    float hostDepotPos[3];
    int hostDepotCat;
    char hostDepotType[64];

    int hostResPhase;
    int hostResTryIdx;
    int hostResBldBefore;
    float hostResCand[4][3];
    int hostResCandCount;
    bool hasHostRes;
    float hostResPos[3];
    int hostResCat;
    char hostResType[64];

    int placeClientPhase;
    int placeClientTryIdx;
    int placeClientBldBefore;
    float placeClientCand[4][3];
    int placeClientCandCount;
    bool hasClientDepot;
    float clientDepotPos[3];
    int clientDepotCat;
    char clientDepotType[64];
    unsigned long long placeClientSubmitMs;

    int foreignRefusePhase;
    int foreignRefuseBefore;

    int borderPlacePhase;
    int borderPlaceTryIdx;
    int borderPlaceBefore;
    float borderCand[4][3];
    int borderCandCount;
    bool hasBorderBld;
    float borderBldPos[3];
    int borderBldCat;

    int constrStage; // 0=place, 1=wait_con, 2=stop, 3=verify_stop_then_pay, 4=verify_paid, 5=done
    int constrBeforeCon;
    int constrBeforeBld;
    bool hasConstrBld;
    float constrCand[3];
    float constrBldPos[3];
    int constrBldCat;

    int roadBuildPhase;
    int roadBeforeCount;
    float roadStart[3];
    float roadEnd[3];
    int roadTypeId;
    int roadVariant;
    bool hasBuiltRoad;
    float roadMidPos[3];

    int pathJoinPhase;
    int pathBeforeCount;
    float pathEnd[3];
    bool hasBuiltPath;

    int roadUpgradePhase;
    unsigned long long roadNetHashBefore;

    int roadDemolishPhase;
    int roadBurstStage;
    int roadDemoBeforeRoads;
    int roadDemoBeforePaths;

    int terrainBrushPhase;
    float terrainBrushPos[3];
    unsigned long long terrainBrushStartTick;
    bool terrainSitesCached;
    float terrHostPos[3];
    float terrClientPos[3];
    float terrPausedPos[3];
    bool terrainParityUnpausedLogged;
    bool terrainParityPausedLogged;
    SmokeTerrainSeqState hostTerrSeq;
    SmokeTerrainSeqState clientTerrSeq;
    int pausedTerrPhase; // 0=pending, 1=submitted, 2=done
    unsigned long long pausedTerrTick;
    unsigned long long pausedTerrSubmitMs;
    float pausedTerrBeforeHeights[25];
    int pausedTerrBeforeValid;
    float pausedTerrBeforeCenter;
    unsigned int pausedTerrBeforeHash;

    int netDemolPlacePhase; // 0=pending, 1=wait_roads, 2=wait_demol, 3=wait_place, 4=wait_cleanup, 5=done
    unsigned long long netDemolPlaceTick;
    int netDemolRoadsBefore;
    int netDemolRoadsBuilt;
    int netDemolRoadsAfterDemol;
    int netDemolSecRoadBefore;
    int netDemolBldBefore;
    bool netDemolSeg2Built;
    bool netDemolSeg2Demolished;
    bool netDemolHadPreBld;
    float netDemolSegA[3];
    float netDemolSegM[3];
    float netDemolSegB[3];
    float netDemolBldCand[3];
    float netDemolBldPos[3];
    int netDemolBldCat;
    bool netDemolHasPlacedBld;
    char netDemolBldType[64];
    int demolishAllPhase;
    int demolishBeforeBld;
    unsigned long long demolishStartTick;
    bool postResyncPaidSubmitted;
    SmokeMultiNetStep powerStep;
    SmokeMultiNetStep pipeStep;
    SmokeMultiNetStep railStep;
    SmokeMultiNetStep secondRoadStep;
    int oneWayPhase; // 0=pending, 1=wait_build, 2=wait_oneway, 3=wait_twoway, 4=wait_cleanup, 5=done
    int oneWayRoadsBefore;
    int oneWayRoadsBuilt;
    int oneWaySegType;
    int oneWaySegVar;
    bool oneWayRuleModified;
    int oneWayOrigRule;
    float oneWayMidPos[3];
    unsigned long long oneWayStageTick;
    SmokeRoadJoinSignStep hostJoinSign;
    SmokeRoadJoinSignStep clientJoinSign;
    SmokeRoadJoinSignStep constrJoinBmod;
    bool hasConstrJoinRoad;
    bool constrModeSaved;
    int constrSavedMode[4];
    unsigned char constrSavedAuto;
    unsigned long long constrHostJoinReadyTick;
    int constrClientStage;
    float constrCliTargetPos[3];
    int constrCliBaseSegs;
    bool constrCliSawSplit;
    int constrCliPreMergeSegs;
    unsigned long long constrCliMergeTick;
    unsigned long long constrCliWaitEndTick;

    // v1.8.18 Gen-0 scenarios
    bool utilHashDone;

    int pedDragClientPhase;
    float pedDragCenter[3];
    float pedDragLastTriedPos[3];
    int pedDragPedBefore;
    int pedDragBldBefore;
    int pedDragResTryIdx;
    char pedDragResType[64];
    unsigned long long pedDragWaitTick;
    unsigned long long pedDragSubmitMs;

    int pedDragHostPhase;
    SmokePedDragSnapshot pedDragSnap;

    int measToolPhase;
    bool measToolArmed;
    unsigned long long measSavedToolPtr;
    unsigned long long measCallsBefore;

    // v1.8.22 expanded E2E scenarios
    int hfVehPhase; // 0=pending, 1=wait_seed, 2=wait_set, 3=wait_clear, 4=wait_delete, 5=done
    unsigned long long hfVehPtr;
    int hfVehId;
    int hfVehCat;
    unsigned hfStopIdx;
    unsigned hfSeededStops;
    bool hfAddedTempStop;
    unsigned long long hfWaitTick;
    unsigned long long hfDrawnBefore;
    unsigned long long hfClearParkBefore;

    int bldScrubPhase; // 0=pending, 1=wait_place, 2=wait_cits, 3=wait_demolish, 4=done
    int bldScrubBefore;
    int bldScrubResCitBefore;
    float bldScrubResCand[3];
    float bldScrubUnfinCand[3];
    float bldScrubResPos[3];
    int bldScrubResCat;
    float bldScrubUnfinPos[3];
    int bldScrubUnfinCat;
    float bldScrubUnfinProg;
    bool bldScrubRuleMod;
    int bldScrubOrigRule;
    unsigned long long bldScrubWaitTick;

    int dlcPwrPhase; // 0=pending, 1=wait_blocked, 2=wait_base_build, 3=wait_base_demol, 4=done
    bool dlcPwrArmed;
    unsigned int dlcOrigHostMask;
    unsigned int dlcOrigCliMask;
    int dlcPwrBefore;
    int dlcPwrBuilt;
    bool dlcPwrHadPreSeg;
    float dlcPwrMid[3];
    unsigned long long dlcPwrWaitTick;

    int cat6Phase; // 0=pending, 1=wait_place, 2=hold_ticks, 3=done
    bool cat6Armed;
    unsigned long long cat6StartTick;
    unsigned long long cat6WaitTick;
    int cat6Count;
    bool cat6TempPlaced;
    float cat6TempCand[3];
    float cat6TempPos[3];
    int cat6TempCat;

    // v1.8.23 minimized live E2E scenarios
    int netVehRailPhase; // 0=pending, 1=wait_build, 2=wait_upg, 3=wait_hover_demol, 4=wait_cleanup, 5=done
    int netVehRailBefore;
    int netVehRailBuilt;
    int netVehRailOrigType;
    int netVehRailTargetType;
    int netVehRailOrigVar;
    int netVehRailMovVeh;
    float netVehRailMid[3];
    unsigned long long netVehRailWaitTick;
    long netVehRailDtorBefore;
    long netVehRailUnregBefore;

    int softBldPhase; // 0=pending, 1=wait_converge, 2=done
    int softBldId;
    int softBldIdx;
    float softBldOrigProd;
    float softBldPerturbedProd;
    float softBldOrigUtil;
    float softBldOrigTimer;
    unsigned long long softBldUpdatedBefore;
    unsigned long long softBldWaitTick;

    int softBldIdPhase; // 0=pending, 1=wait_pair, 2=monitoring_shift, 3=done
    int softBldIdHostPhase; // 0=pending, 1=wait_placed, 2=wait_early_demol, 3=wait_sweep, 4=done
    int softBldIdSnapCount;
    int softBldIdInitialVecCount;
    int softBldIdEarlyCat;
    int softBldIdUnfinCat;
    int softBldIdSurviveCat;
    int softBldIdSurviveIdxBefore;
    int softBldIdSurviveIdxAfter;
    bool softBldIdHasUnfin;
    bool softBldIdDropped;
    bool softBldIdSawCoexist;
    bool softBldIdSawIndexShift;
    float softBldIdMinProg;
    float softBldIdEarlyCand[3];
    float softBldIdUnfinCand[3];
    float softBldIdSurviveCand[3];
    float softBldIdEarlyPos[3];
    float softBldIdUnfinPos[3];
    float softBldIdSurvivePos[3];
    unsigned long long softBldIdSubmitTick;
    unsigned long long softBldIdHostWaitTick;
    unsigned long long softBldIdBatchesBefore;
    unsigned long long softBldIdBatchesAtShift;
    SmokeCompletedBldSnap softBldIdSnaps[64];

    bool postLoadDone;

    // v1.8.28 tree planting/clearing & achievement eligibility scenarios
    float treeHostPos[3];
    float treeClientPos[3];
    bool treeParityPlantedLogged;
    bool treeParityClearedLogged;
    SmokeTreeSeqState hostTreeSeq;
    SmokeTreeSeqState clientTreeSeq;
    bool achProbeDone;

    int flDefPhase;
    int flDefTryIdx;
    int flDefBldBefore;
    float flDefCand[4][3];
    int flDefCandCount;
    bool hasFlDef;
    float flDefPos[3];
    int flDefCat;
    char flDefType[64];

    int flFacPhase;
    int flFacTryIdx;
    int flFacBldBefore;
    float flFacCand[4][3];
    int flFacCandCount;
    bool hasFlFac;
    float flFacPos[3];
    int flFacCat;
    char flFacType[64];
    unsigned long long flFacSubmitMs;
};

void SmokeWorld_SetExeBase(const unsigned char* exeBase);
void SmokeWorld_Reset(SmokeWorldScenarios* s);
void SmokeWorld_ApplyDivergentCamerasOnce(SmokeWorldScenarios* s, bool isHost,
                                          unsigned long long tick = 0ULL);
void SmokeWorld_TickBlock1(SmokeWorldScenarios* s, bool isHost, bool twoStates, bool fullProfile,
                           unsigned long long tick);
void SmokeWorld_TickBlock2Roads(SmokeWorldScenarios* s, bool isHost, bool twoStates,
                                unsigned long long block2Offset, unsigned long long tick);
void SmokeWorld_TickRoadJoinAndSigns(SmokeWorldScenarios* s, bool isHost, bool twoStates,
                                     unsigned long long hostStartTick,
                                     unsigned long long clientStartTick,
                                     unsigned long long tick);
void SmokeWorld_TickRoadJoinConstrBmod(SmokeWorldScenarios* s, bool isHost,
                                       unsigned long long startTick,
                                       unsigned long long tick);
void SmokeWorld_TickMultiNetworks(SmokeWorldScenarios* s, bool isHost,
                                  unsigned long long powerTick, unsigned long long pipeTick,
                                  unsigned long long railTick, unsigned long long tick,
                                  unsigned long long secondRoadTick = 0ULL);
void SmokeWorld_TickOneWayTwoWay(SmokeWorldScenarios* s, bool isHost,
                                 unsigned long long startTick, unsigned long long tick);
void SmokeWorld_CacheTerrainSitesOnce(SmokeWorldScenarios* s, bool twoStates);
void SmokeWorld_TickTerrainBrush(SmokeWorldScenarios* s, bool isHost,
                                 unsigned long long startTick, unsigned long long tick);
void SmokeWorld_EmitTerrainParityCheck(SmokeWorldScenarios* s, bool isHost, const char* tag,
                                       unsigned long long tick);
void SmokeWorld_TickPausedTerrainBrush(SmokeWorldScenarios* s, bool isHost, unsigned long long tick);
bool SmokeWorld_IsPausedTerrainBrushDone(const SmokeWorldScenarios* s);
void SmokeWorld_TickNetDemolPlaceSecondRoad(SmokeWorldScenarios* s, bool isHost,
                                            unsigned long long startTick, unsigned long long tick);
void SmokeWorld_TickDemolishCleanup(SmokeWorldScenarios* s, bool isHost,
                                    unsigned long long startTick, unsigned long long tick);
void SmokeWorld_SubmitPostResyncPaidSite(SmokeWorldScenarios* s, bool isHost,
                                         unsigned long long submitTick, unsigned long long tick);
void SmokeWorld_ResetPostResyncPaidSite(SmokeWorldScenarios* s);
void SmokeWorld_TickUtilityHashInvariance(SmokeWorldScenarios* s, bool isHost,
                                          unsigned long long checkTick, unsigned long long tick);
void SmokeWorld_TickPedConcurrentDrag(SmokeWorldScenarios* s, bool isHost, bool twoStates,
                                      unsigned long long cliPathTick, unsigned long long hostSetupTick,
                                      unsigned long long cliPlaceTick, unsigned long long hostVerifyTick,
                                      unsigned long long tick);
void SmokeWorld_TickMeasurementToolIsolation(SmokeWorldScenarios* s, bool isHost,
                                             unsigned long long armTick, unsigned long long restoreTick,
                                             unsigned long long tick);
void SmokeWorld_PrepareMeasurementBeforeLate(void);
void SmokeWorld_TickHeldFrameVehCargoStop(SmokeWorldScenarios* s, bool isHost, int excludeVehIdx,
                                          unsigned long long startTick, unsigned long long tick);
void SmokeWorld_TickActiveBldDemolishScrub(SmokeWorldScenarios* s, bool isHost,
                                          unsigned long long startTick, unsigned long long tick);
void SmokeWorld_TickDlcPowerHighAndBlock(SmokeWorldScenarios* s, bool isHost,
                                         unsigned long long startTick, unsigned long long tick);
void SmokeWorld_TickCat6LshiftProbe(SmokeWorldScenarios* s, bool isHost,
                                    unsigned long long startTick, unsigned long long tick);
bool SmokeWorld_IsCat6LshiftArmed(void);
void SmokeWorld_TickNetVehDemolAndRailUpg(SmokeWorldScenarios* s, bool isHost,
                                          unsigned long long startTick, unsigned long long tick);
void SmokeWorld_TickSoftSyncBldProdConverge(SmokeWorldScenarios* s, bool isHost,
                                            unsigned long long startTick, unsigned long long tick);
void SmokeWorld_TickSoftSyncBldIdentity(SmokeWorldScenarios* s, bool isHost,
                                        unsigned long long startTick, unsigned long long tick);
void SmokeWorld_TickPostLoadTransitionParity(SmokeWorldScenarios* s, bool isHost,
                                             unsigned long long startTick, unsigned long long tick);
void SmokeWorld_TickTreePlantAndClear(SmokeWorldScenarios* s, bool isHost,
                                      unsigned long long plantStartTick,
                                      unsigned long long clearStartTick,
                                      unsigned long long tick);
void SmokeWorld_EmitTreeParityCheck(SmokeWorldScenarios* s, bool isHost, const char* tag,
                                    unsigned long long tick);
void SmokeWorld_TickAchievementsEligibilityProbe(SmokeWorldScenarios* s, bool isHost,
                                                 unsigned long long startTick,
                                                 unsigned long long tick);
void SmokeWorld_TickFrontlinePlacements(SmokeWorldScenarios* s, bool isHost, bool twoStates,
                                        unsigned long long tick);

void SmokeWorld_TickCoSourceReorderScrub(int gen, bool isHost,
                                        unsigned long long startTick, unsigned long long tick);
void SmokeWorld_TickLineAcceptAndVehCopy(int gen, bool isHost, bool hasHostDepot,
                                         const float hostDepotPos[3],
                                         unsigned long long startTick, unsigned long long tick);
void SmokeWorld_TickRailSignalPlaceRemove(int gen, bool isHost,
                                          unsigned long long startTick, unsigned long long tick);
void SmokeWorld_TickOpenWindowDemolishSafety(int gen, bool isHost,
                                             unsigned long long startTick, unsigned long long tick);
void SmokeWorld_TickFactoryDirAndGroupPlan(int gen, bool isHost,
                                           unsigned long long startTick, unsigned long long tick);
void SmokeWorld_TickAutoConnPortToPort(SmokeWorldScenarios* s, bool isHost,
                                       unsigned long long startTick, unsigned long long tick);
void SmokeWorld_TickCtrlSuppressAutoConn(SmokeWorldScenarios* s, bool isHost, bool twoStates,
                                         unsigned long long startTick, unsigned long long tick);
void SmokeWorld_TickTwoStatesVehOwnerShift(SmokeWorldScenarios* s, bool isHost, bool twoStates,
                                           unsigned long long startTick, unsigned long long tick);
void SmokeWorld_TickFarmFieldsEndToEnd(SmokeWorldScenarios* s, bool isHost, bool twoStates,
                                       unsigned long long startTick, unsigned long long tick);
void SmokeWorld_TickDoDebounceAndInTransitRoadHeal(SmokeWorldScenarios* s, bool isHost, bool twoStates,
                                                   unsigned long long startTick, unsigned long long tick);

bool SmokeWorld_SubmitChaosBuild(int stateOwner, bool conflictBorder, unsigned long long* rng);
bool SmokeWorld_SubmitChaosNetSegment(int category, int stateOwner, unsigned long long* rng);
bool SmokeWorld_SubmitChaosNetDemolish(int category, bool hoverOnly, unsigned long long* rng);
bool SmokeWorld_SubmitChaosHoverRailSignal(int stateOwner, unsigned long long* rng);
bool SmokeWorld_SubmitChaosSourceOrOfficeOp(int stateOwner, unsigned long long* rng);

void SmokeWorld_SubmitSetting(const float pos[3], int category, int fieldIdx, unsigned long long value);
