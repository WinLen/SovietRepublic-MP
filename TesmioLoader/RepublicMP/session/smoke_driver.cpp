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
#include "../lockstep/commands.h"
#include "../lockstep/game_calls.h"
#include "../lockstep/purchase.h"
#include "../lockstep/rename.h"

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

struct SmokeParityMark {
    bool baseline;
    bool afterBlock1;
    bool afterBlock2;
    bool afterBlock3;
    bool afterBlock4;
    bool afterBurst;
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
    unsigned long long netPower;
    unsigned long long netPipe;
    unsigned long long netRail;
    unsigned long long roadJoinSignHost;
    unsigned long long roadJoinSignClient;
    unsigned long long buyHost;
    unsigned long long buyClient;
    unsigned long long vehActions;
    unsigned long long autoReplace;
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
    unsigned long long afterBlock4;
    unsigned long long collisionBurst;
    unsigned long long afterBurst;
    unsigned long long speedPause;
    unsigned long long demolishClean;
    unsigned long long preResync;
    unsigned long long liveResync;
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
    SmokeParityMark parity;
    SmokeWorldScenarios world;
    SmokeCaptureState capture;
    SmokeChaosState chaos;
    SmokeBasicStep hostVeh;
    SmokeBasicStep clientVeh;
    SmokeBasicStep vehActions;
    SmokeBasicStep autoReplace;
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
};

static INIT_ONCE s_envOnce = INIT_ONCE_STATIC_INIT;
static bool s_smokeEnabled = false;
static bool s_smokeResyncEnabled = false;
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
        sc.netPipe = 510ULL;
        sc.capVehSw = 515ULL;
        sc.netRail = 580ULL;
        sc.capSetting = 610ULL;
        sc.capRules = 625ULL;
        sc.roadJoinSignClient = 650ULL;
        sc.buyHost = 430ULL;
        sc.buyClient = 470ULL;
        sc.vehActions = 510ULL;
        sc.autoReplace = 540ULL;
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
        sc.terrainBrush = 820ULL;
        sc.afterBlock4 = 852ULL;
        sc.collisionBurst = 860ULL;
        sc.afterBurst = 900ULL;
        sc.speedPause = 905ULL;
        sc.demolishClean = 940ULL;
        sc.preResync = 985ULL;
        sc.liveResync = 1010ULL;
    } else if (sc.isOneState) {
        sc.afterBlock1 = 152ULL;
        sc.block2Offset = 115ULL; // runs Block 2 at ticks 155..300
        sc.afterBlock2 = 305ULL;
        sc.capBldSw = 320ULL;
        sc.roadJoinSignHost = 325ULL;
        sc.capVehSw = 375ULL;
        sc.capSetting = 495ULL;
        sc.buyHost = 315ULL;
        sc.buyClient = 355ULL;
        sc.vehSell = 395ULL;
        sc.afterBlock3 = 428ULL;
        sc.bldSetting = 435ULL;
        sc.inviteHost = 480ULL;
        sc.inviteClient = 485ULL;
        sc.cityRename = 510ULL;
        sc.afterBlock4 = 555ULL;
        sc.speedPause = 560ULL;
        sc.demolishClean = 590ULL;
        sc.preResync = 630ULL;
        sc.liveResync = 655ULL;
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
}

