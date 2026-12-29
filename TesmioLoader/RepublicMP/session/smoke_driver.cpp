// SPDX-License-Identifier: GPL-3.0-only
// See smoke_driver.h.
#include "smoke_driver.h"
#include "smoke_chaos_fuzz.h"
#include "smoke_chaos_poison.h"
#include "smoke_scenarios_capture.h"
#include "smoke_scenarios_world.h"
#include "smoke_world_probe.h"
#include "save_sync.h"
#include "two_states.h"
#include "../core/diag_log.h"
#include "../core/engine_rva.h"
#include "../core/safe_mem.h"
#include "../determinism/determinism.h"
#include "../determinism/sim_patches.h"
#include "../lockstep/commands.h"
#include "../lockstep/game_calls.h"
#include "../lockstep/lockstep_net.h"
#include "../lockstep/purchase.h"
#include "../lockstep/rename.h"
#include "../world_sync/vehicles/vehicle_soft_sync.h"
#include "../../plugins/test_probes/test_probes_abi.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

enum SmokeStepPhase {
    SMOKE_PENDING = 0,
    SMOKE_SUBMITTED = 1,
    SMOKE_STAGE2 = 2,
    SMOKE_DONE = 3,
};

struct SmokeBasicStep {
    int phase;
    int beforeA;
    int beforeB;
    double beforeRubA;
    double beforeRubB;
    double beforeUsdB;
    double expectedPrice;
    int expectedId;
    float pos[3];
    int category;
    unsigned long long savedWord;
    ULONGLONG submitMs;
    unsigned long long stage2SubmitTick;
    wchar_t prevName[64];
};

struct SmokeSpeedStep {
    int stage; // 0=pending, 1=pausing, 2=speed1, 3=speed3, 4=resume_speed2, 5=done
    bool observedPaused;
    ULONGLONG stageStartMs;
    unsigned long long resumeBaseTick;
};

struct SmokeClientSpeedModesState {
    int stage;
    int savedMode;
    bool capturedInitialMode;
    bool active;
    bool done;
    bool sawSpeed1;
    bool observedPaused;
    bool sawSpeed2;
    bool sawBoost;
    bool clientSentUnpause;
    bool clientReleasedBoost;
    ULONGLONG stageStartMs;
    ULONGLONG holdStartMs;
    unsigned long long holdBaseTick;
    unsigned long long resumeBaseTick;
    unsigned long long restoreBaseTick;
};

enum SmokeClientSpeedOpKind {
    SMOKE_CSM_OP_NONE = 0,
    SMOKE_CSM_OP_CLI_STAGE0_BLOCKED = 1,
    SMOKE_CSM_OP_CLI_STAGE1_PAUSE = 2,
    SMOKE_CSM_OP_CLI_STAGE1_UNPAUSE = 3,
    SMOKE_CSM_OP_CLI_STAGE2_SPEED2 = 4,
    SMOKE_CSM_OP_CLI_STAGE3_BOOST = 5,
    SMOKE_CSM_OP_CLI_STAGE3_RELEASE = 6,
};

struct SmokeClientSpeedOps {
    int setHostMode;
    int reqHostSpeed;
    bool testHostDowngradeClear;
    SmokeClientSpeedOpKind cliOp;
};

struct SmokeSoftSyncStep {
    int phase; // 0=pending, 1=submitted, 2=done
    bool isRoadVeh;
    unsigned long long vehPtr;
    unsigned vehId;
    unsigned long long submitTick;
    VehicleSoftSyncDiagStats before;
};

struct SmokeDisasterGuardState {
    bool armed;
    bool submittedLogged;
    bool done;
    bool failed;
    float origD300;
    unsigned long long skipsBefore;
    int passedFrames;
};

struct SmokeDllProbeState {
    bool gen0CmdSubmitted;
    bool gen0PreVerified;
    bool gen1LoadChecked;
    bool gen1FinalVerified;
    bool failed;
    bool preResyncStateCaptured;
    unsigned long long preResyncAccum;
    unsigned long long preResyncHash;
    unsigned long long bbHookCallsBaseline;
    bool bbBaselineCaptured;
    bool gen1LoadedMatchesPre;
};

struct SmokeFrontlineProbeState {
    bool catalogVerified;
    bool preResyncLogged;
    bool postResyncVerified;
    int buyPhase;
    int beforeFlVeh;
    int beforeAllVeh;
    unsigned long long buySubmitTick;
};

struct SmokeParityMark {
    bool baseline;
    bool afterBlock1;
    bool afterBlock2;
    bool afterBlock3;
    bool afterBlock4;
    bool afterBurst;
    bool postAutoConn;
    bool afterAutoConn;
    bool preResync;
    bool postResync;
};

struct SmokeSchedule {
    bool isFull;
    bool isOneState;
    bool isChaos;
    bool isLifecycle;
    bool wantRoads;
    bool wantResync;
    unsigned long long baseline;
    unsigned long long afterBlock1;
    unsigned long long block2Offset;
    unsigned long long afterBlock2;
    unsigned long long capBldSw;
    unsigned long long capVehSw;
    unsigned long long capSetting;
    unsigned long long capRules;
    unsigned long long cargoLinkHost;
    unsigned long long cargoStopClient;
    unsigned long long netPower;
    unsigned long long netPipe;
    unsigned long long netRail;
    unsigned long long netSecondRoad;
    unsigned long long roadOneWay;
    unsigned long long roadJoinSignHost;
    unsigned long long roadJoinSignClient;
    unsigned long long roadJoinConstrHost;
    unsigned long long buyHost;
    unsigned long long buyClient;
    unsigned long long vehActions;
    unsigned long long autoReplace;
    unsigned long long borderStop;
    unsigned long long lineOp;
    unsigned long long vehSell;
    unsigned long long afterBlock3;
    unsigned long long bldSetting;
    unsigned long long inviteHost;
    unsigned long long inviteClient;
    unsigned long long stateTransfer;
    unsigned long long bankLoanHost;
    unsigned long long bankLoanClient;
    unsigned long long researchBoth;
    unsigned long long cityRename;
    unsigned long long terrainBrush;
    unsigned long long terrainParityCheck;
    unsigned long long netDemolPlaceSecondRoad;
    unsigned long long afterBlock4;
    unsigned long long collisionBurst;
    unsigned long long afterBurst;
    unsigned long long speedPause;
    unsigned long long demolishClean;
    unsigned long long clientSpeedModes;
    unsigned long long preResync;
    unsigned long long liveResync;
    unsigned long long utilHashCheck;
    unsigned long long pedDragCliPath;
    unsigned long long pedDragHostSetup;
    unsigned long long pedDragCliPlace;
    unsigned long long pedDragHostVerify;
    unsigned long long softSyncCatchup;
    unsigned long long softSyncCatchupRetry;
    unsigned long long softSyncVerifyOffset;
    unsigned long long measToolArm;
    unsigned long long measToolRestore;
    unsigned long long f1Arm;
    unsigned long long f1Restore;
    unsigned long long coResComplete;
    unsigned long long coResB00;
    unsigned long long demolRulePrep;
    unsigned long long heldFrameVeh;
    unsigned long long cat6Lshift;
    unsigned long long dlcPowerHigh;
    unsigned long long activeBldScrub;
    unsigned long long netVehRailUpg;
    unsigned long long softSyncBldProd;
    unsigned long long postLoadCheck;
    unsigned long long coSourceReorder;
    unsigned long long lineAcceptVehCopy;
    unsigned long long railSignal;
    unsigned long long openWinDemolSafety;
    unsigned long long factoryDirGroup;
    unsigned long long treePlantStart;
    unsigned long long treePlantedParity;
    unsigned long long treeClearStart;
    unsigned long long treeClearedParity;
    unsigned long long achProbe;
    unsigned long long autoConnPort;
    unsigned long long postAutoConn;
    unsigned long long ctrlSuppressAutoConn;
    unsigned long long vehOwnerShift;
    unsigned long long afterAutoConn;
    unsigned long long farmFields;
    unsigned long long doRoadHeal;
};

struct SmokeDriverState {
    bool hasEnteredGame;
    bool wasInGame;
    int generation;
    bool discoveryLogged;
    bool resyncTriggered;
    bool resyncVerified;
    bool resyncPendingVerify;
    int resyncSubmittedFromGen;
    bool preResyncTimerDiverged;
    bool resyncTimerChecked;
    bool lifecycleSitePlaced;
    bool lifecyclePrePoisoned;
    bool lifecycleReconnTickEmitted;
    bool lifecyclePostChecked;
    int lastBoughtHostVeh;
    int lastBoughtClientVeh;
    int chaosResyncsCompleted;
    bool chaosInReconnectEpoch;
    SmokeParityMark parity;
    SmokeWorldScenarios world;
    SmokeCaptureState capture;
    SmokeChaosState chaos;
    SmokeBasicStep hostVeh;
    SmokeBasicStep clientVeh;
    SmokeBasicStep vehActions;
    SmokeBasicStep autoReplace;
    SmokeBasicStep borderStop;
    SmokeBasicStep lineOp;
    SmokeBasicStep vehSell;
    SmokeBasicStep bldSetting;
    SmokeBasicStep hostCit;
    SmokeBasicStep clientCit;
    SmokeBasicStep hostTransfer;
    SmokeBasicStep hostLoan;
    SmokeBasicStep clientLoan;
    SmokeBasicStep hostResearch;
    SmokeBasicStep clientResearch;
    SmokeBasicStep hostRename;
    SmokeBasicStep hostRenameRestore;
    SmokeBasicStep hostBurst;
    SmokeBasicStep clientBurst;
    SmokeSpeedStep hostSpeed;
    SmokeClientSpeedModesState clientSpeedModes;
    SmokeSoftSyncStep softSyncStep;
    SmokeDisasterGuardState disasterGuard;
    SmokeDllProbeState dllProbe;
    SmokeFrontlineProbeState frontline;
    bool clientToolcoArmed;
    bool clientToolcoVerified;
    BYTE clientAutoSearchOrig;
    size_t clientToolcoBytesLen;
    size_t clientToolcoOfficesBefore;
    unsigned char clientToolcoBytes[512];
    bool actionRulesChecked;
    bool actionRulesModified;
    bool actionRulesRestored;
    int origDemolRule;
    unsigned char origRealisticByte;
};

static INIT_ONCE s_envOnce = INIT_ONCE_STATIC_INIT;
static INIT_ONCE s_smokeCsOnce = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION s_smokeCs;
static bool s_smokeEnabled = false;
static bool s_smokeResyncEnabled = false;
static bool s_smokeDllProbeEnabled = false;
static bool s_smokeFrontlineEnabled = false;
static int s_smokeResyncCount = 1;
static bool s_reconnectPhaseClient = false;
static char s_profile[32] = "quick";
static const BYTE* s_exeBase = nullptr;
static SmokeDriverState s_state = {};

static BOOL CALLBACK InitSmokeEnvCallback(PINIT_ONCE, PVOID, PVOID*)
{
    char buf[32] = {};
    if (GetEnvironmentVariableA("REPUBLICMP_SMOKE_ACTIONS", buf, sizeof(buf)) > 0 && strcmp(buf, "1") == 0) {
        s_smokeEnabled = true;
    }
    buf[0] = '\0';
    if (GetEnvironmentVariableA("REPUBLICMP_SMOKE_RESYNC", buf, sizeof(buf)) > 0 && strcmp(buf, "1") == 0) {
        s_smokeResyncEnabled = true;
    }
    buf[0] = '\0';
    if (GetEnvironmentVariableA("REPUBLICMP_SMOKE_RESYNC_COUNT", buf, sizeof(buf)) > 0 && buf[0] != '\0') {
        const int parsed = atoi(buf);
        if (parsed >= 1 && parsed <= 10) s_smokeResyncCount = parsed;
    }
    buf[0] = '\0';
    if (GetEnvironmentVariableA("REPUBLICMP_SMOKE_RECONNECT_PHASE", buf, sizeof(buf)) > 0 && strcmp(buf, "1") == 0) {
        s_reconnectPhaseClient = true;
    }
    buf[0] = '\0';
    if (GetEnvironmentVariableA("REPUBLICMP_SMOKE_DLL_PROBE", buf, sizeof(buf)) > 0 && strcmp(buf, "1") == 0) {
        s_smokeDllProbeEnabled = true;
    }
    buf[0] = '\0';
    if (GetEnvironmentVariableA("REPUBLICMP_SMOKE_FRONTLINE", buf, sizeof(buf)) > 0 && strcmp(buf, "1") == 0) {
        s_smokeFrontlineEnabled = true;
    }
    buf[0] = '\0';
    if (GetEnvironmentVariableA("REPUBLICMP_SMOKE_PROFILE", buf, sizeof(buf)) > 0 && buf[0] != '\0') {
        strncpy_s(s_profile, buf, _TRUNCATE);
    }
    return TRUE;
}

static void EnsureSmokeEnvInit()
{
    InitOnceExecuteOnce(&s_envOnce, InitSmokeEnvCallback, nullptr, nullptr);
}

static SmokeSchedule BuildSchedule(bool twoStates)
{
    SmokeSchedule sc = {};
    sc.isChaos = (_stricmp(s_profile, "chaos") == 0);
    sc.isLifecycle = (_stricmp(s_profile, "lifecycle") == 0);
    sc.isFull = (_stricmp(s_profile, "full") == 0);
    sc.isOneState = (!sc.isChaos && !sc.isLifecycle) &&
                    ((_stricmp(s_profile, "one_state") == 0) || !twoStates);
    sc.wantRoads = sc.isFull || sc.isOneState;
    sc.wantResync = s_smokeResyncEnabled;
    sc.baseline = 55ULL;

    if (sc.isFull) {
        sc.afterBlock1 = 262ULL;
        sc.block2Offset = 0ULL;
        sc.afterBlock2 = 422ULL;
        sc.capBldSw = 435ULL;
        sc.netPower = 440ULL;
        sc.roadJoinSignHost = 445ULL;
        sc.cargoLinkHost = 490ULL;
        sc.netPipe = 510ULL;
        sc.capVehSw = 515ULL;
        sc.cargoStopClient = 520ULL;
        sc.netRail = 580ULL;
        sc.netSecondRoad = 595ULL;
        sc.roadOneWay = 815ULL;
        sc.capSetting = 610ULL;
        sc.capRules = 625ULL;
        sc.roadJoinSignClient = 650ULL;
        sc.roadJoinConstrHost = twoStates ? 745ULL : 0ULL;
        sc.buyHost = 430ULL;
        sc.buyClient = 470ULL;
        sc.vehActions = 510ULL;
        sc.autoReplace = 540ULL;
        sc.borderStop = 550ULL;
        sc.lineOp = 570ULL;
        sc.vehSell = 605ULL;
        sc.afterBlock3 = 640ULL;
        sc.bldSetting = 645ULL;
        sc.inviteHost = 665ULL;
        sc.inviteClient = 695ULL;
        sc.stateTransfer = 725ULL;
        sc.bankLoanHost = 765ULL;
        sc.bankLoanClient = 770ULL;
        sc.researchBoth = 775ULL;
        sc.cityRename = 810ULL;
        sc.terrainBrush = 310ULL;
        sc.terrainParityCheck = 420ULL;
        sc.netDemolPlaceSecondRoad = 555ULL;
        sc.afterBlock4 = 852ULL;
        sc.collisionBurst = 860ULL;
        sc.afterBurst = 900ULL;
        sc.speedPause = 905ULL;
        sc.demolishClean = 940ULL;
        sc.clientSpeedModes = 976ULL;
        sc.autoConnPort = 1032ULL;
        sc.postAutoConn = 1048ULL;
        sc.ctrlSuppressAutoConn = 1064ULL;
        sc.vehOwnerShift = twoStates ? 1096ULL : 0ULL;
        sc.afterAutoConn = 1106ULL;
        sc.farmFields = 1110ULL;
        sc.doRoadHeal = 1132ULL;
        sc.preResync = 1160ULL;
        sc.liveResync = 1185ULL;
        sc.utilHashCheck = 62ULL;
        sc.pedDragCliPath = 180ULL;
        sc.pedDragHostSetup = 205ULL;
        sc.pedDragCliPlace = 210ULL;
        sc.pedDragHostVerify = 250ULL;
        sc.softSyncCatchup = 59ULL;
        sc.softSyncCatchupRetry = 539ULL;
        sc.softSyncVerifyOffset = 65ULL;
        sc.measToolArm = 837ULL;
        sc.measToolRestore = 846ULL;
        sc.f1Arm = 266ULL;
        sc.f1Restore = 418ULL;
        sc.coResComplete = 445ULL;
        sc.coResB00 = 755ULL;
        sc.demolRulePrep = 875ULL;
        sc.heldFrameVeh = 485ULL;
        sc.cat6Lshift = 675ULL;
        sc.dlcPowerHigh = 690ULL;
        sc.activeBldScrub = 780ULL;
        sc.netVehRailUpg = 705ULL;
        sc.softSyncBldProd = 478ULL;
        sc.postLoadCheck = 65ULL;
        sc.lineAcceptVehCopy = 432ULL;
        sc.factoryDirGroup = 528ULL;
        sc.railSignal = 642ULL;
        sc.coSourceReorder = 735ULL;
        sc.openWinDemolSafety = 910ULL;
        sc.achProbe = 66ULL;
        sc.treePlantStart = 220ULL;
        sc.treePlantedParity = 256ULL;
        sc.treeClearStart = 264ULL;
        sc.treeClearedParity = 300ULL;
    } else if (sc.isOneState) {
        sc.afterBlock1 = 152ULL;
        sc.block2Offset = 115ULL; // runs Block 2 at ticks 155..300
        sc.afterBlock2 = 305ULL;
        sc.capBldSw = 320ULL;
        sc.roadJoinSignHost = 325ULL;
        sc.roadOneWay = 435ULL;
        sc.capVehSw = 330ULL;
        sc.cargoLinkHost = 345ULL;
        sc.capSetting = 495ULL;
        sc.buyHost = 315ULL;
        sc.buyClient = 355ULL;
        sc.vehSell = 395ULL;
        sc.afterBlock3 = 428ULL;
        sc.bldSetting = 435ULL;
        sc.inviteHost = 480ULL;
        sc.inviteClient = 485ULL;
        sc.cityRename = 510ULL;
        sc.terrainBrush = 185ULL;
        sc.terrainParityCheck = 303ULL;
        sc.netDemolPlaceSecondRoad = 365ULL;
        sc.afterBlock4 = 555ULL;
        sc.speedPause = 560ULL;
        sc.demolishClean = 590ULL;
        sc.clientSpeedModes = 645ULL;
        sc.autoConnPort = 700ULL;
        sc.postAutoConn = 716ULL;
        sc.ctrlSuppressAutoConn = 732ULL;
        sc.afterAutoConn = 770ULL;
        sc.farmFields = 774ULL;
        sc.doRoadHeal = 796ULL;
        sc.preResync = 824ULL;
        sc.liveResync = 850ULL;
        sc.utilHashCheck = 62ULL;
        sc.pedDragCliPath = 602ULL;
        sc.pedDragHostSetup = 610ULL;
        sc.pedDragCliPlace = 614ULL;
        sc.pedDragHostVerify = 640ULL;
        sc.softSyncCatchup = 59ULL;
        sc.softSyncCatchupRetry = 479ULL;
        sc.softSyncVerifyOffset = 60ULL;
        sc.f1Arm = 153ULL;
        sc.f1Restore = 302ULL;
        sc.coResComplete = 315ULL;
        sc.coResB00 = 475ULL;
        sc.demolRulePrep = 535ULL;
        sc.heldFrameVeh = 432ULL;
        sc.cat6Lshift = 425ULL;
        sc.dlcPowerHigh = 452ULL;
        sc.activeBldScrub = 494ULL;
        sc.netVehRailUpg = 465ULL;
        sc.softSyncBldProd = 358ULL;
        sc.postLoadCheck = 65ULL;
        sc.coSourceReorder = 165ULL;
        sc.lineAcceptVehCopy = 317ULL;
        sc.openWinDemolSafety = 436ULL;
        sc.achProbe = 66ULL;
        sc.treePlantStart = 110ULL;
        sc.treePlantedParity = 144ULL;
        sc.treeClearStart = 150ULL;
        sc.treeClearedParity = 180ULL;
    } else if (sc.isLifecycle && s_smokeFrontlineEnabled && sc.wantResync) {
        sc.preResync = 370ULL;
        sc.liveResync = 385ULL;
    } else if (sc.isLifecycle && s_smokeDllProbeEnabled && sc.wantResync) {
        sc.preResync = 120ULL;
        sc.liveResync = 135ULL;
    } else if (!sc.isChaos && !sc.isLifecycle) {
        // quick profile
        sc.afterBlock1 = 155ULL;
        sc.buyHost = 165ULL;
        sc.buyClient = 205ULL;
        sc.vehSell = 245ULL;
        sc.afterBlock3 = 280ULL;
        sc.bldSetting = 285ULL;
        sc.inviteHost = 330ULL;
        sc.inviteClient = 335ULL;
        sc.stateTransfer = 365ULL;
        sc.researchBoth = 400ULL;
        sc.cityRename = 435ULL;
        sc.afterBlock4 = 480ULL;
        sc.speedPause = 485ULL;
        sc.demolishClean = 515ULL;
        sc.preResync = 555ULL;
        sc.liveResync = 580ULL;
    }
    return sc;
}

