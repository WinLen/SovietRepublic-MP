// SPDX-License-Identifier: GPL-3.0-only
// See smoke_driver.h.
#include "smoke_driver.h"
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

#include <stdio.h>
#include <string.h>
#include <wchar.h>

enum SmokeStepPhase {
    SMOKE_PENDING = 0,
    SMOKE_SUBMITTED = 1,
    SMOKE_DONE = 2,
};

struct SmokeBasicStep {
    int phase;
    int beforeA;
    double beforeRubB;
    int expectedId;
    wchar_t prevName[64];
};

struct SmokeSpeedStep {
    int stage; // 0=pending, 1=pausing, 2=resuming_speed2, 3=done
    bool observedPaused;
    ULONGLONG stageStartMs;
    unsigned long long resumeBaseTick;
};

struct SmokeDriverState {
    bool hasEnteredGame;
    bool wasInGame;
    int generation;
    bool discoveryLogged;
    bool resyncTriggered;
    bool resyncVerified;
    SmokeBasicStep hostVeh;
    SmokeBasicStep hostCit;
    SmokeBasicStep hostTransfer;
    SmokeBasicStep hostResearch;
    SmokeBasicStep hostRename;
    SmokeBasicStep hostRenameRestore;
    SmokeSpeedStep hostSpeed;
    SmokeBasicStep clientVeh;
    SmokeBasicStep clientCit;
    SmokeBasicStep clientResearch;
};

static INIT_ONCE s_envOnce = INIT_ONCE_STATIC_INIT;
static bool s_smokeEnabled = false;
static bool s_smokeResyncEnabled = false;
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
    return TRUE;
}

static void EnsureSmokeEnvInit()
{
    InitOnceExecuteOnce(&s_envOnce, InitSmokeEnvCallback, nullptr, nullptr);
}

static void ResetPerGenSteps()
{
    s_state.discoveryLogged = false;
    memset(&s_state.hostVeh, 0, sizeof(s_state.hostVeh));
    memset(&s_state.hostCit, 0, sizeof(s_state.hostCit));
    memset(&s_state.hostTransfer, 0, sizeof(s_state.hostTransfer));
    memset(&s_state.hostResearch, 0, sizeof(s_state.hostResearch));
    memset(&s_state.hostRename, 0, sizeof(s_state.hostRename));
    memset(&s_state.hostRenameRestore, 0, sizeof(s_state.hostRenameRestore));
    memset(&s_state.hostSpeed, 0, sizeof(s_state.hostSpeed));
    memset(&s_state.clientVeh, 0, sizeof(s_state.clientVeh));
    memset(&s_state.clientCit, 0, sizeof(s_state.clientCit));
    memset(&s_state.clientResearch, 0, sizeof(s_state.clientResearch));
}