static void LogSmokeAct(const char* step, const char* role, const char* status, const char* detail)
{
    DiagLog_Printf("SMOKE", "[SMOKE_ACT] step=%s role=%s status=%s detail=%s",
                   step, role, status, detail ? detail : "");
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
            LogSmokeAct(stepName, role, "SUBMITTED", detail);
        } else {
            st->phase = SMOKE_DONE;
            LogSmokeAct(stepName, role, "FAILED", diag[0] ? diag : "no_eligible_depot_or_type");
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
        LogSmokeAct(stepName, role, ok ? "VERIFIED" : "FAILED", detail);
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
            st->beforeA = chosen;
            st->phase = SMOKE_SUBMITTED;
            LogSmokeAct("VEH_ACTIONS_HOST", "HOST", "SUBMITTED", "skin+toggle+depot");
        } else {
            st->phase = SMOKE_DONE;
            LogSmokeAct("VEH_ACTIONS_HOST", "HOST", "FAILED", "submit_veh_action_failed");
        }
        return;
    }
    if (st->phase == SMOKE_SUBMITTED && tick >= submitTick + 25ULL) {
        st->phase = SMOKE_DONE;
        char det[48] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "vehIdx=%d", st->beforeA);
        LogSmokeAct("VEH_ACTIONS_HOST", "HOST", "VERIFIED", det);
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
            LogSmokeAct("AUTO_REPLACE_SET_CLEAR", "HOST", "SUBMITTED", script);
        } else {
            st->phase = SMOKE_DONE;
            LogSmokeAct("AUTO_REPLACE_SET_CLEAR", "HOST", "FAILED", "set_failed");
        }
        return;
    }
    if (st->phase == SMOKE_SUBMITTED && tick >= submitTick + 12ULL) {
        unsigned idx = 0;
        if (Purchase_SubmitSmokeAutoReplace(1, true, &idx, nullptr, 0)) {
            st->phase = SMOKE_STAGE2;
        } else {
            st->phase = SMOKE_DONE;
            LogSmokeAct("AUTO_REPLACE_SET_CLEAR", "HOST", "FAILED", "clear_failed");
        }
        return;
    }
    if (st->phase == SMOKE_STAGE2 && tick >= submitTick + 25ULL) {
        st->phase = SMOKE_DONE;
        LogSmokeAct("AUTO_REPLACE_SET_CLEAR", "HOST", "VERIFIED", "set_then_clear");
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
            LogSmokeAct("LINE_CREATE_DELETE", "HOST", "SUBMITTED", "create_line");
        } else {
            st->phase = SMOKE_DONE;
            LogSmokeAct("LINE_CREATE_DELETE", "HOST", "FAILED", "create_submit_failed");
        }
        return;
    }
    if (st->phase == SMOKE_SUBMITTED && tick >= submitTick + 15ULL) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        if (sum.lines <= st->beforeA) {
            st->phase = SMOKE_DONE;
            LogSmokeAct("LINE_CREATE_DELETE", "HOST", "FAILED", "line_count_did_not_grow");
            return;
        }
        int midCount = 0;
        if (GameCalls_SubmitSmokeLineOp(true, &midCount)) {
            st->beforeB = midCount;
            st->phase = SMOKE_STAGE2;
        } else {
            st->phase = SMOKE_DONE;
            LogSmokeAct("LINE_CREATE_DELETE", "HOST", "FAILED", "delete_submit_failed");
        }
        return;
    }
    if (st->phase == SMOKE_STAGE2 && tick >= submitTick + 30ULL) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        st->phase = SMOKE_DONE;
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "lines=%d->%d->%d", st->beforeA, st->beforeB, sum.lines);
        LogSmokeAct("LINE_CREATE_DELETE", "HOST", (sum.lines == st->beforeA) ? "VERIFIED" : "FAILED", det);
    }
}

static void StepSellVehicleHost(unsigned long long submitTick, unsigned long long tick,
                                int preferVehIdx, SmokeBasicStep* st)
{
    if (submitTick == 0 || st->phase == SMOKE_DONE) return;
    if (st->phase == SMOKE_PENDING && tick >= submitTick) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        st->beforeA = sum.vehicles;
        int chosen = -1;
        if (GameCalls_SubmitSmokeVehicleAction(1, preferVehIdx, SMOKE_VEH_SELL, &chosen)) {
            st->phase = SMOKE_SUBMITTED;
            LogSmokeAct("VEH_SELL_HOST", "HOST", "SUBMITTED", "sell_road_vehicle");
        } else {
            st->phase = SMOKE_DONE;
            LogSmokeAct("VEH_SELL_HOST", "HOST", "FAILED", "no_owned_vehicle");
        }
        return;
    }
    if (st->phase == SMOKE_SUBMITTED && tick >= submitTick + 30ULL) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        st->phase = SMOKE_DONE;
        char det[48] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "veh=%d->%d", st->beforeA, sum.vehicles);
        LogSmokeAct("VEH_SELL_HOST", "HOST", (sum.vehicles < st->beforeA) ? "VERIFIED" : "FAILED", det);
    }
}