static void ResetPerGenSteps(bool isHost, bool twoStates)
{
    s_state.discoveryLogged = false;
    s_state.resyncTriggered = false;
    s_state.resyncVerified = false;
    s_state.preResyncTimerDiverged = false;
    s_state.resyncTimerChecked = false;
    s_state.lastBoughtHostVeh = -1;
    s_state.lastBoughtClientVeh = -1;
    memset(&s_state.parity, 0, sizeof(s_state.parity));
    SmokeWorld_Reset(&s_state.world);
    SmokeCapture_Reset(&s_state.capture);
    if (_stricmp(s_profile, "chaos") == 0) {
        SmokeChaos_ResetGen(&s_state.chaos, isHost, s_state.generation, SmokePoison_GetSeed());
    }
    (void)twoStates;
    memset(&s_state.hostVeh, 0, sizeof(s_state.hostVeh));
    memset(&s_state.clientVeh, 0, sizeof(s_state.clientVeh));
    memset(&s_state.vehActions, 0, sizeof(s_state.vehActions));
    memset(&s_state.autoReplace, 0, sizeof(s_state.autoReplace));
    memset(&s_state.borderStop, 0, sizeof(s_state.borderStop));
    memset(&s_state.lineOp, 0, sizeof(s_state.lineOp));
    memset(&s_state.vehSell, 0, sizeof(s_state.vehSell));
    memset(&s_state.bldSetting, 0, sizeof(s_state.bldSetting));
    memset(&s_state.hostCit, 0, sizeof(s_state.hostCit));
    memset(&s_state.clientCit, 0, sizeof(s_state.clientCit));
    memset(&s_state.hostTransfer, 0, sizeof(s_state.hostTransfer));
    memset(&s_state.hostLoan, 0, sizeof(s_state.hostLoan));
    memset(&s_state.clientLoan, 0, sizeof(s_state.clientLoan));
    memset(&s_state.hostResearch, 0, sizeof(s_state.hostResearch));
    memset(&s_state.clientResearch, 0, sizeof(s_state.clientResearch));
    memset(&s_state.hostRename, 0, sizeof(s_state.hostRename));
    memset(&s_state.hostRenameRestore, 0, sizeof(s_state.hostRenameRestore));
    memset(&s_state.hostBurst, 0, sizeof(s_state.hostBurst));
    memset(&s_state.clientBurst, 0, sizeof(s_state.clientBurst));
    memset(&s_state.hostSpeed, 0, sizeof(s_state.hostSpeed));
    memset(&s_state.clientSpeedModes, 0, sizeof(s_state.clientSpeedModes));
    memset(&s_state.softSyncStep, 0, sizeof(s_state.softSyncStep));
    memset(&s_state.disasterGuard, 0, sizeof(s_state.disasterGuard));
    s_state.dllProbe.gen0CmdSubmitted = false;
    s_state.dllProbe.gen0PreVerified = false;
    s_state.dllProbe.gen1LoadChecked = false;
    s_state.dllProbe.gen1FinalVerified = false;
    s_state.dllProbe.bbBaselineCaptured = false;
    memset(&s_state.frontline, 0, sizeof(s_state.frontline));
}

static void LogSmokeAct(unsigned long long tick, const char* step, const char* role,
                        const char* status, const char* detail)
{
    SmokeProbe_LogAct(step, role, status, s_state.generation, tick, detail);
}

static bool SubmitCapturedGameCall(unsigned siteRva, const unsigned long long args[7])
{
    if (!Commands_Capturing()) return false;
    unsigned char msgBuf[256] = {};
    size_t msgSize = 0;
    if (!GameCalls_CaptureMsgForTest(siteRva, args, msgBuf, sizeof(msgBuf), &msgSize) ||
        msgSize == 0 || msgSize > sizeof(msgBuf)) {
        return false;
    }
    Commands_Submit(LS_CMD_GAME_CALL, msgBuf, msgSize);
    return true;
}

static void EmitClientSmokeLatency(const char* step, const char* role, ULONGLONG submitMs)
{
    SmokeProbe_EmitClientLatency(step, role, static_cast<unsigned long long>(submitMs));
}

static bool IsFiniteMoneyMode()
{
    if (!s_exeBase) return false;
    int freeMoney = 0;
    return !SafeReadPod(s_exeBase + WORLD_RVA + WORLD_UNLIMITED_MONEY_OFFSET, &freeMoney) || (freeMoney == 0);
}

static void LogSmokeDiscovery(const char* role)
{
    StateSummary sum = {};
    (void)SmokeProbe_ReadSummary(&sum);
    const double rubWest = TwoStates_IsActive() ? sum.rubState[0] : sum.rub;
    const double rubEast = TwoStates_IsActive() ? sum.rubState[1] : sum.rub;
    DiagLog_Printf("SMOKE",
                   "[SMOKE_DISCOVERY] role=%s profile=%s mode=%d vehCount=%d citCount=%d bldCount=%d rubWest=%.0f rubEast=%.0f",
                   role, s_profile, TwoStates_GetMode(), sum.vehicles, sum.citizens, sum.buildings, rubWest, rubEast);
}

static int FindNextUnunlockedTech(int stateOwner, int excludeTechId)
{
    for (int techId = 1; techId <= 31; ++techId) {
        if (techId != excludeTechId && !TwoStates_IsTechUnlocked(stateOwner, techId)) return techId;
    }
    return 0;
}

static void StepBuyVehicle(const char* role, const char* stepName, int stateOwner,
                           const float* preferredPos, unsigned long long submitTick,
                           unsigned long long tick, SmokeBasicStep* st, int* outVehIdx)
{
    if (submitTick == 0 || st->phase == SMOKE_DONE) return;
    if (st->phase == SMOKE_PENDING && tick >= submitTick) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        st->beforeA = sum.vehicles;
        st->beforeRubA = TwoStates_IsActive() ? sum.rubState[0] : sum.rub;
        st->beforeRubB = TwoStates_IsActive() ? sum.rubState[1] : sum.rub;
        unsigned typeIdx = 0;
        char script[64] = {};
        double priceRub = 0.0;
        char diag[128] = {};
        if (Purchase_SubmitSmokeVehicleForOwner(stateOwner, &typeIdx, script, sizeof(script), &priceRub,
                                                diag, sizeof(diag), preferredPos)) {
            st->expectedPrice = priceRub;
            st->submitMs = GetTickCount64();
            st->phase = SMOKE_SUBMITTED;
            char detail[160] = {};
            _snprintf_s(detail, sizeof(detail), _TRUNCATE, "type=%u,script=%s,rub=%.0f", typeIdx, script, priceRub);
            LogSmokeAct(tick, stepName, role, "SUBMITTED", detail);
        } else {
            st->phase = SMOKE_DONE;
            LogSmokeAct(tick, stepName, role, "FAILED", diag[0] ? diag : "no_eligible_depot_or_type");
        }
        return;
    }
    if (st->phase == SMOKE_SUBMITTED) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        const bool vehGrew = (sum.vehicles > st->beforeA);
        const bool timedOut = (tick >= submitTick + 30ULL);
        if (!vehGrew && !timedOut) return;
        st->phase = SMOKE_DONE;
        if (outVehIdx && vehGrew) *outVehIdx = sum.vehicles - 1;
        bool ok = vehGrew;
        const double nowA = TwoStates_IsActive() ? sum.rubState[0] : sum.rub;
        const double nowB = TwoStates_IsActive() ? sum.rubState[1] : sum.rub;
        if (ok && TwoStates_IsActive() && IsFiniteMoneyMode()) {
            const double spentOwn = (stateOwner == 1) ? (st->beforeRubA - nowA) : (st->beforeRubB - nowB);
            const double otherDropped = (stateOwner == 1) ? (st->beforeRubB - nowB) : (st->beforeRubA - nowA);
            const double minSpend = (st->expectedPrice > 100.0) ? (st->expectedPrice * 0.25) : 0.0;
            const double maxNoise = (st->expectedPrice > 100.0) ? (st->expectedPrice * 0.25) : 5000.0;
            if (spentOwn <= minSpend || otherDropped > maxNoise) ok = false;
        }
        if (ok) EmitClientSmokeLatency(stepName, role, st->submitMs);
        char detail[96] = {};
        _snprintf_s(detail, sizeof(detail), _TRUNCATE, "veh=%d->%d,rubW=%.0f,rubE=%.0f",
                    st->beforeA, sum.vehicles, nowA, nowB);
        LogSmokeAct(tick, stepName, role, ok ? "VERIFIED" : "FAILED", detail);
    }
}

static void StepVehActionsHost(unsigned long long submitTick, unsigned long long tick,
                               int preferVehIdx, SmokeBasicStep* st)
{
    if (submitTick == 0 || st->phase == SMOKE_DONE) return;
    if (st->phase == SMOKE_PENDING && tick >= submitTick) {
        int chosen = -1;
        if (GameCalls_SubmitSmokeVehicleAction(1, preferVehIdx, SMOKE_VEH_NEXT_SKIN, &chosen) &&
            GameCalls_SubmitSmokeVehicleAction(1, chosen, SMOKE_VEH_TOGGLE_STATE, &chosen) &&
            GameCalls_SubmitSmokeVehicleAction(1, chosen, SMOKE_VEH_SEND_DEPOT, &chosen)) {
            unsigned long long vehPtr = 0ULL;
            int vehId = 0;
            int preSkin = -1;
            if (SmokeProbe_ReadVehiclePtrByIndex(chosen, &vehPtr, &vehId)) {
                (void)SafeReadPod(reinterpret_cast<const int*>(vehPtr + 0x1738u), &preSkin);
            }
            st->beforeA = chosen;
            st->savedWord = vehPtr;
            st->expectedId = vehId;
            st->beforeB = preSkin;
            st->phase = SMOKE_SUBMITTED;
            LogSmokeAct(tick, "VEH_ACTIONS_HOST", "HOST", "SUBMITTED", "skin+toggle+depot");
        } else {
            st->phase = SMOKE_DONE;
            LogSmokeAct(tick, "VEH_ACTIONS_HOST", "HOST", "FAILED", "submit_veh_action_failed");
        }
        return;
    }
    if (st->phase == SMOKE_SUBMITTED && tick >= submitTick + 25ULL) {
        st->phase = SMOKE_DONE;
        const bool live = (st->savedWord != 0ULL) &&
                          SmokeProbe_IsObjectPtrLiveWithId(s_exeBase, VEC_VEHICLES_BEGIN_RVA,
                                                           VEH_ID_OFFSET, st->savedWord, st->expectedId);
        int postSkin = -1;
        uintptr_t curBld = 0;
        uintptr_t homeBld = 0;
        if (live) {
            (void)SafeReadPod(reinterpret_cast<const int*>(st->savedWord + 0x1738u), &postSkin);
            (void)SafeReadPod(reinterpret_cast<const uintptr_t*>(st->savedWord + VEH_CUR_BLD_OFFSET), &curBld);
            (void)SafeReadPod(reinterpret_cast<const uintptr_t*>(st->savedWord + VEH_HOME_OFFSET), &homeBld);
        }
        const bool inDepot = IsPointerLikeX64(curBld) || IsPointerLikeX64(homeBld);
        const bool skinChanged = (postSkin >= 0 && st->beforeB >= 0 && postSkin != st->beforeB);
        const bool ok = live && (skinChanged || inDepot);
        char det[80] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "vehIdx=%d,skin=%d->%d,inDepot=%d",
                    st->beforeA, st->beforeB, postSkin, inDepot ? 1 : 0);
        LogSmokeAct(tick, "VEH_ACTIONS_HOST", "HOST", ok ? "VERIFIED" : "FAILED", det);
    }
}

static void StepAutoReplaceHost(unsigned long long submitTick, unsigned long long tick, SmokeBasicStep* st)
{
    if (submitTick == 0 || st->phase == SMOKE_DONE) return;
    if (st->phase == SMOKE_PENDING && tick >= submitTick) {
        unsigned idx = 0;
        char script[64] = {};
        if (Purchase_SubmitSmokeAutoReplace(1, false, &idx, script, sizeof(script))) {
            st->phase = SMOKE_SUBMITTED;
            LogSmokeAct(tick, "AUTO_REPLACE_SET_CLEAR", "HOST", "SUBMITTED", script);
        } else {
            st->phase = SMOKE_DONE;
            LogSmokeAct(tick, "AUTO_REPLACE_SET_CLEAR", "HOST", "FAILED", "set_failed");
        }
        return;
    }
    if (st->phase == SMOKE_SUBMITTED && tick >= submitTick + 12ULL) {
        unsigned idx = 0;
        if (Purchase_SubmitSmokeAutoReplace(1, true, &idx, nullptr, 0)) {
            st->phase = SMOKE_STAGE2;
        } else {
            st->phase = SMOKE_DONE;
            LogSmokeAct(tick, "AUTO_REPLACE_SET_CLEAR", "HOST", "FAILED", "clear_failed");
        }
        return;
    }
    if (st->phase == SMOKE_STAGE2 && tick >= submitTick + 25ULL) {
        st->phase = SMOKE_DONE;
        LogSmokeAct(tick, "AUTO_REPLACE_SET_CLEAR", "HOST", "VERIFIED", "set_then_clear");
    }
}

static bool ResolveBorderStopTarget(int preferVehIdx, unsigned long long* outVeh, int* outVehId,
                                    unsigned long long* outBorderBld, unsigned* outSiteRva)
{
    if (!s_exeBase || !outVeh || !outVehId || !outBorderBld || !outSiteRva) return false;
    *outVeh = 0ULL;
    *outVehId = 0;
    *outBorderBld = 0ULL;
    *outSiteRva = 0u;
    if (!SmokeProbe_ReadVehiclePtrByIndex(preferVehIdx, outVeh, outVehId)) {
        const unsigned long long fallback = SmokeProbe_FindOwnedVehiclePtr(1);
        int fid = 0;
        if (fallback && SafeReadPod(reinterpret_cast<const int*>(fallback + VEH_ID_OFFSET), &fid)) {
            *outVeh = fallback;
            *outVehId = fid;
        }
    }
    if (!*outVeh) return false;

    uintptr_t borderPtr = 0;
    if (SafeReadPod(s_exeBase + WORLD_RVA + WORLD_SOVIET_BORDER_BLD_OFF, &borderPtr) &&
        IsPointerLikeX64(borderPtr)) {
        *outBorderBld = static_cast<unsigned long long>(borderPtr);
        *outSiteRva = 0x81873Au;
        return true;
    }
    if (SafeReadPod(s_exeBase + WORLD_RVA + WORLD_WESTERN_BORDER_BLD_OFF, &borderPtr) &&
        IsPointerLikeX64(borderPtr)) {
        *outBorderBld = static_cast<unsigned long long>(borderPtr);
        *outSiteRva = 0x818A2Cu;
        return true;
    }
    return false;
}