static bool ReadPtrVecCountSeH(const BYTE* vecAddr, int* outCount)
{
    *outCount = 0;
    if (!vecAddr) return false;
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        const uintptr_t beg = *reinterpret_cast<const uintptr_t*>(vecAddr);
        const uintptr_t end = *reinterpret_cast<const uintptr_t*>(vecAddr + sizeof(uintptr_t));
        if (beg == 0 && end == 0) {
            ok = true;
        } else if (IsPointerLikeX64(beg) && end >= beg && ((end - beg) % sizeof(uintptr_t)) == 0u) {
            const uintptr_t count = (end - beg) / sizeof(uintptr_t);
            if (count <= 2000000u) {
                *outCount = static_cast<int>(count);
                ok = true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static bool ReadWorldEntityCounts(int* outVehCount, int* outCitCount)
{
    if (outVehCount) *outVehCount = 0;
    if (outCitCount) *outCitCount = 0;
    if (!s_exeBase) return false;
    int veh = 0;
    int cit = 0;
    const bool okVeh = ReadPtrVecCountSeH(s_exeBase + VEC_VEHICLES_BEGIN_RVA, &veh);
    const bool okCit = ReadPtrVecCountSeH(s_exeBase + WORLD_RVA + WORLD_CITIZENS_OFFSET, &cit);
    if (outVehCount) *outVehCount = veh;
    if (outCitCount) *outCitCount = cit;
    return okVeh && okCit;
}

static void LogSmokeAct(const char* step, const char* role, const char* status, const char* detail)
{
    DiagLog_Printf("SMOKE", "[SMOKE_ACT] step=%s role=%s status=%s detail=%s",
                   step, role, status, detail ? detail : "");
}

static void LogSmokeDiscovery(const char* role)
{
    int vehCount = 0;
    int citCount = 0;
    (void)ReadWorldEntityCounts(&vehCount, &citCount);
    double rubWest = 0.0;
    double rubEast = 0.0;
    if (TwoStates_IsActive()) {
        rubWest = TwoStates_GetRubles(1);
        rubEast = TwoStates_GetRubles(2);
    } else if (s_exeBase) {
        (void)SafeReadPod(s_exeBase + WORLD_RVA + WORLD_RUB_OFFSET, &rubWest);
    }
    DiagLog_Printf("SMOKE", "[SMOKE_DISCOVERY] role=%s mode=%d vehCount=%d citCount=%d rubWest=%.0f rubEast=%.0f",
                   role, TwoStates_GetMode(), vehCount, citCount, rubWest, rubEast);
}

static int FindFirstUnunlockedTech(int stateOwner)
{
    for (int techId = 1; techId <= 31; ++techId) {
        if (!TwoStates_IsTechUnlocked(stateOwner, techId)) return techId;
    }
    return 0;
}

static void StepBuyVehicle(const char* role, const char* stepName, int stateOwner,
                           unsigned long long submitTick, unsigned long long verifyTick,
                           unsigned long long tick, SmokeBasicStep* st)
{
    if (st->phase == SMOKE_DONE) return;
    if (st->phase == SMOKE_PENDING && tick >= submitTick) {
        int vehCount = 0;
        (void)ReadWorldEntityCounts(&vehCount, nullptr);
        st->beforeA = vehCount;
        unsigned typeIdx = 0;
        char script[64] = {};
        double priceRub = 0.0;
        char diag[128] = {};
        if (Purchase_SubmitSmokeVehicleForOwner(stateOwner, &typeIdx, script, sizeof(script), &priceRub,
                                                diag, sizeof(diag))) {
            st->phase = SMOKE_SUBMITTED;
            char detail[160] = {};
            _snprintf_s(detail, sizeof(detail), _TRUNCATE, "type=%u,script=%s,rub=%.0f", typeIdx, script, priceRub);
            LogSmokeAct(stepName, role, "SUBMITTED", detail);
        } else {
            st->phase = SMOKE_DONE;
            LogSmokeAct(stepName, role, "SKIPPED", diag[0] ? diag : "no_eligible_depot_or_type");
        }
        return;
    }
    if (st->phase == SMOKE_SUBMITTED && tick >= verifyTick) {
        int vehCount = 0;
        (void)ReadWorldEntityCounts(&vehCount, nullptr);
        st->phase = SMOKE_DONE;
        char detail[64] = {};
        _snprintf_s(detail, sizeof(detail), _TRUNCATE, "veh=%d->%d", st->beforeA, vehCount);
        LogSmokeAct(stepName, role, (vehCount > st->beforeA) ? "VERIFIED" : "FAILED", detail);
    }
}

static void StepInviteCitizens(const char* role, const char* stepName, int stateOwner,
                               unsigned long long submitTick, unsigned long long verifyTick,
                               unsigned long long tick, SmokeBasicStep* st)
{
    if (st->phase == SMOKE_DONE) return;
    if (st->phase == SMOKE_PENDING && tick >= submitTick) {
        int citCount = 0;
        (void)ReadWorldEntityCounts(nullptr, &citCount);
        st->beforeA = citCount;
        int freeFlats = 0;
        if (GameCalls_SubmitSmokeInviteCitizens(stateOwner, 2u, &freeFlats)) {
            st->phase = SMOKE_SUBMITTED;
            char detail[64] = {};
            _snprintf_s(detail, sizeof(detail), _TRUNCATE, "mode=2,freeFlats=%d", freeFlats);
            LogSmokeAct(stepName, role, "SUBMITTED", detail);
        } else {
            st->phase = SMOKE_DONE;
            LogSmokeAct(stepName, role, "SKIPPED", "no_eligible_residential");
        }
        return;
    }
    if (st->phase == SMOKE_SUBMITTED && tick >= verifyTick) {
        int citCount = 0;
        (void)ReadWorldEntityCounts(nullptr, &citCount);
        st->phase = SMOKE_DONE;
        char detail[64] = {};
        _snprintf_s(detail, sizeof(detail), _TRUNCATE, "cit=%d->%d", st->beforeA, citCount);
        LogSmokeAct(stepName, role, (citCount > st->beforeA) ? "VERIFIED" : "FAILED", detail);
    }
}

static void StepHostStateTransfer(unsigned long long tick, SmokeBasicStep* st)
{
    if (st->phase == SMOKE_DONE) return;
    if (st->phase == SMOKE_PENDING && tick >= 210ULL) {
        if (!TwoStates_IsActive()) {
            st->phase = SMOKE_DONE;
            LogSmokeAct("STATE_TRANSFER", "HOST", "SKIPPED", "one_state_mode");
            return;
        }
        int freeMoney = 0;
        if (s_exeBase &&
            SafeReadPod(s_exeBase + WORLD_RVA + WORLD_UNLIMITED_MONEY_OFFSET, &freeMoney) &&
            freeMoney != 0) {
            st->phase = SMOKE_DONE;
            LogSmokeAct("STATE_TRANSFER", "HOST", "SKIPPED", "unlimited_money_mode");
            return;
        }
        const double westBefore = TwoStates_GetRubles(1);
        const double eastBefore = TwoStates_GetRubles(2);
        const double amt = (westBefore >= 10000.0) ? 10000.0 : ((westBefore >= 100.0) ? 100.0 : 0.0);
        if (amt <= 0.0) {
            st->phase = SMOKE_DONE;
            LogSmokeAct("STATE_TRANSFER", "HOST", "SKIPPED", "insufficient_west_rubles");
            return;
        }
        st->beforeRubB = eastBefore;
        TwoStates_RequestTransfer(amt, 0.0);
        st->phase = SMOKE_SUBMITTED;
        char detail[64] = {};
        _snprintf_s(detail, sizeof(detail), _TRUNCATE, "rub=%.0f,from=1,to=2", amt);
        LogSmokeAct("STATE_TRANSFER", "HOST", "SUBMITTED", detail);
        return;
    }
    if (st->phase == SMOKE_SUBMITTED && tick >= 240ULL) {
        const double westNow = TwoStates_GetRubles(1);
        const double eastNow = TwoStates_GetRubles(2);
        st->phase = SMOKE_DONE;
        char detail[96] = {};
        _snprintf_s(detail, sizeof(detail), _TRUNCATE, "east=%.0f->%.0f,west=%.0f",
                    st->beforeRubB, eastNow, westNow);
        LogSmokeAct("STATE_TRANSFER", "HOST", (eastNow > st->beforeRubB) ? "VERIFIED" : "FAILED", detail);
    }
}

static void StepConcurrentResearch(const char* role, const char* stepName, int stateOwner,
                                   unsigned long long tick, SmokeBasicStep* st)
{
    if (st->phase == SMOKE_DONE) return;
    if (st->phase == SMOKE_PENDING && tick >= 270ULL) {
        if (!TwoStates_IsActive()) {
            st->phase = SMOKE_DONE;
            LogSmokeAct(stepName, role, "SKIPPED", "one_state_mode");
            return;
        }
        const int existingActive = TwoStates_GetActiveTech(stateOwner);
        if (existingActive > 0) {
            st->phase = SMOKE_DONE;
            char detail[48] = {};
            _snprintf_s(detail, sizeof(detail), _TRUNCATE, "already_researching=%d", existingActive);
            LogSmokeAct(stepName, role, "SKIPPED", detail);
            return;
        }
        const int techId = FindFirstUnunlockedTech(stateOwner);
        if (techId <= 0) {
            st->phase = SMOKE_DONE;
            LogSmokeAct(stepName, role, "SKIPPED", "all_techs_unlocked");
            return;
        }
        if (!Commands_Capturing()) {
            st->phase = SMOKE_DONE;
            LogSmokeAct(stepName, role, "FAILED", "commands_not_capturing");
            return;
        }
        LsResearchCommand rc = { stateOwner, techId, 0.0f };
        Commands_Submit(LS_CMD_RESEARCH, &rc, sizeof(rc));
        st->expectedId = techId;
        st->phase = SMOKE_SUBMITTED;
        char detail[64] = {};
        _snprintf_s(detail, sizeof(detail), _TRUNCATE, "owner=%d,tech=%d", stateOwner, techId);
        LogSmokeAct(stepName, role, "SUBMITTED", detail);
        return;
    }
    if (st->phase == SMOKE_SUBMITTED && tick >= 300ULL) {
        const int activeTech = TwoStates_GetActiveTech(stateOwner);
        const bool unlocked = TwoStates_IsTechUnlocked(stateOwner, st->expectedId);
        st->phase = SMOKE_DONE;
        char detail[64] = {};
        _snprintf_s(detail, sizeof(detail), _TRUNCATE, "owner=%d,active=%d,expected=%d",
                    stateOwner, activeTech, st->expectedId);
        LogSmokeAct(stepName, role, (activeTech == st->expectedId || unlocked) ? "VERIFIED" : "FAILED", detail);
    }
}

static void StepHostCityRename(unsigned long long tick, SmokeBasicStep* renameSt, SmokeBasicStep* restoreSt)
{
    if (renameSt->phase == SMOKE_PENDING && tick >= 330ULL) {
        int cityCount = 0;
        wchar_t curName[64] = {};
        (void)Rename_ReadSmokeCityName(0, curName, _countof(curName), &cityCount);
        if (cityCount <= 0) {
            renameSt->phase = SMOKE_DONE;
            restoreSt->phase = SMOKE_DONE;
            LogSmokeAct("CITY_RENAME", "HOST", "SKIPPED", "no_cities");
            return;
        }
        if (Rename_SubmitSmokeCityRename(0, L"SmokeTestCity", renameSt->prevName, _countof(renameSt->prevName))) {
            renameSt->phase = SMOKE_SUBMITTED;
            LogSmokeAct("CITY_RENAME", "HOST", "SUBMITTED", "idx=0,new=SmokeTestCity");
        } else {
            renameSt->phase = SMOKE_DONE;
            restoreSt->phase = SMOKE_DONE;
            LogSmokeAct("CITY_RENAME", "HOST", "FAILED", "idx=0,submit_failed");
        }
        return;
    }
    if (renameSt->phase == SMOKE_SUBMITTED && tick >= 360ULL) {
        wchar_t curName[64] = {};
        int cityCount = 0;
        const bool readOk = Rename_ReadSmokeCityName(0, curName, _countof(curName), &cityCount);
        const bool matched = readOk && (wcscmp(curName, L"SmokeTestCity") == 0);
        renameSt->phase = SMOKE_DONE;
        LogSmokeAct("CITY_RENAME", "HOST", matched ? "VERIFIED" : "FAILED", "idx=0,target=SmokeTestCity");
        if (renameSt->prevName[0] != L'\0') {
            if (Rename_SubmitSmokeCityRename(0, renameSt->prevName, nullptr, 0)) {
                restoreSt->phase = SMOKE_SUBMITTED;
                LogSmokeAct("CITY_RENAME_RESTORE", "HOST", "SUBMITTED", "idx=0");
            } else {
                restoreSt->phase = SMOKE_DONE;
                LogSmokeAct("CITY_RENAME_RESTORE", "HOST", "FAILED", "idx=0,submit_failed");
            }
        } else {
            restoreSt->phase = SMOKE_DONE;
            LogSmokeAct("CITY_RENAME_RESTORE", "HOST", "SKIPPED", "empty_prev_name");
        }
        return;
    }
    if (restoreSt->phase == SMOKE_SUBMITTED && tick >= 390ULL) {
        wchar_t curName[64] = {};
        int cityCount = 0;
        const bool readOk = Rename_ReadSmokeCityName(0, curName, _countof(curName), &cityCount);
        const bool restored = readOk && (wcscmp(curName, renameSt->prevName) == 0);
        restoreSt->phase = SMOKE_DONE;
        LogSmokeAct("CITY_RENAME_RESTORE", "HOST", restored ? "VERIFIED" : "FAILED", "idx=0");
    }
}

static void StepHostSpeedAndPause(unsigned long long tick, SmokeSpeedStep* st)
{
    if (st->stage == 3) return;
    if (st->stage == 0 && tick >= 420ULL) {
        Determinism_RequestSpeed(0);
        st->stage = 1;
        st->observedPaused = false;
        st->stageStartMs = GetTickCount64();
        LogSmokeAct("SPEED_AND_PAUSE", "HOST", "SUBMITTED", "req_pause");
        return;
    }
    bool paused = false;
    int speed = 1;
    Determinism_SessionSpeed(&paused, &speed);
    const ULONGLONG elapsed = GetTickCount64() - st->stageStartMs;
    if (st->stage == 1) {
        if (paused) st->observedPaused = true;
        if ((st->observedPaused && elapsed >= 1500ULL) || elapsed >= 3000ULL) {
            Determinism_RequestSpeed(2);
            st->stage = 2;
            st->stageStartMs = GetTickCount64();
            st->resumeBaseTick = tick;
        }
        return;
    }
    if (st->stage == 2) {
        if (st->observedPaused && !paused && speed == 2 && tick > st->resumeBaseTick) {
            st->stage = 3;
            char detail[64] = {};
            _snprintf_s(detail, sizeof(detail), _TRUNCATE, "paused_then_speed2,ticks=%llu->%llu",
                        st->resumeBaseTick, tick);
            LogSmokeAct("SPEED_AND_PAUSE", "HOST", "VERIFIED", detail);
        } else if (elapsed >= 5000ULL) {
            st->stage = 3;
            char detail[96] = {};
            _snprintf_s(detail, sizeof(detail), _TRUNCATE, "obsPaused=%d,paused=%d,speed=%d,tick=%llu",
                        st->observedPaused ? 1 : 0, paused ? 1 : 0, speed, tick);
            LogSmokeAct("SPEED_AND_PAUSE", "HOST", "FAILED", detail);
        }
    }
}

static void StepHostLiveResync(unsigned long long tick)
{
    if (!s_smokeResyncEnabled) return;
    if (!s_state.resyncTriggered && s_state.generation == 0 && s_state.hostSpeed.stage == 3 && tick >= 480ULL) {
        s_state.resyncTriggered = true;
        char detail[48] = {};
        _snprintf_s(detail, sizeof(detail), _TRUNCATE, "gen0_tick%llu", tick);
        LogSmokeAct("LIVE_RESYNC", "HOST", "SUBMITTED", detail);
        SaveSync_RequestResync();
        return;
    }
    if (s_state.resyncTriggered && !s_state.resyncVerified && s_state.generation >= 1 && tick >= 90ULL) {
        s_state.resyncVerified = true;
        char detail[32] = {};
        _snprintf_s(detail, sizeof(detail), _TRUNCATE, "gen%d", s_state.generation);
        LogSmokeAct("LIVE_RESYNC", "HOST", "VERIFIED", detail);
    }
}

static void TickHostScenario(unsigned long long tick)
{
    if (s_state.generation == 0) {
        if (!s_state.discoveryLogged && tick >= 60ULL) {
            s_state.discoveryLogged = true;
            LogSmokeDiscovery("HOST");
        }
        StepBuyVehicle("HOST", "BUY_VEHICLE_HOST", 1, 90ULL, 120ULL, tick, &s_state.hostVeh);
        StepInviteCitizens("HOST", "INVITE_CITIZENS_HOST", 1, 150ULL, 180ULL, tick, &s_state.hostCit);
        StepHostStateTransfer(tick, &s_state.hostTransfer);
        StepConcurrentResearch("HOST", "CONCURRENT_RESEARCH_HOST", 1, tick, &s_state.hostResearch);
        StepHostCityRename(tick, &s_state.hostRename, &s_state.hostRenameRestore);
        StepHostSpeedAndPause(tick, &s_state.hostSpeed);
    }
    StepHostLiveResync(tick);
}

static void TickClientScenario(unsigned long long tick)
{
    if (s_state.generation != 0) return;
    if (!s_state.discoveryLogged && tick >= 60ULL) {
        s_state.discoveryLogged = true;
        LogSmokeDiscovery("CLIENT");
    }
    StepBuyVehicle("CLIENT", "BUY_VEHICLE_CLIENT", 2, 125ULL, 155ULL, tick, &s_state.clientVeh);
    StepInviteCitizens("CLIENT", "INVITE_CITIZENS_CLIENT", 2, 185ULL, 215ULL, tick, &s_state.clientCit);
    StepConcurrentResearch("CLIENT", "CONCURRENT_RESEARCH_CLIENT", 2, tick, &s_state.clientResearch);
}

void SmokeDriver_SetExeBase(const unsigned char* exeBase)
{
    s_exeBase = exeBase;
}

bool SmokeDriver_IsEnabled()
{
    EnsureSmokeEnvInit();
    return s_smokeEnabled;
}

void SmokeDriver_ResetForTest()
{
    memset(&s_state, 0, sizeof(s_state));
}

void SmokeDriver_Tick(bool worldLoaded)
{
    if (!SmokeDriver_IsEnabled()) return;

    const SessionState st = SaveSync_GetState();
    const bool isHost = (st == SESSION_HOST_IN_GAME);
    const bool isClient = (st == SESSION_CLIENT_IN_GAME);
    const bool inGame = worldLoaded && (isHost || isClient) && SaveSync_IsLockstepSession();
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
        ResetPerGenSteps();
    }

    const unsigned long long tick = Determinism_StepCount();
    if (isHost) {
        TickHostScenario(tick);
    } else {
        TickClientScenario(tick);
    }
}