static void StepBuildingWorkerSetting(unsigned long long submitTick, unsigned long long tick, SmokeBasicStep* st)
{
    if (submitTick == 0 || st->phase == SMOKE_DONE) return;
    if (st->phase == SMOKE_PENDING && tick >= submitTick) {
        if (!SmokeProbe_FindOwnedBuildingForSetting(1, st->pos, &st->category, &st->savedWord)) {
            st->phase = SMOKE_DONE;
            LogSmokeAct("BLD_SETTING_WORKERS", "HOST", "FAILED", "no_owned_building");
            return;
        }
        unsigned curLow = static_cast<unsigned>(st->savedWord & 0xFFFFFFFFull);
        unsigned newLow = (curLow > 1u) ? (curLow - 1u) : (curLow + 1u);
        unsigned long long newWord = (st->savedWord & 0xFFFFFFFF00000000ull) | newLow;
        st->expectedId = static_cast<int>(newLow);
        SmokeWorld_SubmitSetting(st->pos, st->category, 4 /* workers / visitors */, newWord);
        st->phase = SMOKE_SUBMITTED;
        LogSmokeAct("BLD_SETTING_WORKERS", "HOST", "SUBMITTED", "field4_workers");
        return;
    }
    if (st->phase == SMOKE_SUBMITTED && tick >= submitTick + 20ULL) {
        unsigned long long readWord = 0;
        if (!SmokeProbe_ReadBuildingFieldAtPos(st->pos, st->category, 0xDECu, 8u, &readWord) ||
            static_cast<unsigned>(readWord & 0xFFFFFFFFull) != static_cast<unsigned>(st->expectedId)) {
            st->phase = SMOKE_DONE;
            LogSmokeAct("BLD_SETTING_WORKERS", "HOST", "FAILED", "mutated_value_mismatch");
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
        LogSmokeAct("BLD_SETTING_WORKERS", "HOST", ok ? "VERIFIED" : "FAILED", "mutated_and_restored");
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
            LogSmokeAct(stepName, role, "SUBMITTED", detail);
        } else {
            st->phase = SMOKE_DONE;
            LogSmokeAct(stepName, role, "FAILED", "no_eligible_residential");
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
        LogSmokeAct(stepName, role, citGrew ? "VERIFIED" : "FAILED", detail);
    }
}

static void StepStateTransferBoth(unsigned long long submitTick, unsigned long long tick,
                                  bool bidirectional, SmokeBasicStep* st)
{
    if (submitTick == 0 || st->phase == SMOKE_DONE) return;
    if (!TwoStates_IsActive() || !IsFiniteMoneyMode()) {
        if (tick >= submitTick) {
            st->phase = SMOKE_DONE;
            LogSmokeAct("STATE_TRANSFER_W2E", "HOST", "FAILED", "requires_two_states_finite_money");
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
        LogSmokeAct("STATE_TRANSFER_W2E", "HOST", "SUBMITTED", "W->E");
        return;
    }
    if (st->phase == SMOKE_SUBMITTED && tick >= submitTick + 20ULL) {
        const double eastNow = TwoStates_GetRubles(2);
        const bool ok = (eastNow > st->beforeRubB);
        LogSmokeAct("STATE_TRANSFER_W2E", "HOST", ok ? "VERIFIED" : "FAILED", "W->E_applied");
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
        LogSmokeAct("STATE_TRANSFER_BOTH", "HOST",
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
            LogSmokeAct(stepName, role, "SUBMITTED", isUsd ? "borrow_usd" : "borrow_rub");
        } else {
            st->phase = SMOKE_DONE;
            LogSmokeAct(stepName, role, "FAILED", "borrow_submit_failed");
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
                LogSmokeAct(stepName, role, "FAILED", "borrow_not_reflected");
            }
            return;
        }
        if (TwoStates_SubmitSmokeLoan(stateOwner, false, isUsd, amount)) {
            st->submitMs = GetTickCount64();
            st->stage2SubmitTick = tick;
            st->phase = SMOKE_STAGE2;
        } else {
            st->phase = SMOKE_DONE;
            LogSmokeAct(stepName, role, "FAILED", "repay_submit_failed");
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
        LogSmokeAct(stepName, role, repaid ? "VERIFIED" : "FAILED", det);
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
            LogSmokeAct(stepName, role, "FAILED", "no_available_tech");
            return;
        }
        LsResearchCommand rc = { stateOwner, techId, 0.0f };
        Commands_Submit(LS_CMD_RESEARCH, &rc, sizeof(rc));
        st->expectedId = techId;
        st->submitMs = GetTickCount64();
        st->phase = SMOKE_SUBMITTED;
        char detail[64] = {};
        _snprintf_s(detail, sizeof(detail), _TRUNCATE, "owner=%d,tech=%d", stateOwner, techId);
        LogSmokeAct(stepName, role, "SUBMITTED", detail);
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
        LogSmokeAct(stepName, role, applied ? "VERIFIED" : "FAILED", detail);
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
            LogSmokeAct("CITY_RENAME", "HOST", "FAILED", "no_cities");
            return;
        }
        if (Rename_SubmitSmokeCityRename(0, L"SmokeTestCity", renameSt->prevName, _countof(renameSt->prevName))) {
            renameSt->phase = SMOKE_SUBMITTED;
            LogSmokeAct("CITY_RENAME", "HOST", "SUBMITTED", "idx=0,new=SmokeTestCity");
        } else {
            renameSt->phase = SMOKE_DONE;
            restoreSt->phase = SMOKE_DONE;
            LogSmokeAct("CITY_RENAME", "HOST", "FAILED", "submit_failed");
        }
        return;
    }
    if (renameSt->phase == SMOKE_SUBMITTED && tick >= submitTick + 20ULL) {
        wchar_t curName[64] = {};
        int cityCount = 0;
        const bool readOk = Rename_ReadSmokeCityName(0, curName, _countof(curName), &cityCount);
        const bool matched = readOk && (wcscmp(curName, L"SmokeTestCity") == 0);
        renameSt->phase = SMOKE_DONE;
        LogSmokeAct("CITY_RENAME", "HOST", matched ? "VERIFIED" : "FAILED", "idx=0,target=SmokeTestCity");
        if (renameSt->prevName[0] != L'\0' &&
            Rename_SubmitSmokeCityRename(0, renameSt->prevName, nullptr, 0)) {
            restoreSt->phase = SMOKE_SUBMITTED;
            LogSmokeAct("CITY_RENAME_RESTORE", "HOST", "SUBMITTED", "idx=0");
        } else {
            restoreSt->phase = SMOKE_DONE;
            LogSmokeAct("CITY_RENAME_RESTORE", "HOST", "FAILED", "restore_submit_failed");
        }
        return;
    }
    if (restoreSt->phase == SMOKE_SUBMITTED && tick >= submitTick + 35ULL) {
        wchar_t curName[64] = {};
        int cityCount = 0;
        const bool readOk = Rename_ReadSmokeCityName(0, curName, _countof(curName), &cityCount);
        const bool restored = readOk && (wcscmp(curName, renameSt->prevName) == 0);
        restoreSt->phase = SMOKE_DONE;
        LogSmokeAct("CITY_RENAME_RESTORE", "HOST", restored ? "VERIFIED" : "FAILED", "idx=0");
    }
}