static void StepBorderStopHost(unsigned long long submitTick, unsigned long long tick,
                               int preferVehIdx, SmokeBasicStep* st)
{
    if (submitTick == 0 || !s_exeBase || st->phase == SMOKE_DONE) return;
    if (st->phase == SMOKE_PENDING) {
        if (tick < submitTick) return;
        unsigned long long vehPtr = 0ULL;
        unsigned long long borderBld = 0ULL;
        int vehId = 0;
        unsigned siteRva = 0u;
        if (!ResolveBorderStopTarget(preferVehIdx, &vehPtr, &vehId, &borderBld, &siteRva)) {
            st->phase = SMOKE_DONE;
            LogSmokeAct(tick, "BORDER_STOP_ADD_DELETE_HOST", "HOST", "FAILED",
                        vehPtr ? "no_border_building" : "no_owned_vehicle");
            return;
        }
        unsigned beforeStops = 0u;
        if (!SmokeProbe_ReadVehicleStopCount(vehPtr, &beforeStops)) {
            st->phase = SMOKE_DONE;
            LogSmokeAct(tick, "BORDER_STOP_ADD_DELETE_HOST", "HOST", "FAILED", "read_stops_failed");
            return;
        }
        const unsigned long long addArgs[7] = {
            vehPtr, borderBld, static_cast<unsigned long long>(static_cast<unsigned>(-1)),
            0ULL, 0ULL, 0ULL, 0ULL
        };
        if (!SubmitCapturedGameCall(siteRva, addArgs)) {
            st->phase = SMOKE_DONE;
            LogSmokeAct(tick, "BORDER_STOP_ADD_DELETE_HOST", "HOST", "FAILED", "submit_add_border_failed");
            return;
        }
        st->savedWord = vehPtr;
        st->expectedId = vehId;
        st->beforeA = static_cast<int>(beforeStops);
        st->stage2SubmitTick = tick;
        st->phase = SMOKE_SUBMITTED;
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "site=0x%X,before=%u", siteRva, beforeStops);
        LogSmokeAct(tick, "BORDER_STOP_ADD_DELETE_HOST", "HOST", "SUBMITTED", det);
        return;
    }
    if (!SmokeProbe_IsObjectPtrLiveWithId(s_exeBase, VEC_VEHICLES_BEGIN_RVA,
                                          VEH_ID_OFFSET, st->savedWord, st->expectedId)) {
        st->phase = SMOKE_DONE;
        LogSmokeAct(tick, "BORDER_STOP_ADD_DELETE_HOST", "HOST", "FAILED", "veh_no_longer_live");
        return;
    }
    if (st->phase == SMOKE_SUBMITTED) {
        unsigned curStops = 0u;
        const bool added = SmokeProbe_ReadVehicleStopCount(st->savedWord, &curStops) &&
                           curStops > static_cast<unsigned>(st->beforeA);
        if (!added) {
            if (tick >= st->stage2SubmitTick + 20ULL) {
                st->phase = SMOKE_DONE;
                char det[48] = {};
                _snprintf_s(det, sizeof(det), _TRUNCATE, "add_timeout_stops=%d->%u", st->beforeA, curStops);
                LogSmokeAct(tick, "BORDER_STOP_ADD_DELETE_HOST", "HOST", "FAILED", det);
            }
            return;
        }
        const unsigned long long delArgs[7] = {
            st->savedWord, static_cast<unsigned long long>(curStops - 1u), 0ULL, 0ULL, 0ULL, 0ULL, 0ULL
        };
        if (!SubmitCapturedGameCall(0x818D5Du, delArgs)) {
            st->phase = SMOKE_DONE;
            LogSmokeAct(tick, "BORDER_STOP_ADD_DELETE_HOST", "HOST", "FAILED", "submit_del_stop_failed");
            return;
        }
        st->beforeB = static_cast<int>(curStops);
        st->stage2SubmitTick = tick;
        st->phase = SMOKE_STAGE2;
        return;
    }
    if (st->phase == SMOKE_STAGE2) {
        unsigned curStops = 0u;
        const bool okRead = SmokeProbe_ReadVehicleStopCount(st->savedWord, &curStops);
        const bool restored = okRead && (curStops == static_cast<unsigned>(st->beforeA));
        if (!restored && tick < st->stage2SubmitTick + 20ULL) return;
        st->phase = SMOKE_DONE;
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "stops=%d->%d->%u", st->beforeA, st->beforeB, curStops);
        LogSmokeAct(tick, "BORDER_STOP_ADD_DELETE_HOST", "HOST", restored ? "VERIFIED" : "FAILED", det);
    }
}

static void StepLineCreateDelete(unsigned long long submitTick, unsigned long long tick, SmokeBasicStep* st)
{
    if (submitTick == 0 || st->phase == SMOKE_DONE) return;
    if (st->phase == SMOKE_PENDING && tick >= submitTick) {
        int before = 0;
        if (GameCalls_SubmitSmokeLineOp(false, &before)) {
            st->beforeA = before;
            st->phase = SMOKE_SUBMITTED;
            LogSmokeAct(tick, "LINE_CREATE_DELETE", "HOST", "SUBMITTED", "create_line");
        } else {
            st->phase = SMOKE_DONE;
            LogSmokeAct(tick, "LINE_CREATE_DELETE", "HOST", "FAILED", "create_submit_failed");
        }
        return;
    }
    if (st->phase == SMOKE_SUBMITTED && tick >= submitTick + 15ULL) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        if (sum.lines <= st->beforeA) {
            st->phase = SMOKE_DONE;
            LogSmokeAct(tick, "LINE_CREATE_DELETE", "HOST", "FAILED", "line_count_did_not_grow");
            return;
        }
        int midCount = 0;
        if (GameCalls_SubmitSmokeLineOp(true, &midCount)) {
            st->beforeB = midCount;
            st->phase = SMOKE_STAGE2;
        } else {
            st->phase = SMOKE_DONE;
            LogSmokeAct(tick, "LINE_CREATE_DELETE", "HOST", "FAILED", "delete_submit_failed");
        }
        return;
    }
    if (st->phase == SMOKE_STAGE2 && tick >= submitTick + 30ULL) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        st->phase = SMOKE_DONE;
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "lines=%d->%d->%d", st->beforeA, st->beforeB, sum.lines);
        LogSmokeAct(tick, "LINE_CREATE_DELETE", "HOST", (sum.lines == st->beforeA) ? "VERIFIED" : "FAILED", det);
    }
}

static void StepSellVehicleHost(unsigned long long submitTick, unsigned long long tick,
                                int* ioPreferVehIdx, SmokeBasicStep* st)
{
    if (submitTick == 0 || st->phase == SMOKE_DONE) return;
    if (st->phase == SMOKE_PENDING && tick >= submitTick) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        st->beforeA = sum.vehicles;
        const int preferIdx = ioPreferVehIdx ? *ioPreferVehIdx : -1;
        int chosen = -1;
        if (GameCalls_SubmitSmokeVehicleAction(1, preferIdx, SMOKE_VEH_SELL, &chosen)) {
            st->phase = SMOKE_SUBMITTED;
            if (ioPreferVehIdx && *ioPreferVehIdx >= 0 && chosen >= 0 && chosen <= *ioPreferVehIdx) {
                *ioPreferVehIdx = -1;
            }
            LogSmokeAct(tick, "VEH_SELL_HOST", "HOST", "SUBMITTED", "sell_road_vehicle");
        } else {
            st->phase = SMOKE_DONE;
            LogSmokeAct(tick, "VEH_SELL_HOST", "HOST", "FAILED", "no_owned_vehicle");
        }
        return;
    }
    if (st->phase == SMOKE_SUBMITTED && tick >= submitTick + 30ULL) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        st->phase = SMOKE_DONE;
        if (sum.vehicles < st->beforeA && ioPreferVehIdx) {
            *ioPreferVehIdx = -1;
        }
        char det[48] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "veh=%d->%d", st->beforeA, sum.vehicles);
        LogSmokeAct(tick, "VEH_SELL_HOST", "HOST", (sum.vehicles < st->beforeA) ? "VERIFIED" : "FAILED", det);
    }
}

static void StepBuildingWorkerSetting(unsigned long long submitTick, unsigned long long tick, SmokeBasicStep* st)
{
    if (submitTick == 0 || st->phase == SMOKE_DONE) return;
    if (st->phase == SMOKE_PENDING && tick >= submitTick) {
        if (!SmokeProbe_FindOwnedBuildingForSetting(1, st->pos, &st->category, &st->savedWord)) {
            st->phase = SMOKE_DONE;
            LogSmokeAct(tick, "BLD_SETTING_WORKERS", "HOST", "FAILED", "no_owned_building");
            return;
        }
        unsigned curLow = static_cast<unsigned>(st->savedWord & 0xFFFFFFFFull);
        unsigned newLow = (curLow > 1u) ? (curLow - 1u) : (curLow + 1u);
        unsigned long long newWord = (st->savedWord & 0xFFFFFFFF00000000ull) | newLow;
        st->expectedId = static_cast<int>(newLow);
        SmokeWorld_SubmitSetting(st->pos, st->category, 4 /* workers / visitors */, newWord);
        st->phase = SMOKE_SUBMITTED;
        LogSmokeAct(tick, "BLD_SETTING_WORKERS", "HOST", "SUBMITTED", "field4_workers");
        return;
    }
    if (st->phase == SMOKE_SUBMITTED && tick >= submitTick + 20ULL) {
        unsigned long long readWord = 0;
        if (!SmokeProbe_ReadBuildingFieldAtPos(st->pos, st->category, 0xDECu, 8u, &readWord) ||
            static_cast<unsigned>(readWord & 0xFFFFFFFFull) != static_cast<unsigned>(st->expectedId)) {
            st->phase = SMOKE_DONE;
            LogSmokeAct(tick, "BLD_SETTING_WORKERS", "HOST", "FAILED", "mutated_value_mismatch");
            return;
        }
        SmokeWorld_SubmitSetting(st->pos, st->category, 4, st->savedWord);
        st->phase = SMOKE_STAGE2;
        return;
    }
    if (st->phase == SMOKE_STAGE2 && tick >= submitTick + 40ULL) {
        unsigned long long readWord = 0;
        const bool ok = SmokeProbe_ReadBuildingFieldAtPos(st->pos, st->category, 0xDECu, 8u, &readWord) &&
                        (readWord == st->savedWord);
        st->phase = SMOKE_DONE;
        LogSmokeAct(tick, "BLD_SETTING_WORKERS", "HOST", ok ? "VERIFIED" : "FAILED", "mutated_and_restored");
    }
}

static void StepInviteCitizens(const char* role, const char* stepName, int stateOwner,
                               unsigned long long submitTick, unsigned long long tick, SmokeBasicStep* st)
{
    if (submitTick == 0 || st->phase == SMOKE_DONE) return;
    if (st->phase == SMOKE_PENDING && tick >= submitTick) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        st->beforeA = sum.citizens;
        int freeFlats = 0;
        if (GameCalls_SubmitSmokeInviteCitizens(stateOwner, 2u, &freeFlats)) {
            st->submitMs = GetTickCount64();
            st->phase = SMOKE_SUBMITTED;
            char detail[64] = {};
            _snprintf_s(detail, sizeof(detail), _TRUNCATE, "mode=2,freeFlats=%d", freeFlats);
            LogSmokeAct(tick, stepName, role, "SUBMITTED", detail);
        } else {
            st->phase = SMOKE_DONE;
            LogSmokeAct(tick, stepName, role, "FAILED", "no_eligible_residential");
        }
        return;
    }
    if (st->phase == SMOKE_SUBMITTED) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        const bool citGrew = (sum.citizens > st->beforeA);
        const bool timedOut = (tick >= submitTick + 25ULL);
        if (!citGrew && !timedOut) return;
        st->phase = SMOKE_DONE;
        if (citGrew) EmitClientSmokeLatency(stepName, role, st->submitMs);
        char detail[64] = {};
        _snprintf_s(detail, sizeof(detail), _TRUNCATE, "cit=%d->%d", st->beforeA, sum.citizens);
        LogSmokeAct(tick, stepName, role, citGrew ? "VERIFIED" : "FAILED", detail);
    }
}

static void StepStateTransferBoth(unsigned long long submitTick, unsigned long long tick,
                                  bool bidirectional, SmokeBasicStep* st)
{
    if (submitTick == 0 || st->phase == SMOKE_DONE) return;
    if (!TwoStates_IsActive() || !IsFiniteMoneyMode()) {
        if (tick >= submitTick) {
            st->phase = SMOKE_DONE;
            LogSmokeAct(tick, "STATE_TRANSFER_W2E", "HOST", "FAILED", "requires_two_states_finite_money");
        }
        return;
    }
    if (st->phase == SMOKE_PENDING && tick >= submitTick) {
        const double eastBefore = TwoStates_GetRubles(2);
        const double amt = (TwoStates_GetRubles(1) >= 50000.0) ? 50000.0 : 1000.0;
        st->beforeRubA = TwoStates_GetRubles(1);
        st->beforeRubB = eastBefore;
        TwoStates_RequestTransfer(amt, 0.0);
        st->phase = SMOKE_SUBMITTED;
        LogSmokeAct(tick, "STATE_TRANSFER_W2E", "HOST", "SUBMITTED", "W->E");
        return;
    }
    if (st->phase == SMOKE_SUBMITTED && tick >= submitTick + 20ULL) {
        const double eastNow = TwoStates_GetRubles(2);
        const bool ok = (eastNow > st->beforeRubB);
        LogSmokeAct(tick, "STATE_TRANSFER_W2E", "HOST", ok ? "VERIFIED" : "FAILED", "W->E_applied");
        if (!bidirectional) {
            st->phase = SMOKE_DONE;
            return;
        }
        st->beforeRubA = TwoStates_GetRubles(1);
        st->beforeRubB = eastNow;
        st->beforeUsdB = TwoStates_GetDollars(2);
        TwoStates_RequestTransfer(25000.0, 10000.0);
        st->phase = SMOKE_STAGE2;
        return;
    }
    if (st->phase == SMOKE_STAGE2 && tick >= submitTick + 35ULL) {
        st->phase = SMOKE_DONE;
        const bool ok = (TwoStates_GetRubles(2) > st->beforeRubB) &&
                        (TwoStates_GetDollars(2) > st->beforeUsdB);
        LogSmokeAct(tick, "STATE_TRANSFER_BOTH", "HOST",
                    ok ? "VERIFIED" : "FAILED", "two_transfers_verified");
    }
}

static void StepBankLoan(const char* role, const char* stepName, int stateOwner, bool isUsd,
                         double amount, unsigned long long submitTick, unsigned long long tick, SmokeBasicStep* st)
{
    if (submitTick == 0 || st->phase == SMOKE_DONE) return;
    if (st->phase == SMOKE_PENDING && tick >= submitTick) {
        int ownLoans = 0;
        TwoStates_GetLoanDebt(stateOwner, nullptr, nullptr, &ownLoans);
        st->beforeA = ownLoans;
        st->beforeRubA = isUsd ? TwoStates_GetDollars(stateOwner) : TwoStates_GetRubles(stateOwner);
        if (TwoStates_SubmitSmokeLoan(stateOwner, true, isUsd, amount)) {
            st->submitMs = GetTickCount64();
            st->phase = SMOKE_SUBMITTED;
            LogSmokeAct(tick, stepName, role, "SUBMITTED", isUsd ? "borrow_usd" : "borrow_rub");
        } else {
            st->phase = SMOKE_DONE;
            LogSmokeAct(tick, stepName, role, "FAILED", "borrow_submit_failed");
        }
        return;
    }
    if (st->phase == SMOKE_SUBMITTED) {
        int ownLoans = 0;
        TwoStates_GetLoanDebt(stateOwner, nullptr, nullptr, &ownLoans);
        const double nowBal = isUsd ? TwoStates_GetDollars(stateOwner) : TwoStates_GetRubles(stateOwner);
        const bool borrowed = (ownLoans > st->beforeA && nowBal > st->beforeRubA);
        if (!borrowed) {
            if (tick >= submitTick + 25ULL) {
                st->phase = SMOKE_DONE;
                LogSmokeAct(tick, stepName, role, "FAILED", "borrow_not_reflected");
            }
            return;
        }
        if (TwoStates_SubmitSmokeLoan(stateOwner, false, isUsd, amount)) {
            st->submitMs = GetTickCount64();
            st->stage2SubmitTick = tick;
            st->phase = SMOKE_STAGE2;
        } else {
            st->phase = SMOKE_DONE;
            LogSmokeAct(tick, stepName, role, "FAILED", "repay_submit_failed");
        }
        return;
    }
    if (st->phase == SMOKE_STAGE2) {
        int ownLoans = 0;
        TwoStates_GetLoanDebt(stateOwner, nullptr, nullptr, &ownLoans);
        const bool repaid = (ownLoans == st->beforeA);
        const bool timedOut = (tick >= st->stage2SubmitTick + 25ULL);
        if (!repaid && !timedOut) return;
        st->phase = SMOKE_DONE;
        if (repaid) EmitClientSmokeLatency(stepName, role, st->submitMs);
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "loans=%d->%d", st->beforeA, ownLoans);
        LogSmokeAct(tick, stepName, role, repaid ? "VERIFIED" : "FAILED", det);
    }
}

static void StepConcurrentResearch(const char* role, const char* stepName, int stateOwner,
                                   unsigned long long submitTick, unsigned long long tick, SmokeBasicStep* st)
{
    if (submitTick == 0 || !TwoStates_IsActive() || st->phase == SMOKE_DONE) return;
    if (st->phase == SMOKE_PENDING && tick >= submitTick) {
        const int existingActive = TwoStates_GetActiveTech(stateOwner);
        const int techId = FindNextUnunlockedTech(stateOwner, existingActive);
        if (techId <= 0 || !Commands_Capturing()) {
            st->phase = SMOKE_DONE;
            LogSmokeAct(tick, stepName, role, "FAILED", "no_available_tech");
            return;
        }
        LsResearchCommand rc = { stateOwner, techId, 0.0f };
        Commands_Submit(LS_CMD_RESEARCH, &rc, sizeof(rc));
        st->expectedId = techId;
        st->submitMs = GetTickCount64();
        st->phase = SMOKE_SUBMITTED;
        char detail[64] = {};
        _snprintf_s(detail, sizeof(detail), _TRUNCATE, "owner=%d,tech=%d", stateOwner, techId);
        LogSmokeAct(tick, stepName, role, "SUBMITTED", detail);
        return;
    }
    if (st->phase == SMOKE_SUBMITTED) {
        const int activeTech = TwoStates_GetActiveTech(stateOwner);
        const bool unlocked = TwoStates_IsTechUnlocked(stateOwner, st->expectedId);
        const bool applied = (activeTech == st->expectedId || unlocked);
        const bool timedOut = (tick >= submitTick + 25ULL);
        if (!applied && !timedOut) return;
        st->phase = SMOKE_DONE;
        if (applied) EmitClientSmokeLatency(stepName, role, st->submitMs);
        char detail[64] = {};
        _snprintf_s(detail, sizeof(detail), _TRUNCATE, "owner=%d,active=%d,expected=%d",
                    stateOwner, activeTech, st->expectedId);
        LogSmokeAct(tick, stepName, role, applied ? "VERIFIED" : "FAILED", detail);
    }
}

static void StepHostCityRename(unsigned long long submitTick, unsigned long long tick,
                               SmokeBasicStep* renameSt, SmokeBasicStep* restoreSt)
{
    if (submitTick == 0) return;
    if (renameSt->phase == SMOKE_PENDING && tick >= submitTick) {
        int cityCount = 0;
        wchar_t curName[64] = {};
        (void)Rename_ReadSmokeCityName(0, curName, _countof(curName), &cityCount);
        if (cityCount <= 0) {
            renameSt->phase = SMOKE_DONE;
            restoreSt->phase = SMOKE_DONE;
            LogSmokeAct(tick, "CITY_RENAME", "HOST", "FAILED", "no_cities");
            return;
        }
        if (Rename_SubmitSmokeCityRename(0, L"SmokeTestCity", renameSt->prevName, _countof(renameSt->prevName))) {
            renameSt->phase = SMOKE_SUBMITTED;
            LogSmokeAct(tick, "CITY_RENAME", "HOST", "SUBMITTED", "idx=0,new=SmokeTestCity");
        } else {
            renameSt->phase = SMOKE_DONE;
            restoreSt->phase = SMOKE_DONE;
            LogSmokeAct(tick, "CITY_RENAME", "HOST", "FAILED", "submit_failed");
        }
        return;
    }
    if (renameSt->phase == SMOKE_SUBMITTED && tick >= submitTick + 20ULL) {
        wchar_t curName[64] = {};
        int cityCount = 0;
        const bool readOk = Rename_ReadSmokeCityName(0, curName, _countof(curName), &cityCount);
        const bool matched = readOk && (wcscmp(curName, L"SmokeTestCity") == 0);
        renameSt->phase = SMOKE_DONE;
        LogSmokeAct(tick, "CITY_RENAME", "HOST", matched ? "VERIFIED" : "FAILED", "idx=0,target=SmokeTestCity");
        if (renameSt->prevName[0] != L'\0' &&
            Rename_SubmitSmokeCityRename(0, renameSt->prevName, nullptr, 0)) {
            restoreSt->phase = SMOKE_SUBMITTED;
            LogSmokeAct(tick, "CITY_RENAME_RESTORE", "HOST", "SUBMITTED", "idx=0");
        } else {
            restoreSt->phase = SMOKE_DONE;
            LogSmokeAct(tick, "CITY_RENAME_RESTORE", "HOST", "FAILED", "restore_submit_failed");
        }
        return;
    }
    if (restoreSt->phase == SMOKE_SUBMITTED && tick >= submitTick + 35ULL) {
        wchar_t curName[64] = {};
        int cityCount = 0;
        const bool readOk = Rename_ReadSmokeCityName(0, curName, _countof(curName), &cityCount);
        const bool restored = readOk && (wcscmp(curName, renameSt->prevName) == 0);
        restoreSt->phase = SMOKE_DONE;
        LogSmokeAct(tick, "CITY_RENAME_RESTORE", "HOST", restored ? "VERIFIED" : "FAILED", "idx=0");
    }
}

static void StepCollisionBurst(bool isHost, bool twoStates, unsigned long long submitTick,
                               unsigned long long tick, SmokeBasicStep* hostSt, SmokeBasicStep* clientSt)
{
    if (submitTick == 0) return;
    SmokeBasicStep* st = isHost ? hostSt : clientSt;
    if (!st || st->phase == SMOKE_DONE) return;
    const char* role = isHost ? "HOST" : "CLIENT";
    const int owner = (!isHost && twoStates) ? 2 : 1;
    const float* depotPos = isHost
        ? (s_state.world.hasHostDepot ? s_state.world.hostDepotPos : nullptr)
        : (s_state.world.hasClientDepot ? s_state.world.clientDepotPos : nullptr);
    if (st->phase == SMOKE_PENDING && tick >= submitTick) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        st->beforeA = sum.vehicles;
        st->beforeB = sum.citizens;
        int freeFlats = 0;
        const bool ok1 = Purchase_SubmitSmokeVehicleForOwner(owner, nullptr, nullptr, 0, nullptr, nullptr, 0, depotPos);
        const bool ok2 = GameCalls_SubmitSmokeInviteCitizens(owner, 2u, &freeFlats);
        const int mask = (ok1 ? 1 : 0) | (ok2 ? 2 : 0);
        st->expectedId = mask;
        if (mask != 0) {
            st->phase = SMOKE_SUBMITTED;
            char det[48] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "mask=%d", mask);
            LogSmokeAct(tick, "SAME_TICK_COLLISION_BURST", role, "SUBMITTED", det);
        } else {
            st->phase = SMOKE_DONE;
            LogSmokeAct(tick, "SAME_TICK_COLLISION_BURST", role, "FAILED",
                        isHost ? "host_burst_submit_failed" : "client_burst_submit_failed");
        }
    } else if (st->phase == SMOKE_SUBMITTED && tick >= submitTick + 30ULL) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        st->phase = SMOKE_DONE;
        const bool vehOk = ((st->expectedId & 1) == 0) || (sum.vehicles > st->beforeA);
        const bool citOk = ((st->expectedId & 2) == 0) || (sum.citizens > st->beforeB);
        const bool ok = (st->expectedId != 0) && vehOk && citOk;
        if (ok && isHost && (st->expectedId & 1) != 0) {
            (void)GameCalls_SubmitSmokeVehicleAction(1, -1, SMOKE_VEH_SELL, nullptr);
        }
        char det[96] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "veh=%d->%d,cit=%d->%d,mask=%d",
                    st->beforeA, sum.vehicles, st->beforeB, sum.citizens, st->expectedId);
        LogSmokeAct(tick, "SAME_TICK_COLLISION_BURST", role, ok ? "VERIFIED" : "FAILED", det);
    }
}

static void StepHostSpeedAndPauseLocked(unsigned long long submitTick, unsigned long long tick,
                                        bool paused, int speed, bool pausedDemoDone,
                                        SmokeSpeedStep* st, int* outSpeedReq)
{
    if (outSpeedReq) *outSpeedReq = -1;
    if (submitTick == 0 || st->stage == 5) return;
    if (st->stage == 0 && tick >= submitTick) {
        if (outSpeedReq) *outSpeedReq = 0;
        st->stage = 1;
        st->observedPaused = false;
        st->stageStartMs = GetTickCount64();
        LogSmokeAct(tick, "SPEED_AND_PAUSE", "HOST", "SUBMITTED", "pause_1_2_3_2");
        return;
    }
    const ULONGLONG elapsed = GetTickCount64() - st->stageStartMs;
    if (st->stage == 1) {
        if (paused) st->observedPaused = true;
        if ((st->observedPaused && elapsed >= 800ULL && pausedDemoDone) || elapsed >= 6500ULL) {
            if (outSpeedReq) *outSpeedReq = 1;
            st->stage = 2;
            st->stageStartMs = GetTickCount64();
        }
    } else if (st->stage == 2 && (elapsed >= 600ULL)) {
        if (outSpeedReq) *outSpeedReq = 3;
        st->stage = 3;
        st->stageStartMs = GetTickCount64();
    } else if (st->stage == 3 && (elapsed >= 600ULL)) {
        if (outSpeedReq) *outSpeedReq = 2;
        st->stage = 4;
        st->stageStartMs = GetTickCount64();
        st->resumeBaseTick = tick;
    } else if (st->stage == 4) {
        if (st->observedPaused && !paused && speed == 2 && tick > st->resumeBaseTick) {
            st->stage = 5;
            LogSmokeAct(tick, "SPEED_AND_PAUSE", "HOST", "VERIFIED", "paused_1x_3x_2x");
        } else if (elapsed >= 5000ULL) {
            st->stage = 5;
            LogSmokeAct(tick, "SPEED_AND_PAUSE", "HOST", "FAILED", "speed_cycle_timeout");
        }
    }
}

static void FailHostClientSpeedModesLocked(unsigned long long tick, SmokeClientSpeedModesState* st,
                                           SmokeClientSpeedOps* ops, const char* reason)
{
    st->done = true;
    st->active = false;
    if (ops) {
        ops->setHostMode = st->savedMode;
        ops->reqHostSpeed = 1;
    }
    LogSmokeAct(tick, "CLIENT_SPEED_MODES", "HOST", "FAILED", reason);
}

static void StepHostClientSpeedEarlyLocked(const SmokeSchedule& sc, bool twoStates,
                                           unsigned long long tick, bool paused, int speed,
                                           int maxBoost, ULONGLONG nowMs, ULONGLONG stageElapsed,
                                           SmokeClientSpeedModesState* st, SmokeClientSpeedOps* ops)
{
    if (st->stage == 0) {
        const bool demolDone = (sc.demolishClean == 0ULL) || (s_state.world.demolishAllPhase == SW_DONE);
        if (tick < sc.clientSpeedModes || s_state.hostSpeed.stage != 5 || !demolDone) return;
        if (!st->capturedInitialMode) {
            st->savedMode = twoStates ? static_cast<int>(COOP_SPEED_FULL_EQUAL)
                                      : static_cast<int>(COOP_SPEED_HOST_ONLY);
            st->capturedInitialMode = true;
        }
        st->active = true;
        st->stage = 1;
        st->sawSpeed1 = false;
        st->stageStartMs = nowMs;
        ops->setHostMode = static_cast<int>(COOP_SPEED_HOST_ONLY);
        ops->reqHostSpeed = 1;
        LogSmokeAct(tick, "CLIENT_SPEED_MODES", "HOST", "SUBMITTED", "m0_m1_m2_m3");
        return;
    }
    if (st->stage == 1) {
        if (!st->sawSpeed1) {
            if (!paused && speed == 1 && maxBoost == 0) {
                st->sawSpeed1 = true;
                st->holdStartMs = nowMs;
                st->holdBaseTick = tick;
            } else if (stageElapsed >= 5000ULL) {
                FailHostClientSpeedModesLocked(tick, st, ops, "m0_enter_1x_timeout");
            }
            return;
        }
        if (paused || speed != 1 || maxBoost != 0) {
            FailHostClientSpeedModesLocked(tick, st, ops, "m0_blocked_client_mutated_host");
            return;
        }
        if ((nowMs - st->holdStartMs) >= 480ULL && (tick - st->holdBaseTick) >= 8ULL) {
            st->stage = 2;
            st->observedPaused = false;
            st->stageStartMs = nowMs;
            ops->setHostMode = static_cast<int>(COOP_SPEED_CLIENT_PAUSE);
        }
        return;
    }
    if (speed != 1 || maxBoost != 0) {
        FailHostClientSpeedModesLocked(tick, st, ops, "m1_unexpected_speed_or_boost");
        return;
    }
    if (paused && !st->observedPaused) {
        st->observedPaused = true;
        st->resumeBaseTick = tick;
    }
    if (st->observedPaused && !paused && tick > st->resumeBaseTick) {
        st->stage = 3;
        st->sawSpeed2 = false;
        st->stageStartMs = nowMs;
        ops->setHostMode = static_cast<int>(COOP_SPEED_CLIENT_NORMAL);
    } else if (stageElapsed >= 8000ULL) {
        FailHostClientSpeedModesLocked(tick, st, ops, "m1_pause_unpause_timeout");
    }
}

static void StepHostClientSpeedLateLocked(unsigned long long tick, bool paused, int speed,
                                          int maxBoost, ULONGLONG nowMs, ULONGLONG stageElapsed,
                                          SmokeClientSpeedModesState* st, SmokeClientSpeedOps* ops)
{
    if (st->stage == 3) {
        if (maxBoost != 0) {
            FailHostClientSpeedModesLocked(tick, st, ops, "m2_unexpected_remote_boost");
            return;
        }
        if (!st->sawSpeed2) {
            if (!paused && speed == 2) {
                st->sawSpeed2 = true;
                st->holdStartMs = nowMs;
                st->holdBaseTick = tick;
            } else if (stageElapsed >= 8000ULL) {
                FailHostClientSpeedModesLocked(tick, st, ops, "m2_speed2_timeout");
            }
            return;
        }
        if ((nowMs - st->holdStartMs) >= 150ULL && (tick - st->holdBaseTick) >= 3ULL) {
            st->stage = 4;
            st->sawBoost = false;
            st->stageStartMs = nowMs;
            ops->setHostMode = static_cast<int>(COOP_SPEED_FULL_EQUAL);
        }
        return;
    }
    if (st->stage == 4) {
        if (!st->sawBoost) {
            if (maxBoost == 1 && speed == 3) {
                st->sawBoost = true;
                st->holdStartMs = nowMs;
                st->holdBaseTick = tick;
            } else if (stageElapsed >= 8000ULL) {
                FailHostClientSpeedModesLocked(tick, st, ops, "m3_boost_timeout");
            }
            return;
        }
        const ULONGLONG boostHeldMs = nowMs - st->holdStartMs;
        if (boostHeldMs >= 260ULL && (maxBoost == 0 || boostHeldMs >= 2500ULL)) {
            st->stage = 5;
            st->stageStartMs = nowMs;
            st->restoreBaseTick = tick;
            ops->testHostDowngradeClear = true;
            ops->setHostMode = st->savedMode;
            ops->reqHostSpeed = 1;
        }
        return;
    }
    if (!paused && speed == 1 && maxBoost == 0 && tick > st->restoreBaseTick) {
        st->done = true;
        st->active = false;
        LogSmokeAct(tick, "CLIENT_SPEED_MODES", "HOST", "VERIFIED", "m0_reject_m1_pause_m2_2x_m3_boost");
    } else if (stageElapsed >= 5000ULL) {
        FailHostClientSpeedModesLocked(tick, st, ops, "m3_restore_1x_timeout");
    }
}

static void StepHostClientSpeedModesLocked(const SmokeSchedule& sc, bool twoStates,
                                           unsigned long long tick, bool paused, int speed,
                                           SmokeClientSpeedModesState* st, SmokeClientSpeedOps* ops)
{
    if (!st || !ops || sc.clientSpeedModes == 0ULL || st->done) return;
    if (!st->capturedInitialMode && tick >= 10ULL && tick < sc.clientSpeedModes) {
        st->savedMode = static_cast<int>(TwoStates_GetSpeedControlMode());
        st->capturedInitialMode = true;
    }
    const ULONGLONG nowMs = GetTickCount64();
    const ULONGLONG stageElapsed = nowMs - st->stageStartMs;
    const int maxBoost = LockstepNet_MaxRemoteBoost();
    if (st->stage <= 2) {
        StepHostClientSpeedEarlyLocked(sc, twoStates, tick, paused, speed, maxBoost,
                                       nowMs, stageElapsed, st, ops);
    } else {
        StepHostClientSpeedLateLocked(tick, paused, speed, maxBoost, nowMs, stageElapsed, st, ops);
    }
}

static void StepClientSpeedModesClientLocked(const SmokeSchedule& sc, bool twoStates,
                                             unsigned long long tick, bool paused, int speed,
                                             SmokeClientSpeedModesState* st, SmokeClientSpeedOps* ops)
{
    if (!st || !ops || sc.clientSpeedModes == 0ULL || st->done) return;
    const int netMode = LockstepNet_GetSpeedControlMode();
    if (!st->capturedInitialMode && tick >= 10ULL && tick < sc.clientSpeedModes) {
        st->savedMode = netMode;
        st->capturedInitialMode = true;
    }
    const ULONGLONG nowMs = GetTickCount64();

    if (st->stage == 0) {
        if (tick < sc.clientSpeedModes) return;
        if (!st->capturedInitialMode) {
            st->savedMode = twoStates ? static_cast<int>(COOP_SPEED_FULL_EQUAL)
                                      : static_cast<int>(COOP_SPEED_HOST_ONLY);
            st->capturedInitialMode = true;
        }
        if (netMode != static_cast<int>(COOP_SPEED_HOST_ONLY) || paused || speed != 1) return;
        st->active = true;
        st->stage = 1;
        st->stageStartMs = nowMs;
        ops->cliOp = SMOKE_CSM_OP_CLI_STAGE0_BLOCKED;
        LogSmokeAct(tick, "CLIENT_SPEED_MODES", "CLIENT", "SUBMITTED", "m0_m1_m2_m3");
        return;
    }

    const ULONGLONG stageElapsed = nowMs - st->stageStartMs;
    if (stageElapsed >= 10000ULL) {
        st->done = true;
        st->active = false;
        ops->cliOp = SMOKE_CSM_OP_CLI_STAGE3_RELEASE;
        LogSmokeAct(tick, "CLIENT_SPEED_MODES", "CLIENT", "FAILED", "client_stage_timeout");
        return;
    }

    if (st->stage == 1) {
        if (netMode == static_cast<int>(COOP_SPEED_CLIENT_PAUSE)) {
            st->stage = 2;
            st->observedPaused = false;
            st->clientSentUnpause = false;
            st->stageStartMs = nowMs;
            ops->cliOp = SMOKE_CSM_OP_CLI_STAGE1_PAUSE;
        }
        return;
    }

    if (st->stage == 2) {
        if (paused && !st->observedPaused) {
            st->observedPaused = true;
            st->holdStartMs = nowMs;
        }
        if (st->observedPaused && !st->clientSentUnpause && (nowMs - st->holdStartMs) >= 250ULL) {
            st->clientSentUnpause = true;
            ops->cliOp = SMOKE_CSM_OP_CLI_STAGE1_UNPAUSE;
            return;
        }
        if (st->clientSentUnpause && !paused && netMode == static_cast<int>(COOP_SPEED_CLIENT_NORMAL)) {
            st->stage = 3;
            st->stageStartMs = nowMs;
            ops->cliOp = SMOKE_CSM_OP_CLI_STAGE2_SPEED2;
        }
        return;
    }

    if (st->stage == 3) {
        if (netMode == static_cast<int>(COOP_SPEED_FULL_EQUAL)) {
            st->stage = 4;
            st->sawBoost = false;
            st->clientReleasedBoost = false;
            st->stageStartMs = nowMs;
            ops->cliOp = SMOKE_CSM_OP_CLI_STAGE3_BOOST;
        }
        return;
    }

    if (st->stage == 4) {
        if (!st->sawBoost && speed == 3) {
            st->sawBoost = true;
            st->holdStartMs = nowMs;
        }
        if (st->sawBoost && !st->clientReleasedBoost) {
            if (netMode != static_cast<int>(COOP_SPEED_FULL_EQUAL)) {
                st->clientReleasedBoost = true;
                st->stage = 5;
                st->stageStartMs = nowMs;
                st->restoreBaseTick = tick;
                return;
            }
            if ((nowMs - st->holdStartMs) >= 260ULL) {
                st->clientReleasedBoost = true;
                st->stage = 5;
                st->stageStartMs = nowMs;
                st->restoreBaseTick = tick;
                ops->cliOp = SMOKE_CSM_OP_CLI_STAGE3_RELEASE;
            }
        }
        return;
    }

    if (st->stage == 5) {
        if (!paused && speed == 1 && netMode == st->savedMode && tick > st->restoreBaseTick) {
            st->done = true;
            st->active = false;
            LogSmokeAct(tick, "CLIENT_SPEED_MODES", "CLIENT", "VERIFIED", "m0_reject_m1_pause_m2_2x_m3_boost");
        }
    }
}