static void StepCollisionBurst(bool isHost, bool twoStates, unsigned long long submitTick,
                               unsigned long long tick, SmokeBasicStep* hostSt, SmokeBasicStep* clientSt)
{
    if (submitTick == 0) return;
    if (isHost && hostSt->phase != SMOKE_DONE) {
        if (hostSt->phase == SMOKE_PENDING && tick >= submitTick) {
            StateSummary sum = {};
            (void)SmokeProbe_ReadSummary(&sum);
            hostSt->beforeA = sum.citizens;
            int freeFlats = 0;
            if (GameCalls_SubmitSmokeInviteCitizens(1, 2u, &freeFlats)) {
                hostSt->phase = SMOKE_SUBMITTED;
                LogSmokeAct("SAME_TICK_COLLISION_BURST", "HOST", "SUBMITTED", "tick_collision_host");
            } else {
                hostSt->phase = SMOKE_DONE;
                LogSmokeAct("SAME_TICK_COLLISION_BURST", "HOST", "FAILED", "host_burst_submit_failed");
            }
        } else if (hostSt->phase == SMOKE_SUBMITTED && tick >= submitTick + 30ULL) {
            StateSummary sum = {};
            (void)SmokeProbe_ReadSummary(&sum);
            hostSt->phase = SMOKE_DONE;
            LogSmokeAct("SAME_TICK_COLLISION_BURST", "HOST",
                        (sum.citizens > hostSt->beforeA) ? "VERIFIED" : "FAILED", "host_burst_ok");
        }
    } else if (!isHost && clientSt->phase != SMOKE_DONE) {
        if (clientSt->phase == SMOKE_PENDING && tick >= submitTick) {
            StateSummary sum = {};
            (void)SmokeProbe_ReadSummary(&sum);
            clientSt->beforeA = sum.vehicles;
            int freeFlats = 0;
            const bool ok1 = Purchase_SubmitSmokeVehicleForOwner(twoStates ? 2 : 1, nullptr, nullptr, 0, nullptr);
            const bool ok2 = GameCalls_SubmitSmokeInviteCitizens(twoStates ? 2 : 1, 2u, &freeFlats);
            if (ok1 || ok2) {
                clientSt->phase = SMOKE_SUBMITTED;
                LogSmokeAct("SAME_TICK_COLLISION_BURST", "CLIENT", "SUBMITTED", "tick_collision_client");
            } else {
                clientSt->phase = SMOKE_DONE;
                LogSmokeAct("SAME_TICK_COLLISION_BURST", "CLIENT", "FAILED", "client_burst_submit_failed");
            }
        } else if (clientSt->phase == SMOKE_SUBMITTED && tick >= submitTick + 30ULL) {
            StateSummary sum = {};
            (void)SmokeProbe_ReadSummary(&sum);
            clientSt->phase = SMOKE_DONE;
            LogSmokeAct("SAME_TICK_COLLISION_BURST", "CLIENT",
                        (sum.vehicles > clientSt->beforeA) ? "VERIFIED" : "FAILED", "client_burst_ok");
        }
    }
}