static void ExecuteClientSpeedModesOps(const SmokeClientSpeedOps& ops, unsigned long long tick)
{
    const char* failReason = nullptr;
    bool failHost = false;

    if (ops.testHostDowngradeClear) {
        TwoStates_SetSpeedControlMode(COOP_SPEED_CLIENT_NORMAL);
        if (LockstepNet_MaxRemoteBoost() != 0) {
            failHost = true;
            failReason = "m3_downgrade_boost_not_cleared";
        }
    }
    if (ops.setHostMode >= 0) {
        TwoStates_SetSpeedControlMode(static_cast<CoopSpeedControlMode>(ops.setHostMode));
    }
    if (ops.reqHostSpeed >= 0) {
        Determinism_RequestSpeed(ops.reqHostSpeed);
    }

    switch (ops.cliOp) {
    case SMOKE_CSM_OP_NONE:
        break;
    case SMOKE_CSM_OP_CLI_STAGE0_BLOCKED: {
        const bool okBlock = !Determinism_ClientSubmitSpeedActionForSmoke(1, 2, 1) &&
                             !Determinism_ClientSubmitSpeedActionForSmoke(1, 0, -1) &&
                             !Determinism_ClientSubmitSpeedActionForSmoke(-1, 2, -1) &&
                             !Determinism_ClientSubmitSpeedActionForSmoke(-1, 0, 1);
        LockstepNet_SendPause(true);
        LockstepNet_SendSpeed(2);
        LockstepNet_SendSpeed(11);
        if (!okBlock) failReason = "m0_client_submit_not_blocked";
        break;
    }
    case SMOKE_CSM_OP_CLI_STAGE1_PAUSE: {
        const bool okM1 = !Determinism_ClientSubmitSpeedActionForSmoke(-1, 2, -1) &&
                          !Determinism_ClientSubmitSpeedActionForSmoke(-1, 0, 1) &&
                          Determinism_ClientSubmitSpeedActionForSmoke(1, 0, -1);
        if (!okM1) failReason = "m1_pause_or_speed2_block_failed";
        break;
    }
    case SMOKE_CSM_OP_CLI_STAGE1_UNPAUSE:
        if (!Determinism_ClientSubmitSpeedActionForSmoke(0, 0, -1)) {
            failReason = "m1_unpause_submit_failed";
        }
        break;
    case SMOKE_CSM_OP_CLI_STAGE2_SPEED2: {
        const bool okM2 = !Determinism_ClientSubmitSpeedActionForSmoke(-1, 0, 1) &&
                          Determinism_ClientSubmitSpeedActionForSmoke(-1, 2, -1);
        LockstepNet_SendSpeed(11);
        if (!okM2) failReason = "m2_speed2_or_boost_block_failed";
        break;
    }
    case SMOKE_CSM_OP_CLI_STAGE3_BOOST:
        if (!Determinism_ClientSubmitSpeedActionForSmoke(-1, 0, 1)) {
            failReason = "m3_boost_submit_failed";
        }
        break;
    case SMOKE_CSM_OP_CLI_STAGE3_RELEASE:
        (void)Determinism_ClientSubmitSpeedActionForSmoke(-1, 1, 0);
        break;
    }

    if (failReason) {
        TsmScopedCsLock lock(&s_smokeCsOnce, &s_smokeCs);
        if (!s_state.clientSpeedModes.done) {
            s_state.clientSpeedModes.done = true;
            s_state.clientSpeedModes.active = false;
            LogSmokeAct(tick, "CLIENT_SPEED_MODES", failHost ? "HOST" : "CLIENT", "FAILED", failReason);
        }
    }
}

static void DivergeMidDayTimerBeforeResync(bool isHost)
{
    if (!s_exeBase || s_state.preResyncTimerDiverged) return;
    s_state.preResyncTimerDiverged = true;
    SmokePoison_DivergePreResyncTimers(s_exeBase, isHost);
}

static void CheckMidDayTimerResetAfterResync(bool isHost, unsigned long long tick)
{
    if (!s_smokeResyncEnabled || s_state.generation < 1 || s_state.resyncTimerChecked || tick < 1ULL) return;
    s_state.resyncTimerChecked = true;
    float curTimer = -1.0f;
    const bool readOk = s_exeBase && SafeReadPod(s_exeBase + MIDDAY_PRICE_TIMER_RVA, &curTimer);
    const bool ok = readOk && curTimer >= 0.0f && curTimer <= 0.25f;
    char detail[64] = {};
    _snprintf_s(detail, sizeof(detail), _TRUNCATE, "gen%d_tick%llu_timer=%.4f",
                s_state.generation, tick, curTimer);
    LogSmokeAct(tick, "RESYNC_TIMER_RESET", isHost ? "HOST" : "CLIENT", ok ? "VERIFIED" : "FAILED", detail);
}

static void StepHostLiveResyncLocked(unsigned long long triggerTick, unsigned long long tick,
                                     bool* outRequestResync)
{
    if (outRequestResync) *outRequestResync = false;
    if (!s_smokeResyncEnabled) return;
    if (s_state.resyncPendingVerify && s_state.resyncSubmittedFromGen >= 0 &&
        s_state.generation > s_state.resyncSubmittedFromGen && tick >= 90ULL) {
        s_state.resyncPendingVerify = false;
        s_state.resyncVerified = true;
        char detail[32] = {};
        _snprintf_s(detail, sizeof(detail), _TRUNCATE, "gen%d", s_state.generation);
        LogSmokeAct(tick, "LIVE_RESYNC", "HOST", "VERIFIED", detail);
    }
    if (s_state.generation >= s_smokeResyncCount) return;
    const unsigned long long effTrigger = (s_state.generation == 0) ? triggerTick : 145ULL;
    if (effTrigger == 0) return;

    if (s_state.generation >= 1 && !s_state.world.postResyncPaidSubmitted && tick >= 100ULL) {
        SmokeWorld_SubmitPostResyncPaidSite(&s_state.world, true, 100ULL, tick);
    }
    if (s_state.generation >= 1 && !s_state.preResyncTimerDiverged && tick >= effTrigger - 5ULL) {
        DivergeMidDayTimerBeforeResync(true);
    }

    if (!s_state.resyncTriggered && tick >= effTrigger) {
        s_state.resyncTriggered = true;
        s_state.resyncPendingVerify = true;
        s_state.resyncSubmittedFromGen = s_state.generation;
        DivergeMidDayTimerBeforeResync(true);
        char detail[48] = {};
        _snprintf_s(detail, sizeof(detail), _TRUNCATE, "gen%d_tick%llu", s_state.generation, tick);
        LogSmokeAct(tick, "LIVE_RESYNC", "HOST", "SUBMITTED", detail);
        if (outRequestResync) *outRequestResync = true;
    }
}

static void EmitParityCheckpoints(const SmokeSchedule& sc, bool isHost, unsigned long long tick)
{
    if (sc.isChaos) return;
    const char* role = isHost ? "HOST" : "CLIENT";
    if (sc.isLifecycle) {
        if (s_state.generation == 0 && !s_reconnectPhaseClient && !s_state.parity.baseline && tick >= 40ULL) {
            s_state.parity.baseline = true;
            SmokeProbe_LogParity("BASELINE", role, tick);
        }
        if ((s_smokeDllProbeEnabled || s_smokeFrontlineEnabled) && sc.wantResync) {
            if (s_state.generation == 0 && !s_state.parity.preResync && sc.preResync > 0ULL && tick >= sc.preResync) {
                s_state.parity.preResync = true;
                SmokeProbe_LogParity("PRE_RESYNC", role, tick);
            } else if (s_state.generation >= 1 && !s_state.parity.postResync && tick >= 95ULL) {
                s_state.parity.postResync = true;
                SmokeProbe_LogParity("POST_RESYNC", role, tick);
            }
            return;
        }
        if ((s_state.generation >= 1 || s_reconnectPhaseClient) && !s_state.lifecyclePostChecked && tick >= 360ULL) {
            s_state.lifecyclePostChecked = true;
            SmokeProbe_LogParity("POST_RECONNECT", role, tick);
        }
        return;
    }
    if (s_state.generation == 0) {
        if (!s_state.parity.baseline && tick >= sc.baseline) {
            s_state.parity.baseline = true;
            SmokeProbe_LogParity("BASELINE", role, tick);
        }
        if (!s_state.parity.afterBlock1 && tick >= sc.afterBlock1) {
            s_state.parity.afterBlock1 = true;
            SmokeProbe_LogParity("AFTER_BLOCK1", role, tick);
        }
        if (sc.afterBlock2 > 0 && !s_state.parity.afterBlock2 && tick >= sc.afterBlock2) {
            s_state.parity.afterBlock2 = true;
            SmokeProbe_LogParity("AFTER_BLOCK2", role, tick);
        }
        if (!s_state.parity.afterBlock3 && tick >= sc.afterBlock3) {
            s_state.parity.afterBlock3 = true;
            SmokeProbe_LogParity("AFTER_BLOCK3", role, tick);
        }
        if (!s_state.parity.afterBlock4 && tick >= sc.afterBlock4) {
            s_state.parity.afterBlock4 = true;
            SmokeProbe_LogParity("AFTER_BLOCK4", role, tick);
        }
        if (sc.afterBurst > 0 && !s_state.parity.afterBurst && tick >= sc.afterBurst) {
            s_state.parity.afterBurst = true;
            SmokeProbe_LogParity("AFTER_BURST", role, tick);
        }
        if (sc.postAutoConn > 0 && !s_state.parity.postAutoConn && tick >= sc.postAutoConn) {
            s_state.parity.postAutoConn = true;
            SmokeProbe_LogParity("POST_AUTOCONN", role, tick);
        }
        if (sc.afterAutoConn > 0 && !s_state.parity.afterAutoConn && tick >= sc.afterAutoConn) {
            s_state.parity.afterAutoConn = true;
            SmokeProbe_LogParity("AFTER_AUTOCONN", role, tick);
        }
        if (sc.wantResync && !s_state.parity.preResync && tick >= sc.preResync) {
            s_state.parity.preResync = true;
            SmokeProbe_LogParity("PRE_RESYNC", role, tick);
        }
    } else if (!s_state.parity.postResync && tick >= 90ULL) {
        s_state.parity.postResync = true;
        if (s_state.generation == 1) {
            SmokeProbe_LogParity("POST_RESYNC", role, tick);
        } else {
            char tag[32] = {};
            _snprintf_s(tag, sizeof(tag), _TRUNCATE, "POST_RESYNC_G%d", s_state.generation);
            SmokeProbe_LogParity(tag, role, tick);
        }
    }
}

static void TickLifecycleScenario(bool isHost, unsigned long long tick)
{
    if (!s_state.discoveryLogged && tick >= 35ULL) {
        s_state.discoveryLogged = true;
        LogSmokeDiscovery(isHost ? "HOST" : "CLIENT");
    }
    if (s_state.generation == 0 && !s_reconnectPhaseClient) {
        SmokeWorld_TickPostLoadTransitionParity(&s_state.world, isHost, 40ULL, tick);
        SmokeWorld_TickAchievementsEligibilityProbe(&s_state.world, isHost, 44ULL, tick);
        if (isHost && !s_smokeFrontlineEnabled && !s_state.lifecycleSitePlaced && tick >= 50ULL) {
            s_state.lifecycleSitePlaced = true;
            SmokeWorld_SubmitPostResyncPaidSite(&s_state.world, true, 50ULL, tick);
        }
        if (!s_smokeDllProbeEnabled && !s_smokeFrontlineEnabled &&
            !s_state.lifecyclePrePoisoned && tick >= 215ULL && tick < 235ULL) {
            s_state.lifecyclePrePoisoned = true;
            SmokePoison_DivergePreResyncTimers(s_exeBase, isHost);
        }
        if (isHost && !s_state.lifecycleReconnTickEmitted && tick >= 220ULL) {
            s_state.lifecycleReconnTickEmitted = true;
            DiagLog_Printf("SMOKE", "[SMOKE_TICK] tick=%llu", tick);
        }
    }
    if (!isHost && s_reconnectPhaseClient && !s_state.resyncTimerChecked && tick >= 1ULL) {
        s_state.resyncTimerChecked = true;
        float curTimer = -1.0f;
        const bool ok = s_exeBase && SafeReadPod(s_exeBase + MIDDAY_PRICE_TIMER_RVA, &curTimer) &&
                        curTimer >= 0.0f && curTimer <= 0.25f;
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "reconn_tick%llu_timer=%.4f", tick, curTimer);
        LogSmokeAct(tick, "RESYNC_TIMER_RESET", "CLIENT", ok ? "VERIFIED" : "FAILED", det);
    }
}

static bool ReadCoopProbeSnapshotLive(CoopProbeDiagSnapshot* outSnap)
{
    if (!outSnap) return false;
    memset(outSnap, 0, sizeof(*outSnap));
    outSnap->structSize = static_cast<unsigned>(sizeof(*outSnap));
    HMODULE hCoop = GetModuleHandleA("coop_probe.dll");
    if (!hCoop) return false;
    const auto getSnap = reinterpret_cast<CoopProbeGetDiagSnapshotFn>(
        GetProcAddress(hCoop, "CoopProbe_GetDiagSnapshot"));
    return getSnap && (getSnap(outSnap) != 0);
}

static bool TriggerCoopProbeCommandLive(unsigned short cmdId, int delta, unsigned tag, const TsmCoopCmdMeta* meta)
{
    HMODULE hCoop = GetModuleHandleA("coop_probe.dll");
    if (!hCoop) return false;
    const auto trig = reinterpret_cast<CoopProbeTriggerCommandFn>(
        GetProcAddress(hCoop, "CoopProbe_TriggerCommand"));
    return trig && (trig(cmdId, delta, tag, meta) != 0);
}

static bool VerifyClientBlackboxRollbackLive(bool captureBaseline, int* outRawRolledBack,
                                             unsigned long long* outHookDelta)
{
    if (outRawRolledBack) *outRawRolledBack = 0;
    if (outHookDelta) *outHookDelta = 999999ULL;
    HMODULE hBb = GetModuleHandleA("blackbox_probe.dll");
    if (!hBb || !s_exeBase) return false;
    const auto getBb = reinterpret_cast<BlackboxProbeGetDiagSnapshotFn>(
        GetProcAddress(hBb, "BlackboxProbe_GetDiagSnapshot"));
    if (!getBb) return false;
    BlackboxProbeDiagSnapshot bb = {};
    bb.structSize = static_cast<unsigned>(sizeof(bb));
    if (!getBb(&bb) || bb.inlineHookInstalled != 1 || bb.rawPatchApplied != 1) return false;

    if (captureBaseline || !s_state.dllProbe.bbBaselineCaptured) {
        s_state.dllProbe.bbHookCallsBaseline = bb.inlineHookCalls;
        s_state.dllProbe.bbBaselineCaptured = true;
    }
    const unsigned long long hookDelta = (bb.inlineHookCalls >= s_state.dllProbe.bbHookCallsBaseline)
        ? (bb.inlineHookCalls - s_state.dllProbe.bbHookCallsBaseline) : 999999ULL;
    if (outHookDelta) *outHookDelta = hookDelta;

    unsigned char padBytes[BLACKBOX_PROBE_RAW_PATCH_LEN] = {};
    if (!SafeMemcpyPod(padBytes, s_exeBase + BLACKBOX_PROBE_RAW_PATCH_RVA, sizeof(padBytes))) {
        return false;
    }
    bool allCleanCc = true;
    for (unsigned i = 0u; i < BLACKBOX_PROBE_RAW_PATCH_LEN; ++i) {
        if (padBytes[i] != 0xCCu) {
            allCleanCc = false;
            break;
        }
    }
    if (outRawRolledBack) *outRawRolledBack = allCleanCc ? 1 : 0;
    return allCleanCc && (hookDelta == 0ULL);
}

static void TickDllPluginSyncProbeGen0Locked(bool isHost, unsigned long long tick)
{
    const char* role = isHost ? "HOST" : "CLIENT";
    if (!isHost && !s_state.dllProbe.bbBaselineCaptured && tick >= 42ULL) {
        int rawOk = 0;
        unsigned long long delta = 0ULL;
        (void)VerifyClientBlackboxRollbackLive(true, &rawOk, &delta);
    }
    if (!s_state.dllProbe.gen0CmdSubmitted && tick >= (isHost ? 55ULL : 65ULL)) {
        s_state.dllProbe.gen0CmdSubmitted = true;
        TsmCoopCmdMeta hostOnlyMeta = { 0.0f, 0.0f, 0.0, 0.0, TSM_COOP_CMD_HOST_ONLY };
        bool sent = false;
        if (isHost) {
            sent = TriggerCoopProbeCommandLive(COOP_PROBE_CMD_SANDBOX_ACCUMULATE, 500, 101u, &hostOnlyMeta);
        } else {
            (void)TriggerCoopProbeCommandLive(COOP_PROBE_CMD_ACCUMULATE, 999999, 102u, &hostOnlyMeta);
            sent = TriggerCoopProbeCommandLive(COOP_PROBE_CMD_SANDBOX_ACCUMULATE, 333, 103u, nullptr);
        }
        if (!sent) {
            s_state.dllProbe.failed = true;
            LogSmokeAct(tick, "DLL_MOD_COOP_AUTO_SYNC", role, "FAILED", "trigger_cmd_gen0_failed");
            return;
        }
        LogSmokeAct(tick, "DLL_MOD_COOP_AUTO_SYNC", role, "SUBMITTED", isHost ? "host_cmd_500" : "client_cmd_333");
    }
    if (!s_state.dllProbe.gen0PreVerified && !s_state.dllProbe.failed && tick >= 110ULL) {
        s_state.dllProbe.gen0PreVerified = true;
        CoopProbeDiagSnapshot snap = {};
        const bool snapOk = ReadCoopProbeSnapshotLive(&snap);
        const bool iniAll77 = snapOk &&
            (snap.iniHostConfigVal == 77) && (snap.iniCreateFileAVal == 77) &&
            (snap.iniCreateFileWVal == 77) && (snap.iniFopenVal == 77) &&
            (snap.iniAbsCreateFileAVal == 77) && (snap.iniProfileApiVal == 77);
        const bool hooksOk = snapOk &&
            (snap.coopServiceFound == 1) && (snap.coopRegistered == 1) &&
            (snap.simStepHookInstalled == 1) && (snap.bldStepHookInstalled == 1) &&
            (snap.totalSharedHookCalls >= 1000ULL);
        const bool cmdsOk = snapOk && (snap.appliedCmdCount == 2u) && (snap.currentHash != 0ULL);
        int bbRawOk = isHost ? 1 : 0;
        unsigned long long bbHookDelta = 0ULL;
        const bool bbOk = isHost ? true : VerifyClientBlackboxRollbackLive(false, &bbRawOk, &bbHookDelta);
        const bool ok = iniAll77 && hooksOk && cmdsOk && bbOk;

        s_state.dllProbe.preResyncStateCaptured = snapOk;
        s_state.dllProbe.preResyncAccum = snap.accumulator;
        s_state.dllProbe.preResyncHash = snap.currentHash;
        DiagLog_Printf("SMOKE",
                       "[SMOKE_DLL_SYNC] phase=PRE_RESYNC role=%s sharedHooks=%llu simHooks=%llu bldHooks=%llu "
                       "mult=%d/%d/%d/%d cmds=%u loadCalls=%u saveCalls=%u accum=0x%016llX hash=0x%016llX "
                       "bbRawRolledBack=%d bbHookDelta=%llu ok=%d",
                       role, snap.totalSharedHookCalls, snap.simStepHookCalls, snap.bldStepHookCalls,
                       snap.iniHostConfigVal, snap.iniCreateFileAVal, snap.iniFopenVal, snap.iniProfileApiVal,
                       snap.appliedCmdCount, snap.loadStateCalls, snap.saveStateCalls,
                       snap.accumulator, snap.currentHash, bbRawOk, bbHookDelta, ok ? 1 : 0);
        if (!ok) {
            s_state.dllProbe.failed = true;
            LogSmokeAct(tick, "DLL_MOD_COOP_AUTO_SYNC", role, "FAILED", "pre_resync_probe_mismatch");
        }
    }
}

static void TickDllPluginSyncProbeGen1Locked(bool isHost, unsigned long long tick)
{
    const char* role = isHost ? "HOST" : "CLIENT";
    if (!s_state.dllProbe.gen1LoadChecked && !s_state.dllProbe.failed && tick >= 45ULL) {
        s_state.dllProbe.gen1LoadChecked = true;
        CoopProbeDiagSnapshot loaded = {};
        const bool snapOk = ReadCoopProbeSnapshotLive(&loaded);
        s_state.dllProbe.gen1LoadedMatchesPre = snapOk && s_state.dllProbe.preResyncStateCaptured &&
            (loaded.loadStateCalls >= 1u) &&
            (loaded.appliedCmdCount == 2u) &&
            (loaded.accumulator == s_state.dllProbe.preResyncAccum);
        if (isHost) {
            (void)TriggerCoopProbeCommandLive(COOP_PROBE_CMD_SANDBOX_ACCUMULATE, 777, 204u, nullptr);
        }
    }
    if (!s_state.dllProbe.gen1FinalVerified && !s_state.dllProbe.failed && tick >= 85ULL) {
        s_state.dllProbe.gen1FinalVerified = true;
        CoopProbeDiagSnapshot snap = {};
        const bool snapOk = ReadCoopProbeSnapshotLive(&snap);
        const bool iniOk = snapOk && (snap.iniHostConfigVal == 77) && (snap.iniCreateFileAVal == 77) &&
                           (snap.iniProfileApiVal == 77);
        int bbRawOk = isHost ? 1 : 0;
        unsigned long long bbHookDelta = 0ULL;
        const bool bbOk = isHost ? true : VerifyClientBlackboxRollbackLive(false, &bbRawOk, &bbHookDelta);
        const bool ok = snapOk && iniOk && bbOk &&
            s_state.dllProbe.gen1LoadedMatchesPre &&
            (snap.appliedCmdCount == 3u) &&
            (snap.totalSharedHookCalls >= 1000ULL) &&
            (snap.hashStateCalls >= 1u) &&
            (!isHost || snap.saveStateCalls >= 1u);
        DiagLog_Printf("SMOKE",
                       "[SMOKE_DLL_SYNC] phase=POST_RESYNC role=%s sharedHooks=%llu simHooks=%llu bldHooks=%llu "
                       "mult=%d/%d/%d/%d cmds=%u loadCalls=%u saveCalls=%u accum=0x%016llX hash=0x%016llX "
                       "bbRawRolledBack=%d bbHookDelta=%llu ok=%d",
                       role, snap.totalSharedHookCalls, snap.simStepHookCalls, snap.bldStepHookCalls,
                       snap.iniHostConfigVal, snap.iniCreateFileAVal, snap.iniFopenVal, snap.iniProfileApiVal,
                       snap.appliedCmdCount, snap.loadStateCalls, snap.saveStateCalls,
                       snap.accumulator, snap.currentHash, bbRawOk, bbHookDelta, ok ? 1 : 0);
        char det[128] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE,
                    "hooks=%llu,mult=%d,cmds=%u,load=%u,bbRaw=%d,bbDelta=%llu",
                    snap.totalSharedHookCalls, snap.iniCreateFileAVal, snap.appliedCmdCount,
                    snap.loadStateCalls, bbRawOk, bbHookDelta);
        LogSmokeAct(tick, "DLL_MOD_COOP_AUTO_SYNC", role, ok ? "VERIFIED" : "FAILED", det);
    }
}

static bool EmitFrontlineCatalogReport(const char* phase, const char* role, int minLiveFlBlds, int minLiveFlVehs,
                                       SmokeFrontlineCatalogSnapshot* outSnap)
{
    SmokeFrontlineCatalogSnapshot snap = {};
    const bool readOk = SmokeProbe_InspectFrontlineCatalog(&snap);
    const bool ok = readOk &&
        (snap.resDllLoaded == 1) && (snap.flDllLoaded == 1) &&
        (snap.totalResources >= 65) && (snap.flResourcesFound == 4) &&
        (snap.minFlResourceIdx >= 51) && (snap.flResourcesPriced == 4) &&
        (snap.defenceMenuCount >= 10) && (snap.factoryMenuCount >= 5) &&
        (snap.flVehTypeCount >= 10) && (snap.flVehAllowedCount == snap.flVehTypeCount) &&
        (snap.sessionIniPriceReport == 1) &&
        (snap.liveFlBldCount >= minLiveFlBlds) &&
        (snap.liveFlVehCount >= minLiveFlVehs);
    DiagLog_Printf("SMOKE",
                   "[SMOKE_FRONTLINE] phase=%s role=%s resDll=%d flDll=%d nRes=%d flRes=%d minFlIdx=%d "
                   "priced=%d defMenu=%d facMenu=%d flVehTypes=%d flVehAllowed=%d "
                   "liveFlBlds=%d liveFlVehs=%d iniPriceRep=%d ok=%d",
                   phase, role, snap.resDllLoaded, snap.flDllLoaded,
                   snap.totalResources, snap.flResourcesFound, snap.minFlResourceIdx,
                   snap.flResourcesPriced, snap.defenceMenuCount, snap.factoryMenuCount,
                   snap.flVehTypeCount, snap.flVehAllowedCount,
                   snap.liveFlBldCount, snap.liveFlVehCount, snap.sessionIniPriceReport, ok ? 1 : 0);
    if (outSnap) *outSnap = snap;
    return ok;
}

static void StepFrontlineBuyMilitaryVehicleLocked(unsigned long long tick)
{
    if (s_state.frontline.buyPhase == SMOKE_DONE) return;
    if (s_state.frontline.buyPhase == SMOKE_PENDING && tick >= 145ULL) {
        if (s_state.frontline.buySubmitTick != 0ULL && tick < s_state.frontline.buySubmitTick + 10ULL) {
            return;
        }
        SmokeFrontlineCatalogSnapshot pre = {};
        (void)SmokeProbe_InspectFrontlineCatalog(&pre);
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        s_state.frontline.beforeFlVeh = pre.liveFlVehCount;
        s_state.frontline.beforeAllVeh = sum.vehicles;

        unsigned typeIdx = 0u;
        char script[64] = {};
        double priceRub = 0.0;
        char diag[128] = {};
        const float* prefDepot = s_state.world.hasHostDepot ? s_state.world.hostDepotPos : nullptr;
        if (SmokeProbe_SubmitFrontlineVehiclePurchase(1, prefDepot, &typeIdx, script, sizeof(script),
                                                      &priceRub, diag, sizeof(diag))) {
            s_state.frontline.buySubmitTick = tick;
            s_state.frontline.buyPhase = SMOKE_SUBMITTED;
            char det[160] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "type=%u,script=%s,rub=%.0f", typeIdx, script, priceRub);
            LogSmokeAct(tick, "FRONTLINE_BUY_FL_VEHICLE", "HOST", "SUBMITTED", det);
        } else if (tick < 330ULL) {
            s_state.frontline.buySubmitTick = tick;
        } else {
            s_state.frontline.buyPhase = SMOKE_DONE;
            LogSmokeAct(tick, "FRONTLINE_BUY_FL_VEHICLE", "HOST", "FAILED",
                        diag[0] ? diag : "submit_fl_purchase_failed");
        }
        return;
    }
    if (s_state.frontline.buyPhase == SMOKE_SUBMITTED) {
        SmokeFrontlineCatalogSnapshot cur = {};
        (void)SmokeProbe_InspectFrontlineCatalog(&cur);
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        const bool flGrew = (cur.liveFlVehCount > s_state.frontline.beforeFlVeh) &&
                            (sum.vehicles > s_state.frontline.beforeAllVeh);
        const bool timedOut = (tick >= s_state.frontline.buySubmitTick + 30ULL);
        if (!flGrew && !timedOut) return;
        s_state.frontline.buyPhase = SMOKE_DONE;
        char det[128] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "flVeh=%d->%d,allVeh=%d->%d",
                    s_state.frontline.beforeFlVeh, cur.liveFlVehCount,
                    s_state.frontline.beforeAllVeh, sum.vehicles);
        LogSmokeAct(tick, "FRONTLINE_BUY_FL_VEHICLE", "HOST", flGrew ? "VERIFIED" : "FAILED", det);
    }
}

static void TickFrontlineProbeGen0Locked(bool isHost, bool twoStates, unsigned long long tick)
{
    const char* role = isHost ? "HOST" : "CLIENT";
    if (!s_state.frontline.catalogVerified && tick >= 36ULL) {
        s_state.frontline.catalogVerified = true;
        SmokeFrontlineCatalogSnapshot snap = {};
        const bool ok = EmitFrontlineCatalogReport("CATALOG", role, 0, 0, &snap);
        char det[128] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE,
                    "nRes=%d,flRes=%d,def=%d,fac=%d,flVeh=%d,iniRep=%d",
                    snap.totalResources, snap.flResourcesFound,
                    snap.defenceMenuCount, snap.factoryMenuCount,
                    snap.flVehTypeCount, snap.sessionIniPriceReport);
        LogSmokeAct(tick, "FRONTLINE_CATALOG_PARITY", role, ok ? "VERIFIED" : "FAILED", det);
    }
    SmokeWorld_TickFrontlinePlacements(&s_state.world, isHost, twoStates, tick);
    if (isHost) {
        StepFrontlineBuyMilitaryVehicleLocked(tick);
    }
    if (!s_state.frontline.preResyncLogged && tick >= 365ULL) {
        s_state.frontline.preResyncLogged = true;
        (void)EmitFrontlineCatalogReport("PRE_RESYNC", role, 2, 1, nullptr);
    }
}

static void TickFrontlineProbeGen1Locked(bool isHost, unsigned long long tick)
{
    const char* role = isHost ? "HOST" : "CLIENT";
    if (!s_state.frontline.postResyncVerified && tick >= 80ULL) {
        s_state.frontline.postResyncVerified = true;
        SmokeFrontlineCatalogSnapshot snap = {};
        const bool ok = EmitFrontlineCatalogReport("POST_RESYNC", role, 2, 1, &snap);
        char det[128] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE,
                    "nRes=%d,flRes=%d,liveFlBlds=%d,liveFlVehs=%d,iniRep=%d",
                    snap.totalResources, snap.flResourcesFound,
                    snap.liveFlBldCount, snap.liveFlVehCount, snap.sessionIniPriceReport);
        LogSmokeAct(tick, "FRONTLINE_POST_RESYNC_PARITY", role, ok ? "VERIFIED" : "FAILED", det);
    }
}

static void StepClientToolcoAndAutoSearch(const SmokeSchedule& sc, bool isHost, unsigned long long tick)
{
    if (isHost || !s_exeBase) return;
    const BYTE* autoSearchPtr = s_exeBase + WORLD_RVA + WORLD_AUTO_SEARCH_OFFICES_OFFSET;
    BYTE* autoSearchMutPtr = const_cast<BYTE*>(autoSearchPtr);

    if (sc.isFull && sc.wantResync) {
        if (s_state.generation == 0 && !s_state.clientToolcoArmed && tick >= 900ULL) {
            s_state.clientToolcoArmed = true;
            (void)SafeReadPod(autoSearchPtr, &s_state.clientAutoSearchOrig);
            const BYTE one = 1u;
            (void)SafeWritePod(autoSearchMutPtr, one);
            std::vector<uint8_t> liveBytes;
            size_t offices = 0;
            if (SaveSync_SerializeLiveToolco(s_exeBase, &liveBytes, &offices) &&
                !liveBytes.empty() && liveBytes.size() <= sizeof(s_state.clientToolcoBytes)) {
                memcpy(s_state.clientToolcoBytes, liveBytes.data(), liveBytes.size());
                s_state.clientToolcoBytesLen = liveBytes.size();
                s_state.clientToolcoOfficesBefore = offices;
            }
            DiagLog_Printf("SMOKE",
                           "[SMOKE_TOOLCO] role=CLIENT phase=arm gen=0 groups=%u offices=%zu bytes=%zu autoSearch=%u->1",
                           s_state.clientToolcoBytesLen > 0u ? static_cast<unsigned>(s_state.clientToolcoBytes[0]) : 0u,
                           s_state.clientToolcoOfficesBefore, s_state.clientToolcoBytesLen,
                           static_cast<unsigned>(s_state.clientAutoSearchOrig));
        } else if (s_state.generation >= 1 && s_state.clientToolcoArmed && !s_state.clientToolcoVerified && tick >= 20ULL) {
            s_state.clientToolcoVerified = true;
            BYTE autoSearchAfter = 0u;
            (void)SafeReadPod(autoSearchPtr, &autoSearchAfter);
            std::vector<uint8_t> afterBytes;
            size_t afterOffices = 0;
            const bool serOk = SaveSync_SerializeLiveToolco(s_exeBase, &afterBytes, &afterOffices);
            const bool bytesMatch = serOk && (s_state.clientToolcoBytesLen > 0u) &&
                                    (afterBytes.size() == s_state.clientToolcoBytesLen) &&
                                    (memcmp(afterBytes.data(), s_state.clientToolcoBytes, afterBytes.size()) == 0);
            const bool ok = (autoSearchAfter == 1u) && bytesMatch && !afterBytes.empty() && (afterBytes[0] >= 1u);
            const unsigned groups = !afterBytes.empty() ? static_cast<unsigned>(afterBytes[0]) : 0u;
            DiagLog_Printf("SMOKE",
                           "[SMOKE_TOOLCO] role=CLIENT phase=resync gen=%d groups=%u offices=%zu bytes=%zu autoSearch=1->%u ok=%d",
                           s_state.generation, groups, afterOffices, afterBytes.size(),
                           static_cast<unsigned>(autoSearchAfter), ok ? 1 : 0);
            char det[96] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "phase=resync,groups=%u,offices=%zu,bytes=%zu,autoSearch=%u",
                        groups, afterOffices, afterBytes.size(), static_cast<unsigned>(autoSearchAfter));
            LogSmokeAct(tick, "CLIENT_TOOLCO_AND_AUTOSEARCH", "CLIENT", ok ? "VERIFIED" : "FAILED", det);
        }
        return;
    }

    if (sc.isLifecycle) {
        if (s_state.generation == 0 && !s_reconnectPhaseClient && !s_state.clientToolcoArmed && tick >= 120ULL) {
            s_state.clientToolcoArmed = true;
            std::vector<uint8_t> liveBytes;
            size_t offices = 0;
            const bool serOk = SaveSync_SerializeLiveToolco(s_exeBase, &liveBytes, &offices);
            const unsigned groups = (serOk && !liveBytes.empty()) ? static_cast<unsigned>(liveBytes[0]) : 0u;
            DiagLog_Printf("SMOKE",
                           "[SMOKE_TOOLCO] role=CLIENT phase=pre_reconnect gen=0 groups=%u offices=%zu bytes=%zu ok=%d",
                           groups, offices, liveBytes.size(), (serOk && groups >= 1u) ? 1 : 0);
        } else if (s_reconnectPhaseClient && !s_state.clientToolcoVerified && tick >= 20ULL) {
            s_state.clientToolcoVerified = true;
            std::vector<uint8_t> afterBytes;
            size_t afterOffices = 0;
            const bool serOk = SaveSync_SerializeLiveToolco(s_exeBase, &afterBytes, &afterOffices);
            const unsigned groups = (serOk && !afterBytes.empty()) ? static_cast<unsigned>(afterBytes[0]) : 0u;
            const bool ok = serOk && (groups >= 1u) && (afterBytes.size() >= 5u);
            DiagLog_Printf("SMOKE",
                           "[SMOKE_TOOLCO] role=CLIENT phase=reconnect gen=%d groups=%u offices=%zu bytes=%zu ok=%d",
                           s_state.generation, groups, afterOffices, afterBytes.size(), ok ? 1 : 0);
            char det[96] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "phase=reconnect,groups=%u,offices=%zu,bytes=%zu",
                        groups, afterOffices, afterBytes.size());
            LogSmokeAct(tick, "CLIENT_TOOLCO_AND_AUTOSEARCH", "CLIENT", ok ? "VERIFIED" : "FAILED", det);
        }
    }
}