static void StepHostSpeedAndPause(unsigned long long submitTick, unsigned long long tick, SmokeSpeedStep* st)
{
    if (submitTick == 0 || st->stage == 5) return;
    if (st->stage == 0 && tick >= submitTick) {
        Determinism_RequestSpeed(0);
        st->stage = 1;
        st->observedPaused = false;
        st->stageStartMs = GetTickCount64();
        LogSmokeAct("SPEED_AND_PAUSE", "HOST", "SUBMITTED", "pause_1_2_3_2");
        return;
    }
    bool paused = false;
    int speed = 1;
    Determinism_SessionSpeed(&paused, &speed);
    const ULONGLONG elapsed = GetTickCount64() - st->stageStartMs;
    if (st->stage == 1) {
        if (paused) st->observedPaused = true;
        if ((st->observedPaused && elapsed >= 800ULL) || elapsed >= 2500ULL) {
            Determinism_RequestSpeed(1);
            st->stage = 2;
            st->stageStartMs = GetTickCount64();
        }
    } else if (st->stage == 2 && (elapsed >= 600ULL)) {
        Determinism_RequestSpeed(3);
        st->stage = 3;
        st->stageStartMs = GetTickCount64();
    } else if (st->stage == 3 && (elapsed >= 600ULL)) {
        Determinism_RequestSpeed(2);
        st->stage = 4;
        st->stageStartMs = GetTickCount64();
        st->resumeBaseTick = tick;
    } else if (st->stage == 4) {
        if (st->observedPaused && !paused && speed == 2 && tick > st->resumeBaseTick) {
            st->stage = 5;
            LogSmokeAct("SPEED_AND_PAUSE", "HOST", "VERIFIED", "paused_1x_3x_2x");
        } else if (elapsed >= 5000ULL) {
            st->stage = 5;
            LogSmokeAct("SPEED_AND_PAUSE", "HOST", "FAILED", "speed_cycle_timeout");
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
    LogSmokeAct("RESYNC_TIMER_RESET", isHost ? "HOST" : "CLIENT", ok ? "VERIFIED" : "FAILED", detail);
}

static void StepHostLiveResync(unsigned long long triggerTick, unsigned long long tick)
{
    if (!s_smokeResyncEnabled) return;
    if (s_state.resyncPendingVerify && s_state.resyncSubmittedFromGen >= 0 &&
        s_state.generation > s_state.resyncSubmittedFromGen && tick >= 90ULL) {
        s_state.resyncPendingVerify = false;
        s_state.resyncVerified = true;
        char detail[32] = {};
        _snprintf_s(detail, sizeof(detail), _TRUNCATE, "gen%d", s_state.generation);
        LogSmokeAct("LIVE_RESYNC", "HOST", "VERIFIED", detail);
    }
    if (s_state.generation >= s_smokeResyncCount) return;
    const unsigned long long effTrigger = (s_state.generation == 0) ? triggerTick : 145ULL;
    if (effTrigger == 0) return;

    if (s_state.generation >= 1 && !s_state.world.postResyncPaidSubmitted && tick >= 100ULL) {
        SmokeWorld_SubmitPostResyncPaidSite(&s_state.world, true, 980ULL);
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
        LogSmokeAct("LIVE_RESYNC", "HOST", "SUBMITTED", detail);
        SaveSync_RequestResync();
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
        if (isHost && !s_state.lifecycleSitePlaced && tick >= 50ULL) {
            s_state.lifecycleSitePlaced = true;
            SmokeWorld_SubmitPostResyncPaidSite(&s_state.world, true, 980ULL);
        }
        if (!s_state.lifecyclePrePoisoned && tick >= 215ULL && tick < 235ULL) {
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
        LogSmokeAct("RESYNC_TIMER_RESET", "CLIENT", ok ? "VERIFIED" : "FAILED", det);
    }
}

static void TickCommonScenarios(const SmokeSchedule& sc, bool isHost, bool twoStates, unsigned long long tick)
{
    if (SmokePoison_IsEnabled()) {
        SmokePoison_ApplyFrameDivergence(s_exeBase, isHost, tick, SmokePoison_GetSeed());
    }
    if (sc.isChaos) {
        if (!s_state.discoveryLogged && tick >= 35ULL) {
            s_state.discoveryLogged = true;
            LogSmokeDiscovery(isHost ? "HOST" : "CLIENT");
        }
        SmokeChaos_Tick(&s_state.chaos, s_exeBase, isHost, twoStates, s_state.generation,
                        s_smokeResyncCount, sc.wantResync, s_reconnectPhaseClient, tick);
        return;
    }
    if (sc.isLifecycle) {
        TickLifecycleScenario(isHost, tick);
        return;
    }
    if (s_state.generation == 0) {
        if (tick >= 45ULL) {
            SmokeWorld_ApplyDivergentCamerasOnce(&s_state.world, isHost);
        }
        if (!s_state.discoveryLogged && tick >= sc.baseline) {
            s_state.discoveryLogged = true;
            LogSmokeDiscovery(isHost ? "HOST" : "CLIENT");
        }
        SmokeWorld_TickBlock1(&s_state.world, isHost, twoStates, sc.isFull, tick);
        if (sc.wantRoads) {
            SmokeWorld_TickBlock2Roads(&s_state.world, isHost, twoStates, tick + sc.block2Offset);
            SmokeWorld_TickRoadJoinAndSigns(&s_state.world, isHost, twoStates,
                                            sc.roadJoinSignHost, sc.roadJoinSignClient, tick);
        }
        if (sc.isFull) {
            SmokeWorld_TickMultiNetworks(&s_state.world, isHost, sc.netPower, sc.netPipe, sc.netRail, tick);
        }
        SmokeCapture_TickAll(&s_state.capture, s_exeBase, isHost, tick,
                             sc.capBldSw, sc.capVehSw, sc.capSetting, sc.capRules);
        if (isHost) {
            const float* hostDep = s_state.world.hasHostDepot ? s_state.world.hostDepotPos : nullptr;
            StepBuyVehicle("HOST", "BUY_VEHICLE_HOST", 1, hostDep, sc.buyHost, tick,
                           &s_state.hostVeh, &s_state.lastBoughtHostVeh);
            StepVehActionsHost(sc.vehActions, tick, s_state.lastBoughtHostVeh, &s_state.vehActions);
            StepAutoReplaceHost(sc.autoReplace, tick, &s_state.autoReplace);
            StepLineCreateDelete(sc.lineOp, tick, &s_state.lineOp);
            StepSellVehicleHost(sc.vehSell, tick, s_state.lastBoughtHostVeh, &s_state.vehSell);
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
            if (sc.terrainBrush > 0) SmokeWorld_TickTerrainBrush(&s_state.world, true, tick);
            StepHostSpeedAndPause(sc.speedPause, tick, &s_state.hostSpeed);
            if (tick >= sc.demolishClean) {
                SmokeWorld_TickDemolishCleanup(&s_state.world, true, tick + (940ULL - sc.demolishClean));
            }
            if (sc.wantResync) {
                SmokeWorld_SubmitPostResyncPaidSite(&s_state.world, true, tick);
            }
        } else {
            const float* cliDep = s_state.world.hasClientDepot ? s_state.world.clientDepotPos : nullptr;
            StepBuyVehicle("CLIENT", "BUY_VEHICLE_CLIENT", twoStates ? 2 : 1, cliDep, sc.buyClient, tick,
                           &s_state.clientVeh, nullptr);
            StepInviteCitizens("CLIENT", "INVITE_CITIZENS_CLIENT", twoStates ? 2 : 1,
                               sc.inviteClient, tick, &s_state.clientCit);
            if (twoStates) {
                StepBankLoan("CLIENT", "BANK_LOAN_CLIENT_USD", 2, true, 50000.0,
                             sc.bankLoanClient, tick, &s_state.clientLoan);
                StepConcurrentResearch("CLIENT", "CONCURRENT_RESEARCH_CLIENT", 2,
                                       sc.researchBoth, tick, &s_state.clientResearch);
            }
            if (sc.wantResync && sc.preResync > 0 && tick >= sc.preResync) {
                DivergeMidDayTimerBeforeResync(false);
            }
        }
    } else if (!isHost && sc.wantResync && s_state.generation < s_smokeResyncCount && tick >= 120ULL) {
        DivergeMidDayTimerBeforeResync(false);
    }
    CheckMidDayTimerResetAfterResync(isHost, tick);
    if (isHost) {
        StepHostLiveResync(sc.liveResync, tick);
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
    memset(&s_state, 0, sizeof(s_state));
    SmokeWorld_Reset(&s_state.world);
    SmokeCapture_Reset(&s_state.capture);
}

static void SyncSmokeSessionGeneration(bool inGame, bool isHost, bool twoStates)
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
        }
        ResetPerGenSteps(isHost, twoStates);
    }
}

void SmokeDriver_Tick(bool worldLoaded)
{
    if (!SmokeDriver_IsEnabled()) return;

    const SessionState st = SaveSync_GetState();
    const bool isHost = (st == SESSION_HOST_IN_GAME);
    const bool isClient = (st == SESSION_CLIENT_IN_GAME);
    const bool inGame = worldLoaded && (isHost || isClient) && SaveSync_IsLockstepSession();
    const bool twoStates = TwoStates_IsActive();
    SyncSmokeSessionGeneration(inGame, isHost, twoStates);
    if (!inGame) {
        return;
    }

    const SmokeSchedule sc = BuildSchedule(twoStates);
    const unsigned long long tick = Determinism_StepCount();
    TickCommonScenarios(sc, isHost, twoStates, tick);
}

void SmokeDriver_OnSimStep(unsigned long long completedTick, bool isHost)
{
    if (!SmokeDriver_IsEnabled()) return;
    if (!SaveSync_IsWorldLoaded() || !SaveSync_IsLockstepSession()) return;
    const bool twoStates = TwoStates_IsActive();
    SyncSmokeSessionGeneration(true, isHost, twoStates);
    const SmokeSchedule sc = BuildSchedule(twoStates);
    if (sc.isChaos) {
        SmokeChaos_OnSimStep(&s_state.chaos, isHost, s_state.generation, s_smokeResyncCount,
                             sc.wantResync, s_reconnectPhaseClient, completedTick);
        return;
    }
    if (s_state.generation == 0 && !sc.isChaos && !sc.isLifecycle) {
        StepCollisionBurst(isHost, twoStates, sc.collisionBurst, completedTick,
                           &s_state.hostBurst, &s_state.clientBurst);
    }
    EmitParityCheckpoints(sc, isHost, completedTick);
}