static void StepHostNormalizeSaveRulesForActions(const SmokeSchedule& sc, unsigned long long tick)
{
    if ((!sc.isFull && !sc.isOneState) || !s_exeBase) return;
    if (!s_state.actionRulesChecked && tick >= 58ULL) {
        s_state.actionRulesChecked = true;
        int curDemol = 0;
        unsigned char curReal = 0u;
        const BYTE* world = s_exeBase + WORLD_RVA;
        if (SafeReadPod(reinterpret_cast<const int*>(world + 0x5E0u), &curDemol) &&
            SafeReadPod(world + 0x1450Au, &curReal) &&
            (curDemol != 0 || curReal != 0u) &&
            Commands_SubmitSmokeActionModeRules(0, 0u, &s_state.origDemolRule, &s_state.origRealisticByte)) {
            s_state.actionRulesModified = true;
        }
    }
    if (s_state.actionRulesModified && !s_state.actionRulesRestored &&
        sc.wantResync && sc.liveResync > 20ULL && tick >= sc.liveResync - 20ULL) {
        s_state.actionRulesRestored = true;
        (void)Commands_SubmitSmokeActionModeRules(s_state.origDemolRule, s_state.origRealisticByte,
                                                  nullptr, nullptr);
    }
}

static void TickHostGen0ScenariosLocked(const SmokeSchedule& sc, bool twoStates, unsigned long long tick)
{
    StepHostNormalizeSaveRulesForActions(sc, tick);
    const float* hostDep = s_state.world.hasHostDepot ? s_state.world.hostDepotPos : nullptr;
    StepBuyVehicle("HOST", "BUY_VEHICLE_HOST", 1, hostDep, sc.buyHost, tick,
                   &s_state.hostVeh, &s_state.lastBoughtHostVeh);
    StepVehActionsHost(sc.vehActions, tick, s_state.lastBoughtHostVeh, &s_state.vehActions);
    StepAutoReplaceHost(sc.autoReplace, tick, &s_state.autoReplace);
    StepBorderStopHost(sc.borderStop, tick, s_state.lastBoughtHostVeh, &s_state.borderStop);
    StepLineCreateDelete(sc.lineOp, tick, &s_state.lineOp);
    StepSellVehicleHost(sc.vehSell, tick, &s_state.lastBoughtHostVeh, &s_state.vehSell);
    StepBuildingWorkerSetting(sc.bldSetting, tick, &s_state.bldSetting);
    StepInviteCitizens("HOST", "INVITE_CITIZENS_HOST", 1, sc.inviteHost, tick, &s_state.hostCit);
    if (twoStates) {
        StepStateTransferBoth(sc.stateTransfer, tick, sc.isFull, &s_state.hostTransfer);
        StepBankLoan("HOST", "BANK_LOAN_HOST_RUB", 1, false, 100000.0,
                     sc.bankLoanHost, tick, &s_state.hostLoan);
        StepConcurrentResearch("HOST", "CONCURRENT_RESEARCH_HOST", 1,
                               sc.researchBoth, tick, &s_state.hostResearch);
    }
    StepHostCityRename(sc.cityRename, tick, &s_state.hostRename, &s_state.hostRenameRestore);
    if (sc.demolishClean > 0ULL) {
        SmokeWorld_TickDemolishCleanup(&s_state.world, true, sc.demolishClean, tick);
    }
    if (sc.wantResync && sc.liveResync > 30ULL) {
        SmokeWorld_SubmitPostResyncPaidSite(&s_state.world, true, sc.liveResync - 30ULL, tick);
    }
    if (sc.measToolArm > 0ULL) {
        SmokeWorld_TickMeasurementToolIsolation(&s_state.world, true, sc.measToolArm, sc.measToolRestore, tick);
    }
    if (sc.f1Arm > 0ULL) {
        SmokeWorld_TickF1WireframeGridSnap(s_state.generation, true, sc.f1Arm, sc.f1Restore, tick);
    }
    if (sc.coResComplete > 0ULL) {
        SmokeWorld_TickCoResidentialAutoMoveInComplete(s_state.generation, true, sc.coResComplete, tick);
    }
    if (sc.coResB00 > 0ULL) {
        SmokeWorld_TickCoResidentialGetCitizens(s_state.generation, true, sc.coResB00, tick);
        SmokeWorld_TickConstrGuards(s_state.generation, true, s_state.world.hasHostRes,
                                    s_state.world.hostResPos, s_state.world.hostResCat, tick);
    }
    if (sc.demolRulePrep > 0ULL) {
        SmokeWorld_TickRealisticDemolRulePrep(s_state.generation, true, sc.demolRulePrep, tick);
    }
}

static bool DoesWindowOverlapParityCheckpoint(const SmokeSchedule& sc,
                                              unsigned long long startTick,
                                              unsigned long long endTick)
{
    const unsigned long long checkpoints[] = {
        sc.baseline, sc.afterBlock1, sc.afterBlock2, sc.afterBlock3,
        sc.afterBlock4, sc.afterBurst, sc.postAutoConn, sc.afterAutoConn,
        sc.wantResync ? sc.preResync : 0ULL
    };
    for (size_t i = 0; i < sizeof(checkpoints) / sizeof(checkpoints[0]); ++i) {
        const unsigned long long cp = checkpoints[i];
        if (cp > 0ULL && cp >= startTick && cp <= endTick) {
            return true;
        }
    }
    return false;
}

static void StepSoftSyncActivePathCatchup(const SmokeSchedule& sc,
                                          unsigned long long submitTick, unsigned long long retryTick,
                                          unsigned long long verifyOffset, unsigned long long tick,
                                          SmokeSoftSyncStep* st)
{
    if (submitTick == 0ULL || verifyOffset == 0ULL || !st || st->phase == SMOKE_DONE) return;
    if (st->phase == SMOKE_PENDING) {
        if (tick < submitTick) return;
        const bool overlapsParity = (retryTick > 0ULL) &&
            DoesWindowOverlapParityCheckpoint(sc, tick, tick + verifyOffset + 4ULL);
        const bool inWindow = (retryTick == 0ULL)
            ? (tick == submitTick)
            : (!overlapsParity && ((tick + 1ULL) % 60ULL == 0ULL) && tick >= submitTick && tick <= retryTick);
        const bool lastChance = (retryTick == 0ULL) || (tick >= retryTick);
        if (!inWindow) {
            if (lastChance) {
                st->phase = SMOKE_DONE;
                LogSmokeAct(tick, "SOFTSYNC_ACTIVE_PATH_CATCHUP", "CLIENT", "FAILED", "no_moving_active_path_veh");
            }
            return;
        }
        const float minBldDist = (tick > submitTick) ? 15.0f : 40.0f;
        unsigned long long vehPtr = 0ULL;
        unsigned vehId = 0u;
        float minDist = 0.0f;
        int vehCat = -1;
        float vehSpeed = 0.0f;
        bool found = SmokeProbe_FindMovingActivePathVehicle(minBldDist, &vehPtr, &vehId, &minDist, &vehCat, &vehSpeed);
        if (!found && retryTick == 0ULL) {
            found = SmokeProbe_FindMovingActivePathVehicle(15.0f, &vehPtr, &vehId, &minDist, &vehCat, &vehSpeed);
        }
        if (!found) {
            if (lastChance) {
                st->phase = SMOKE_DONE;
                LogSmokeAct(tick, "SOFTSYNC_ACTIVE_PATH_CATCHUP", "CLIENT", "FAILED", "no_moving_active_path_veh");
            }
            return;
        }
        VehicleSoftSync_GetDiagStats(&st->before);
        VehicleSoftSync_TranslateWithChildrenForTest(
            reinterpret_cast<BYTE*>(static_cast<uintptr_t>(vehPtr)), 72.0f, 0.0f, 0.0f, false);
        st->isRoadVeh = (vehCat != 3 && vehCat != 4 && vehCat != 5 &&
                         vehCat != 6 && vehCat != 7 && vehCat != 8 && vehCat != 9);
        st->vehPtr = vehPtr;
        st->vehId = vehId;
        st->submitTick = tick;
        st->phase = SMOKE_SUBMITTED;
        char det[128] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "vehId=%u,cat=%d,speed=%.1f,dx=72.0,minBld=%.1f",
                    vehId, vehCat, static_cast<double>(vehSpeed), static_cast<double>(minDist));
        LogSmokeAct(tick, "SOFTSYNC_ACTIVE_PATH_CATCHUP", "CLIENT", "SUBMITTED", det);
        return;
    }
    if (st->phase == SMOKE_SUBMITTED && tick >= st->submitTick + verifyOffset) {
        VehicleSoftSyncDiagStats after = {};
        VehicleSoftSync_GetDiagStats(&after);
        const unsigned long long dCatchups = (after.activePathCatchups >= st->before.activePathCatchups)
            ? (after.activePathCatchups - st->before.activePathCatchups) : 0ULL;
        const unsigned long long dBlended = (after.posBlended >= st->before.posBlended)
            ? (after.posBlended - st->before.posBlended) : 0ULL;
        const unsigned long long dSnapped = (after.posSnapped >= st->before.posSnapped)
            ? (after.posSnapped - st->before.posSnapped) : 0ULL;
        const bool healedViaBlend = (dCatchups >= 1ULL) && (dBlended >= 2ULL) && (dSnapped == 0ULL);
        const bool healedViaRoadReset = st->isRoadVeh && (dSnapped >= 1ULL);
        const bool ok = (healedViaBlend || healedViaRoadReset) &&
                        (after.allTimeMaxDriftM >= 50.0f) && (after.lastPostSyncMaxDriftM < 5.0f);
        st->phase = SMOKE_DONE;
        char det[144] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE,
                    "vehId=%u,catchups=+%llu,blended=+%llu,snapped=+%llu,peakM=%.1f,lastM=%.2f,postM=%.2f",
                    st->vehId, dCatchups, dBlended, dSnapped,
                    static_cast<double>(after.allTimeMaxDriftM),
                    static_cast<double>(after.lastMaxDriftM),
                    static_cast<double>(after.lastPostSyncMaxDriftM));
        LogSmokeAct(tick, "SOFTSYNC_ACTIVE_PATH_CATCHUP", "CLIENT", ok ? "VERIFIED" : "FAILED", det);
    }
}

static void TickClientGen0ScenariosLocked(const SmokeSchedule& sc, bool twoStates, unsigned long long tick)
{
    const float* cliDep = s_state.world.hasClientDepot ? s_state.world.clientDepotPos : nullptr;
    StepBuyVehicle("CLIENT", "BUY_VEHICLE_CLIENT", twoStates ? 2 : 1, cliDep, sc.buyClient, tick,
                   &s_state.clientVeh, &s_state.lastBoughtClientVeh);
    StepInviteCitizens("CLIENT", "INVITE_CITIZENS_CLIENT", twoStates ? 2 : 1,
                       sc.inviteClient, tick, &s_state.clientCit);
    if (twoStates) {
        StepBankLoan("CLIENT", "BANK_LOAN_CLIENT_USD", 2, true, 50000.0,
                     sc.bankLoanClient, tick, &s_state.clientLoan);
        StepConcurrentResearch("CLIENT", "CONCURRENT_RESEARCH_CLIENT", 2,
                               sc.researchBoth, tick, &s_state.clientResearch);
    }
    StepSoftSyncActivePathCatchup(sc, sc.softSyncCatchup, sc.softSyncCatchupRetry,
                                  sc.softSyncVerifyOffset, tick, &s_state.softSyncStep);
    if (sc.wantResync && sc.preResync > 0 && tick >= sc.preResync) {
        DivergeMidDayTimerBeforeResync(false);
    }
}

static void TickWorldWaveScenariosLocked(const SmokeSchedule& sc, bool isHost, unsigned long long tick)
{
    if (sc.heldFrameVeh > 0ULL) {
        SmokeWorld_TickHeldFrameVehCargoStop(&s_state.world, isHost, s_state.lastBoughtHostVeh, sc.heldFrameVeh, tick);
    }
    if (sc.cat6Lshift > 0ULL) {
        SmokeWorld_TickCat6LshiftProbe(&s_state.world, isHost, sc.cat6Lshift, tick);
    }
    if (sc.dlcPowerHigh > 0ULL) {
        SmokeWorld_TickDlcPowerHighAndBlock(&s_state.world, isHost, sc.dlcPowerHigh, tick);
    }
    if (sc.activeBldScrub > 0ULL) {
        SmokeWorld_TickActiveBldDemolishScrub(&s_state.world, isHost, sc.activeBldScrub, tick);
        SmokeWorld_TickSoftSyncBldIdentity(&s_state.world, isHost, sc.activeBldScrub + 18ULL, tick);
    }
    if (sc.netVehRailUpg > 0ULL) {
        SmokeWorld_TickNetVehDemolAndRailUpg(&s_state.world, isHost, sc.netVehRailUpg, tick);
    }
    if (sc.softSyncBldProd > 0ULL) {
        SmokeWorld_TickSoftSyncBldProdConverge(&s_state.world, isHost, sc.softSyncBldProd, tick);
    }
    if (sc.postLoadCheck > 0ULL) {
        SmokeWorld_TickPostLoadTransitionParity(&s_state.world, isHost, sc.postLoadCheck, tick);
    }
    if (sc.coSourceReorder > 0ULL) {
        SmokeWorld_TickCoSourceReorderScrub(s_state.generation, isHost, sc.coSourceReorder, tick);
    }
    if (sc.lineAcceptVehCopy > 0ULL) {
        SmokeWorld_TickLineAcceptAndVehCopy(s_state.generation, isHost, s_state.world.hasHostDepot,
                                            s_state.world.hostDepotPos, sc.lineAcceptVehCopy, tick);
    }
    if (sc.railSignal > 0ULL) {
        SmokeWorld_TickRailSignalPlaceRemove(s_state.generation, isHost, sc.railSignal, tick);
    }
    if (sc.openWinDemolSafety > 0ULL) {
        SmokeWorld_TickOpenWindowDemolishSafety(s_state.generation, isHost, sc.openWinDemolSafety, tick);
    }
    if (sc.factoryDirGroup > 0ULL) {
        SmokeWorld_TickFactoryDirAndGroupPlan(s_state.generation, isHost, sc.factoryDirGroup, tick);
    }
    if (sc.autoConnPort > 0ULL) {
        SmokeWorld_TickAutoConnPortToPort(&s_state.world, isHost, sc.autoConnPort, tick);
    }
    if (sc.ctrlSuppressAutoConn > 0ULL) {
        SmokeWorld_TickCtrlSuppressAutoConn(&s_state.world, isHost, TwoStates_IsActive(),
                                            sc.ctrlSuppressAutoConn, tick);
    }
    if (sc.vehOwnerShift > 0ULL) {
        SmokeWorld_TickTwoStatesVehOwnerShift(&s_state.world, isHost, TwoStates_IsActive(),
                                              sc.vehOwnerShift, tick);
    }
    if (sc.farmFields > 0ULL) {
        SmokeWorld_TickFarmFieldsEndToEnd(&s_state.world, isHost, TwoStates_IsActive(),
                                          sc.farmFields, tick);
    }
    if (sc.doRoadHeal > 0ULL) {
        SmokeWorld_TickDoDebounceAndInTransitRoadHeal(&s_state.world, isHost, TwoStates_IsActive(),
                                                      sc.doRoadHeal, tick);
    }
}

static void TickLifecycleDllOrFrontlineLocked(const SmokeSchedule& sc, bool isHost, bool twoStates,
                                              unsigned long long tick, bool* outRequestResync)
{
    if (!s_smokeDllProbeEnabled && !s_smokeFrontlineEnabled) return;
    if (s_state.generation == 0) {
        if (s_smokeDllProbeEnabled) {
            TickDllPluginSyncProbeGen0Locked(isHost, tick);
        } else {
            TickFrontlineProbeGen0Locked(isHost, twoStates, tick);
        }
        if (!isHost && sc.wantResync && sc.preResync > 0ULL && tick >= sc.preResync + 2ULL) {
            DivergeMidDayTimerBeforeResync(false);
        }
    } else if (s_smokeDllProbeEnabled) {
        TickDllPluginSyncProbeGen1Locked(isHost, tick);
    } else {
        TickFrontlineProbeGen1Locked(isHost, tick);
    }
    CheckMidDayTimerResetAfterResync(isHost, tick);
    if (isHost) {
        StepHostLiveResyncLocked(sc.liveResync, tick, outRequestResync);
    } else if (sc.wantResync && !s_state.resyncTriggered && s_state.generation >= 1 &&
               !s_state.resyncVerified && tick >= 90ULL) {
        s_state.resyncVerified = true;
    }
}

static void TickCommonScenariosLocked(const SmokeSchedule& sc, bool isHost, bool twoStates,
                                      unsigned long long tick, bool* outRequestResync)
{
    if (outRequestResync) *outRequestResync = false;
    s_state.world.generation = s_state.generation;
    s_state.capture.generation = s_state.generation;
    StepClientToolcoAndAutoSearch(sc, isHost, tick);
    if (sc.isLifecycle) {
        TickLifecycleScenario(isHost, tick);
        TickLifecycleDllOrFrontlineLocked(sc, isHost, twoStates, tick, outRequestResync);
        return;
    }
    if (s_state.generation == 0) {
        if (tick >= 45ULL) {
            SmokeWorld_ApplyDivergentCamerasOnce(&s_state.world, isHost, tick);
        }
        if (!s_state.discoveryLogged && tick >= sc.baseline) {
            s_state.discoveryLogged = true;
            LogSmokeDiscovery(isHost ? "HOST" : "CLIENT");
        }
        if ((sc.isFull || sc.isOneState) && tick >= 56ULL) {
            SmokeWorld_CacheTerrainSitesOnce(&s_state.world, twoStates);
        }
        if (sc.achProbe > 0ULL) {
            SmokeWorld_TickAchievementsEligibilityProbe(&s_state.world, isHost, sc.achProbe, tick);
        }
        if (sc.treePlantStart > 0ULL) {
            SmokeWorld_TickTreePlantAndClear(&s_state.world, isHost, sc.treePlantStart, sc.treeClearStart, tick);
        }
        if (sc.treePlantedParity > 0ULL && tick >= sc.treePlantedParity) {
            SmokeWorld_EmitTreeParityCheck(&s_state.world, isHost, "PLANTED", tick);
        }
        if (sc.treeClearedParity > 0ULL && tick >= sc.treeClearedParity) {
            SmokeWorld_EmitTreeParityCheck(&s_state.world, isHost, "CLEARED", tick);
        }
        if (sc.terrainBrush > 0ULL) {
            SmokeWorld_TickTerrainBrush(&s_state.world, isHost, sc.terrainBrush, tick);
        }
        if (sc.terrainParityCheck > 0ULL && tick >= sc.terrainParityCheck) {
            SmokeWorld_EmitTerrainParityCheck(&s_state.world, isHost, "UNPAUSED", tick);
        }
        if (sc.demolishClean > 0ULL && tick >= sc.demolishClean) {
            SmokeWorld_EmitTerrainParityCheck(&s_state.world, isHost, "PAUSED", tick);
        }
        if (sc.netDemolPlaceSecondRoad > 0ULL) {
            SmokeWorld_TickNetDemolPlaceSecondRoad(&s_state.world, isHost, sc.netDemolPlaceSecondRoad, tick);
        }
        if (sc.utilHashCheck > 0ULL) {
            SmokeWorld_TickUtilityHashInvariance(&s_state.world, isHost, sc.utilHashCheck, tick);
        }
        SmokeWorld_TickBlock1(&s_state.world, isHost, twoStates, sc.isFull, tick);
        if (sc.pedDragCliPath > 0ULL) {
            SmokeWorld_TickPedConcurrentDrag(&s_state.world, isHost, twoStates,
                                             sc.pedDragCliPath, sc.pedDragHostSetup,
                                             sc.pedDragCliPlace, sc.pedDragHostVerify, tick);
        }
        if (sc.wantRoads) {
            SmokeWorld_TickBlock2Roads(&s_state.world, isHost, twoStates, sc.block2Offset, tick);
            SmokeWorld_TickRoadJoinAndSigns(&s_state.world, isHost, twoStates,
                                            sc.roadJoinSignHost, sc.roadJoinSignClient, tick);
            if (sc.roadJoinConstrHost > 0ULL) {
                SmokeWorld_TickRoadJoinConstrBmod(&s_state.world, isHost, sc.roadJoinConstrHost, tick);
            }
            if (sc.roadOneWay > 0ULL) {
                SmokeWorld_TickOneWayTwoWay(&s_state.world, isHost, sc.roadOneWay, tick);
            }
        }
        if (sc.isFull) {
            SmokeWorld_TickMultiNetworks(&s_state.world, isHost, sc.netPower, sc.netPipe, sc.netRail, tick, sc.netSecondRoad);
        }
        TickWorldWaveScenariosLocked(sc, isHost, tick);
        const float* hostLinkSrc = s_state.world.hasHostDepot ? s_state.world.hostDepotPos : nullptr;
        const float* hostLinkDst = s_state.world.hasHostRes ? s_state.world.hostResPos : nullptr;
        SmokeCapture_TickAll(&s_state.capture, s_exeBase, isHost, twoStates, tick,
                             sc.capBldSw, sc.capVehSw, sc.capSetting, sc.capRules,
                             sc.cargoLinkHost, sc.cargoStopClient,
                             s_state.lastBoughtClientVeh, hostLinkSrc, hostLinkDst);
        if (isHost) {
            TickHostGen0ScenariosLocked(sc, twoStates, tick);
        } else {
            TickClientGen0ScenariosLocked(sc, twoStates, tick);
        }
    } else if (!isHost && sc.wantResync && s_state.generation < s_smokeResyncCount && tick >= 120ULL) {
        DivergeMidDayTimerBeforeResync(false);
    }
    CheckMidDayTimerResetAfterResync(isHost, tick);
    if (isHost) {
        StepHostLiveResyncLocked(sc.liveResync, tick, outRequestResync);
    } else if (sc.wantResync && s_state.resyncTriggered == false && s_state.generation >= 1 &&
               !s_state.resyncVerified && tick >= 90ULL) {
        s_state.resyncVerified = true;
    }
}

void SmokeDriver_SetExeBase(const unsigned char* exeBase)
{
    s_exeBase = exeBase;
    SmokeProbe_SetExeBase(exeBase);
    SmokeWorld_SetExeBase(exeBase);
}

bool SmokeDriver_IsEnabled()
{
    EnsureSmokeEnvInit();
    return s_smokeEnabled;
}

const char* SmokeDriver_GetProfile()
{
    EnsureSmokeEnvInit();
    return s_profile;
}

void SmokeDriver_ResetForTest()
{
    TsmScopedCsLock lock(&s_smokeCsOnce, &s_smokeCs);
    memset(&s_state, 0, sizeof(s_state));
    s_state.lastBoughtHostVeh = -1;
    s_state.lastBoughtClientVeh = -1;
    SmokeWorld_Reset(&s_state.world);
    SmokeCapture_Reset(&s_state.capture);
}

static void SyncSmokeSessionGenerationLocked(bool inGame, bool isHost, bool twoStates)
{
    if (!inGame) {
        s_state.wasInGame = false;
        return;
    }
    if (!s_state.wasInGame) {
        s_state.wasInGame = true;
        if (!s_state.hasEnteredGame) {
            s_state.hasEnteredGame = true;
            s_state.generation = 0;
        } else {
            ++s_state.generation;
            if (_stricmp(s_profile, "chaos") == 0) {
                if (isHost) {
                    if (s_state.resyncTriggered) {
                        ++s_state.chaosResyncsCompleted;
                        s_state.chaosInReconnectEpoch = false;
                    } else {
                        s_state.chaosInReconnectEpoch = true;
                    }
                } else if (!s_reconnectPhaseClient) {
                    ++s_state.chaosResyncsCompleted;
                }
            }
        }
        ResetPerGenSteps(isHost, twoStates);
    }
}

int SmokeDriver_SyncGenerationForTest(bool inGame, bool isHost, bool twoStates)
{
    TsmScopedCsLock lock(&s_smokeCsOnce, &s_smokeCs);
    SyncSmokeSessionGenerationLocked(inGame, isHost, twoStates);
    return s_state.generation;
}

void SmokeDriver_RunGen0TickForTest(const char* profile, bool isHost, bool twoStates, unsigned long long tick)
{
    TsmScopedCsLock lock(&s_smokeCsOnce, &s_smokeCs);
    char savedProfile[32] = {};
    strncpy_s(savedProfile, s_profile, _TRUNCATE);
    if (profile && profile[0]) strncpy_s(s_profile, profile, _TRUNCATE);
    SyncSmokeSessionGenerationLocked(true, isHost, twoStates);
    const SmokeSchedule sc = BuildSchedule(twoStates);
    bool reqResync = false;
    TickCommonScenariosLocked(sc, isHost, twoStates, tick, &reqResync);
    if (s_state.generation == 0 && !sc.isLifecycle) {
        StepCollisionBurst(isHost, twoStates, sc.collisionBurst, tick,
                           &s_state.hostBurst, &s_state.clientBurst);
    }
    EmitParityCheckpoints(sc, isHost, tick);
    strncpy_s(s_profile, savedProfile, _TRUNCATE);
}

void SmokeDriver_Tick(bool worldLoaded)
{
    if (!SmokeDriver_IsEnabled()) return;

    const SessionState st = SaveSync_GetState();
    const bool isHost = (st == SESSION_HOST_IN_GAME);
    const bool isClient = (st == SESSION_CLIENT_IN_GAME);
    const bool inGame = worldLoaded && (isHost || isClient) && SaveSync_IsLockstepSession();
    const bool twoStates = TwoStates_IsActive();
    const unsigned long long tick = inGame ? Determinism_StepCount() : 0ULL;
    bool paused = false;
    int speed = 1;
    if (inGame) {
        Determinism_SessionSpeed(&paused, &speed);
    }

    int speedReq = -1;
    SmokeClientSpeedOps speedModeOps = { -1, -1, false, SMOKE_CSM_OP_NONE };
    bool applyPoison = false;
    bool skipInputPoison = false;
    uint64_t poisonSeed = 0ULL;
    const BYTE* exeBase = nullptr;
    {
        TsmScopedCsLock lock(&s_smokeCsOnce, &s_smokeCs);
        SyncSmokeSessionGenerationLocked(inGame, isHost, twoStates);
        if (!inGame) return;
        const SmokeSchedule sc = BuildSchedule(twoStates);
        // Pause/speed transitions MUST stay on the DX11 Render thread so pause never deadlocks OnSimStep.
        if (!sc.isChaos && !sc.isLifecycle && s_state.generation == 0) {
            if (isHost) {
                const bool pausedDemoDone = (!sc.isFull && !sc.isOneState) ||
                    (SmokeWorld_IsPausedBlueprintDemolishDone() &&
                     SmokeWorld_IsPausedCancelDemolishDone() &&
                     SmokeWorld_IsPausedTerrainBrushDone(&s_state.world));
                StepHostSpeedAndPauseLocked(sc.speedPause, tick, paused, speed, pausedDemoDone,
                                            &s_state.hostSpeed, &speedReq);
                StepHostClientSpeedModesLocked(sc, twoStates, tick, paused, speed,
                                               &s_state.clientSpeedModes, &speedModeOps);
            } else if (isClient) {
                StepClientSpeedModesClientLocked(sc, twoStates, tick, paused, speed,
                                                 &s_state.clientSpeedModes, &speedModeOps);
            }
        }
        if (SmokePoison_IsEnabled() && !(isHost && SmokeWorld_IsF1WireframeArmed())) {
            applyPoison = true;
            skipInputPoison = (isHost && s_state.world.measToolArmed) || SmokeWorld_IsCat6LshiftArmed();
            poisonSeed = SmokePoison_GetSeed();
            exeBase = s_exeBase;
        }
    }
    if (speedReq >= 0) {
        Determinism_RequestSpeed(speedReq);
    }
    if (speedModeOps.setHostMode >= 0 || speedModeOps.reqHostSpeed >= 0 ||
        speedModeOps.testHostDowngradeClear || speedModeOps.cliOp != SMOKE_CSM_OP_NONE) {
        ExecuteClientSpeedModesOps(speedModeOps, tick);
    }
    if (applyPoison) {
        SmokePoison_ApplyFrameDivergence(exeBase, isHost, tick, poisonSeed, skipInputPoison);
    }
}

void SmokeDriver_OnSimStep(unsigned long long completedTick, bool isHost)
{
    if (!SmokeDriver_IsEnabled()) return;
    if (!SaveSync_IsWorldLoaded() || !SaveSync_IsLockstepSession()) return;
    const bool twoStates = TwoStates_IsActive();
    bool requestResync = false;
    bool runChaos = false;
    SmokeChaosState chaosSnap = {};
    int chaosGen = 0;
    bool chaosWantResync = false;
    bool chaosInReconnect = false;
    const BYTE* chaosExeBase = nullptr;
    {
        TsmScopedCsLock lock(&s_smokeCsOnce, &s_smokeCs);
        SyncSmokeSessionGenerationLocked(true, isHost, twoStates);
        const SmokeSchedule sc = BuildSchedule(twoStates);
        if (sc.isChaos) {
            if (!s_state.discoveryLogged && completedTick >= 35ULL) {
                s_state.discoveryLogged = true;
                LogSmokeDiscovery(isHost ? "HOST" : "CLIENT");
            }
            // Run SmokeChaos_Tick outside s_smokeCs so Determinism_RequestSpeed / SaveSync_RequestResync
            // never execute while holding s_smokeCs (matching standard-profile lock discipline).
            runChaos = true;
            chaosSnap = s_state.chaos;
            chaosGen = s_state.chaosResyncsCompleted;
            chaosWantResync = sc.wantResync;
            chaosInReconnect = s_state.chaosInReconnectEpoch || s_reconnectPhaseClient;
            chaosExeBase = s_exeBase;
        } else {
            TickCommonScenariosLocked(sc, isHost, twoStates, completedTick, &requestResync);
            if (s_state.generation == 0 && !sc.isLifecycle) {
                StepCollisionBurst(isHost, twoStates, sc.collisionBurst, completedTick,
                                   &s_state.hostBurst, &s_state.clientBurst);
            }
            EmitParityCheckpoints(sc, isHost, completedTick);
        }
    }
    if (runChaos) {
        SmokeChaos_Tick(&chaosSnap, chaosExeBase, isHost, twoStates, chaosGen,
                        s_smokeResyncCount, chaosWantResync, chaosInReconnect, completedTick);
        SmokeChaos_OnSimStep(&chaosSnap, isHost, chaosGen, s_smokeResyncCount,
                             chaosWantResync, chaosInReconnect, completedTick);
        TsmScopedCsLock lock(&s_smokeCsOnce, &s_smokeCs);
        if (s_state.chaosResyncsCompleted == chaosGen) {
            s_state.chaos = chaosSnap;
            if (chaosSnap.resyncTriggeredThisGen) {
                s_state.resyncTriggered = true;
            }
        }
        return;
    }
    if (requestResync) {
        SaveSync_RequestResync();
    }
}

void SmokeDriver_OnBeforeLate(bool isStepFrame, bool paused, unsigned long long tick, bool isHost)
{
    if (!SmokeDriver_IsEnabled() || !s_exeBase) return;
    TsmScopedCsLock lock(&s_smokeCsOnce, &s_smokeCs);
    if (isHost && s_state.world.measToolArmed) {
        SmokeWorld_PrepareMeasurementBeforeLate();
    }
    if (!isHost || !paused || isStepFrame || s_state.generation != 0) {
        return;
    }
    const SmokeSchedule sc = BuildSchedule(TwoStates_IsActive());
    if ((!sc.isFull && !sc.isOneState) || sc.speedPause == 0ULL || tick < sc.speedPause) {
        return;
    }
    SmokeWorld_TickPausedTerrainBrush(&s_state.world, true, tick);
    SmokeWorld_TickPausedBlueprintDemolish(s_state.generation, true, tick);
    if (SmokeWorld_IsPausedBlueprintDemolishDone()) {
        SmokeWorld_TickPausedCancelDemolish(s_state.generation, true, s_state.world.hasHostDepot,
                                            s_state.world.hostDepotPos, s_state.world.hostDepotCat, tick);
    }
    if (s_state.disasterGuard.done || s_state.disasterGuard.failed) {
        return;
    }
    BYTE* const world = const_cast<BYTE*>(s_exeBase) + WORLD_RVA;
    uintptr_t disBeg = 0;
    uintptr_t disEnd = 0;
    if (!SafeReadPod(world + 0xD2E8u, &disBeg) || !SafeReadPod(world + 0xD2F0u, &disEnd) || disBeg != disEnd) {
        s_state.disasterGuard.done = true;
        s_state.disasterGuard.failed = true;
        LogSmokeAct(tick, "DISASTER_HELD_FRAME_GUARD", "HOST", "FAILED", "active_disasters_nonzero");
        return;
    }
    float origD300 = 0.0f;
    if (!SafeReadPod(world + 0xD300u, &origD300)) return;
    if (!SafeWritePod(world + 0xD300u, -0.001f)) return;
    s_state.disasterGuard.armed = true;
    s_state.disasterGuard.origD300 = origD300;
    s_state.disasterGuard.skipsBefore = SimPatches_GetDisasterHeldSkips();
    if (!s_state.disasterGuard.submittedLogged) {
        s_state.disasterGuard.submittedLogged = true;
        LogSmokeAct(tick, "DISASTER_HELD_FRAME_GUARD", "HOST", "SUBMITTED", "armed_paused_held_frame");
    }
}

void SmokeDriver_OnAfterLate(bool isStepFrame, bool paused, unsigned long long tick, bool isHost)
{
    (void)isStepFrame;
    (void)paused;
    (void)isHost;
    if (!SmokeDriver_IsEnabled() || !s_exeBase) return;
    TsmScopedCsLock lock(&s_smokeCsOnce, &s_smokeCs);
    if (!s_state.disasterGuard.armed) return;
    s_state.disasterGuard.armed = false;

    BYTE* const world = const_cast<BYTE*>(s_exeBase) + WORLD_RVA;
    float afterD300 = 0.0f;
    const bool readOk = SafeReadPod(world + 0xD300u, &afterD300);
    const unsigned long long skipsAfter = SimPatches_GetDisasterHeldSkips();
    (void)SafeWritePod(world + 0xD300u, s_state.disasterGuard.origD300);

    const bool skipOk = (skipsAfter == s_state.disasterGuard.skipsBefore + 1ULL);
    const bool timerOk = readOk && (fabsf(afterD300 - (-0.001f)) < 1e-6f);
    if (!skipOk || !timerOk) {
        s_state.disasterGuard.done = true;
        s_state.disasterGuard.failed = true;
        char det[96] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE,
                    "frame=%d,skips=%llu->%llu,afterD300=%.4f",
                    s_state.disasterGuard.passedFrames,
                    s_state.disasterGuard.skipsBefore, skipsAfter,
                    static_cast<double>(afterD300));
        LogSmokeAct(tick, "DISASTER_HELD_FRAME_GUARD", "HOST", "FAILED", det);
        return;
    }

    ++s_state.disasterGuard.passedFrames;
    if (s_state.disasterGuard.passedFrames >= 5) {
        s_state.disasterGuard.done = true;
        char det[96] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE,
                    "heldFrames=%d,skips=%llu,timerUnchanged=1,restored=1",
                    s_state.disasterGuard.passedFrames, skipsAfter);
        LogSmokeAct(tick, "DISASTER_HELD_FRAME_GUARD", "HOST", "VERIFIED", det);
    }
}
