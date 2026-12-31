// SPDX-License-Identifier: GPL-3.0-only
// See smoke_scenarios_world.h.
#include "smoke_scenarios_world.h"
#include "smoke_scenarios_capture.h"
#include "achievements.h"
#include "smoke_driver.h"
#include "smoke_world_probe.h"
#include "smoke_chaos_poison.h"
#include "settings_sync.h"
#include "save_sync.h"
#include "two_states.h"
#include "../core/c3d_guards.h"
#include "../core/diag_log.h"
#include "../core/engine_rva.h"
#include "../core/safe_mem.h"
#include "../determinism/determinism.h"
#include "../determinism/held_frame.h"
#include "../determinism/sim_patches.h"
#include "../determinism/state_hash.h"
#include "../world_sync/vehicles/vehicle_soft_sync.h"
#include "../lockstep/brush_tools.h"
#include "../lockstep/building_switches.h"
#include "../lockstep/cargo_settings.h"
#include "../lockstep/commands.h"
#include "../lockstep/game_calls.h"
#include "../lockstep/hover_tools.h"
#include "../lockstep/line_accept.h"
#include "../lockstep/lockstep_net.h"
#include "../lockstep/purchase.h"
#include "../lockstep/route_tools.h"
#include "../lockstep/source_slots.h"
#include "../lockstep/switch_common.h"
#include "../world_sync/buildings/build_mode.h"
#include "../world_sync/buildings/build_sync.h"
#include "../world_sync/buildings/demolish_hook.h"
#include "../world_sync/buildings/placement_collision.h"
#include "../world_sync/networks/road_sync.h"

#include <math.h>
#include <memory>
#include <stdio.h>
#include <string.h>

#ifndef BLD_CAT_RESIDENTIAL
#define BLD_CAT_RESIDENTIAL 2
#endif

static void LogWorldAct(int gen, unsigned long long tick, const char* step, const char* role,
                        const char* status, const char* detail)
{
    SmokeProbe_LogAct(step, role, status, gen, tick, detail);
}

static const unsigned char* s_worldExeBase = nullptr;
static bool s_cat6LshiftArmed = false;

bool SaveSync_CheckRoadDlcAllowed(int category, int typeId, const char* toolName = nullptr);

static void FormatDlcMaskCsv(unsigned int mask, char* out, size_t cap)
{
    if (!out || cap == 0u) return;
    out[0] = '\0';
    for (int d = 1; d <= 8; ++d) {
        if ((mask & (1u << (d - 1))) == 0u) continue;
        char tok[16] = {};
        _snprintf_s(tok, sizeof(tok), _TRUNCATE, "%sdlc%d", out[0] ? "," : "", d);
        strncat_s(out, cap, tok, _TRUNCATE);
    }
}

static void RestoreDlcMasks(unsigned int hostMask, unsigned int cliMask)
{
    if (hostMask == 0u && cliMask == 0u) {
        SaveSync_SetTestDlcLists(nullptr, nullptr);
        return;
    }
    char hCsv[64] = {};
    char cCsv[64] = {};
    FormatDlcMaskCsv(hostMask, hCsv, sizeof(hCsv));
    FormatDlcMaskCsv(cliMask, cCsv, sizeof(cCsv));
    SaveSync_SetTestDlcLists(hCsv, cCsv);
}

struct SmokeWave2State {
    int f1Phase; // 0=pending, 1=armed, 2=done
    bool f1Armed;
    unsigned char f1OrigWireframe;
    unsigned char f1OrigGridSnap;
    unsigned char f1OrigNearSnap;
    unsigned long long f1DriftFixesBefore;

    int coResPhase;
    int coResTryIdx;
    int coResBldBefore;
    int coResCandCount;
    float coResCands[4][3];
    unsigned long long coResSubmitTick;
    unsigned long long coResVerifiedTick;
    char coResType[64];
    bool hasCoResBlueprint;
    float coResPos[3];
    int coResCat;

    int coMovePhase; // 0=pending, 1=wait_place, 2=wait_setting_readback, 3=wait_complete_citizens, 4=done
    int coMoveTryIdx;
    int coMoveBldBefore;
    int coMoveCandCount;
    float coMoveCands[4][3];
    unsigned long long coMoveStartTick;
    unsigned long long coMoveStageTick;
    unsigned long long coMoveDoneProgTick;
    char coMoveType[64];
    float coMovePos[3];
    int coMoveCat;
    unsigned char coMoveHasSoviet;

    int constrGuardPhase; // 0=pending, 1=wait_verify, 2=done
    unsigned long long constrGuardSubmitTick;
    bool constrGuardClampOk;
    bool constrGuardInviteSub;
    bool constrGuardRelocSub;

    bool demolRuleChecked;
    bool demolRuleModified;
    int demolOrigRule;

    int pausedDemoPhase;
    int pausedDemoBldBefore;
    unsigned long long pausedDemoTick;
    ULONGLONG pausedDemoSubmitMs;

    int pausedCancelPhase; // 0=pending, 1=wait_demol_site, 2=wait_dup_drain, 3=wait_cancel_drain, 4=done
    unsigned long long pausedCancelTick;
    ULONGLONG pausedCancelStageMs;
    float pausedCancelTimer;
    bool pausedCancelHookUiOk;
    bool pausedCancelDedupOk;
    bool pausedCancelEb1Masked;
    bool pausedCancelEb0Cap;
};

static SmokeWave2State s_wave2 = {};

struct SmokeAdversarialWaveState {
    int coPhase;
    unsigned long long coWaitTick;
    unsigned long long coPtr;
    unsigned long long coSiteA;
    unsigned long long coSiteB;
    unsigned long long coBeforeFirst;
    unsigned long long coScrubBefore;
    bool coPlacedOffice;
    float coOfficePos[3];
    int coOfficeCat;
    float coSitePosA[3];
    int coSiteCatA;
    float coSitePosB[3];
    int coSiteCatB;
    bool coSlotSub;
    unsigned long long coSlotBld;
    unsigned long long coSlotOrig;
    unsigned long long coSlotNew;
    float coCands[4][3];
    int coCandCount;
    int coRetryCount;
    char coType[64];
    char coResType[64];

    int linePhase;
    unsigned long long lineWaitTick;
    unsigned long long lineDeadlineTick;
    int lineBeforeCount;
    int lineK0Before;
    int lineK1Before;
    unsigned long long linePtr;
    unsigned long long vehA;
    unsigned long long vehB;
    unsigned char lineOldPub;
    unsigned char lineNewPub;
    int lineOldMeasure;
    int lineNewMeasure;
    bool lineVehCopied;
    bool lineBoughtVehB;
    unsigned long long lineCleanupTick;

    int railSigPhase;
    unsigned long long railSigWaitTick;
    float railMidPos[3];
    float sigPos[3];
    bool railSigPlaced;

    int openWinHostPhase;
    int openWinCliPhase;
    unsigned long long openWinArmTick;
    unsigned long long openWinStartTick;
    unsigned long long openWinBeforeBldPtr;
    float openWinCands[4][3];
    int openWinCandCount;
    int openWinCandIdx;
    char openWinSmallType[64];
    bool openWinPlacedOk;
    float openWinPos[3];
    int openWinCat;

    int facPhase;
    unsigned long long facWaitTick;
    float facFcMid[3];
    float facRoadMid[3];
    bool facFcBuilt;
    bool facFcFound;
    int facOrigDir;
    RoadSyncRoadLink facFcLink;

    int autoConnPhase; // 0=pending, 1=wait_bldA, 2=wait_bldB_and_seg, 3=hold_live_parity, 4=done
    int autoConnNetCat;
    int autoConnBld0;
    int autoConnBldAfterA;
    int autoConnSeg0;
    int autoConnSegAfterA;
    int autoConnCatA;
    int autoConnCatB;
    bool autoConnGotA;
    bool autoConnGotB;
    float autoConnPosA[3];
    float autoConnPosB[3];
    float autoConnOutA[3];
    float autoConnOutB[3];
    char autoConnType[64];
    unsigned long long autoConnWaitTick;
    unsigned long long autoConnCleanupTick;

    int ctrlSupPhase; // 0=pending, 1=wait_prep, 2=wait_bldB, 3=settle_check, 4=done
    int ctrlSupNetCat;
    int ctrlSupBld0;
    int ctrlSupRoadBeforePrep;
    int ctrlSupBldBeforeB;
    int ctrlSupRoadsBeforeB;
    int ctrlSupPathsBeforeB;
    int ctrlSupPipesBeforeB;
    int ctrlSupConvBeforeB;
    int ctrlSupFcBeforeB;
    int ctrlSupCatA;
    int ctrlSupCatB;
    bool ctrlSupGotA;
    bool ctrlSupGotB;
    float ctrlSupPosA[3];
    float ctrlSupPosB[3];
    float ctrlSupRoadA[3];
    float ctrlSupRoadB[3];
    float ctrlSupRoadMid[3];
    float ctrlSupOutA[3];
    float ctrlSupOutB[3];
    char ctrlSupType[64];
    unsigned long long ctrlSupWaitTick;
    unsigned long long ctrlSupSubmitMs;
    bool vehOwnerShiftDone;
};

static SmokeAdversarialWaveState s_adv = {};

struct SmokeFarmFieldsState {
    int phase; // 0=init+place_big, 1=wait_big+place_road_cli, 2=wait_road_cli+place_small,
               // 3=wait_small+verify_dual_own+assign_stop, 4=verify_stop+cleanup, 5=verify_demolished, 6=done
    char bigType[64];
    char smallType[64];
    float hostBigCand[3];
    float hostSmallCand[3];
    float hostRoadA[3];
    float hostRoadMid[3];
    float hostRoadB[3];
    float cliSmallCand[3];
    float hostBigOut[3];
    float hostSmallOut[3];
    float cliSmallOut[3];
    int hostBigCat;
    int hostSmallCat;
    int cliSmallCat;
    bool gotHostBig;
    bool gotHostSmall;
    bool gotCliSmall;
    bool gotRoadStub;
    int roadsBeforeBig;
    int dRoadBig;
    int roadsBeforeSmall;
    int dRoadSmall;
    unsigned long long fastEmptySkips;
    unsigned long long fastShortlistHits;
    unsigned long long fastFullFallbacks;
    bool dualVecOk;
    bool twoStatesOwnOk;
    unsigned long long hostBigPtr;
    unsigned long long hostSmallPtr;
    unsigned long long cliSmallPtr;
    unsigned long long vehPtr;
    int vehId;
    int stopOwner;
    unsigned long long stopFieldPtr;
    unsigned stopsBefore;
    bool stopSubmitted;
    bool stopVerified;
    unsigned long long slotBldPtr;
    unsigned long long slotOrigSrc;
    int slotOwner;
    unsigned long long slotFieldPtr;
    bool slotSubmitted;
    bool slotVerified;
    bool cleanupSubmitted;
    unsigned long long waitTick;
    unsigned long long submitMs;
};

static SmokeFarmFieldsState s_farm = {};

static void RestoreF1WireframeIfArmed()
{
    if (!s_wave2.f1Armed || !s_worldExeBase) return;
    unsigned char* const exe = const_cast<unsigned char*>(s_worldExeBase);
    uintptr_t engine = 0;
    if (SafeReadPod(exe + ENGINE_RVA, &engine) && IsPointerLikeX64(engine)) {
        (void)SafeWritePod(reinterpret_cast<unsigned char*>(engine + 0x1Cu), s_wave2.f1OrigWireframe);
    }
    (void)SafeWritePod(exe + WORLD_RVA + WORLD_PICK_MODE_B_OFFSET, s_wave2.f1OrigGridSnap);
    (void)SafeWritePod(exe + WORLD_RVA + WORLD_PICK_MODE_A_OFFSET, s_wave2.f1OrigNearSnap);
    s_wave2.f1Armed = false;
}

struct SmokeDoRoadHealState {
    int phase; // 0=init, 1=wait_temp_do, 2=wait_link_debounce, 3=wait_unlink, 4=wait_demolish_do, 5=done
    bool placedTempDo;
    int doOwner;
    char doType[64];
    float doCand[3];
    float doPos[3];
    unsigned long long doPtr;
    int doId;
    unsigned long long targetPtr;
    int targetId;
    bool linkSubmitted;
    bool debounceVerified;
    unsigned char rebuildAfter;
    float debounceAfter;
    bool roadVehFound;
    bool roadVehActiveSegNonNull;
    bool roadVehNotBayDocked;
    unsigned roadVehId;
    unsigned long long waitTick;
    unsigned long long submitMs;
};

struct SmokeBldPickSteadyState {
    int phase; // 0=wait_initial_sweep, 1=observe_post_sweep_steady, 2=done
    bool patchActiveAtArm;
    unsigned long long armTick;
    unsigned long long armMatchedTick;
    unsigned long long armApplied;
    unsigned long long armBldStorageUpdated;
    unsigned long long lastInjectApplied;
    unsigned long long prevBatchesSent;
    unsigned long long prevSweepsCompleted;
    unsigned long long prevImmediateSweeps;
    unsigned long long periodicBatches;
    unsigned long long injectTick1;
    unsigned long long injectTick2;
    unsigned int injectCycles;
    unsigned int vehInjectedTotal;
    unsigned int bldInjectedTotal;
};

static SmokeDoRoadHealState s_doRoad = {};
static SmokeBldPickSteadyState s_bldPickSteady = {};

void SmokeWorld_Reset(SmokeWorldScenarios* s)
{
    if (!s) return;
    RestoreF1WireframeIfArmed();
    memset(&s_wave2, 0, sizeof(s_wave2));
    memset(&s_adv, 0, sizeof(s_adv));
    memset(&s_farm, 0, sizeof(s_farm));
    memset(&s_doRoad, 0, sizeof(s_doRoad));
    memset(&s_bldPickSteady, 0, sizeof(s_bldPickSteady));
    if ((s_cat6LshiftArmed || s->cat6Armed) && s_worldExeBase) {
        (void)SafeWritePod(const_cast<unsigned char*>(s_worldExeBase) + HUD_MOUSE_STATE_RVA + 0x2Au,
                           static_cast<unsigned char>(0u));
    }
    s_cat6LshiftArmed = false;
    if (s->dlcPwrArmed) {
        RestoreDlcMasks(s->dlcOrigHostMask, s->dlcOrigCliMask);
    }
    if (s->measToolArmed && s_worldExeBase) {
        unsigned char* w = const_cast<unsigned char*>(s_worldExeBase) + WORLD_RVA;
        (void)SafeWritePod(w + WORLD_SELECTED_TOOL_PTR_OFF, s->measSavedToolPtr);
        (void)SafeWritePod(const_cast<unsigned char*>(s_worldExeBase) + HUD_MOUSE_STATE_RVA + INPUT_KEY_ARRAY_BYTES,
                           static_cast<unsigned char>(0));
    }
    RoadSync_FreeSmokePedDragSnapshot(&s->pedDragSnap);
    memset(s, 0, sizeof(*s));
}

void SmokeWorld_SetExeBase(const unsigned char* exeBase)
{
    s_worldExeBase = exeBase;
    g_exeBase = const_cast<BYTE*>(exeBase);
}

static BuildMode MakeSmokeBuildMode(bool payRub, int autoSearchOverride = -1)
{
    BuildMode m = s_worldExeBase ? BuildMode_Read() : BuildMode{};
    m.rub = payRub ? 1 : 0;
    m.usd = 0;
    m.b00 = 0;
    m.b04 = 0;
    if (autoSearchOverride >= 0) {
        m.autoSearch = (autoSearchOverride != 0) ? 1u : 0u;
        m.hasAutoSearch = 1u;
    }
    return m;
}

static void SetDivergentCurveRadius(bool isHost)
{
    if (!s_worldExeBase) return;
    static const unsigned kMgrOffsets[2] = { WORLD_ROAD_MANAGER_OFFSET, WORLD_PED_MANAGER_OFFSET };
    const float curveVal = isHost ? 8.0f : 42.0f;
    for (int i = 0; i < 2; ++i) {
        uintptr_t mgrAddr = 0;
        if (SafeReadPod(s_worldExeBase + WORLD_RVA + kMgrOffsets[i], &mgrAddr) &&
            IsPointerLikeX64(static_cast<uint64_t>(mgrAddr))) {
            float existing = 0.0f;
            if (SafeReadPod(reinterpret_cast<const void*>(mgrAddr + NET_MGR_CURVE_OFFSET), &existing)) {
                (void)SafeWritePod(reinterpret_cast<void*>(mgrAddr + NET_MGR_CURVE_OFFSET), curveVal);
            }
        }
    }
}

void SmokeWorld_ApplyDivergentCamerasOnce(SmokeWorldScenarios* s, bool isHost, unsigned long long tick)
{
    if (!s || s->camerasDiverged) return;
    s->camerasDiverged = true;
    SetDivergentCurveRadius(isHost);
    const float hostPos[3]   = { -1800.0f, 140.0f, -1600.0f };
    const float hostLook[3]  = { -1700.0f,  10.0f, -1500.0f };
    const float cliPos[3]    = {  1800.0f, 280.0f,  1600.0f };
    const float cliLook[3]   = {  1700.0f,  10.0f,  1500.0f };
    const bool ok = TwoStates_ApplyCameraView(isHost ? hostPos : cliPos, isHost ? hostLook : cliLook);
    LogWorldAct(s->generation, tick, "DIVERGENT_CAMERAS", isHost ? "HOST" : "CLIENT",
                ok ? "VERIFIED" : "FAILED",
                isHost ? "pos=(-1800,140,-1600),curve=8" : "pos=(1800,280,1600),curve=42");
}

static void SubmitPlaceBuilding(const char* typeName, const float pos[3], bool payRubles,
                              int pickModes = 0, int autoSearchOverride = -1, int mirrored = 0)
{
    if (!typeName || !typeName[0] || !pos || !Commands_Capturing()) return;
    BuildSyncMsg m = {};
    m.kind = BUILD_SYNC_KIND_PLACE;
    m.mode = MakeSmokeBuildMode(payRubles, autoSearchOverride);
    strncpy_s(m.typeName, typeName, _TRUNCATE);
    m.x = m.cursorX = pos[0];
    m.y = m.cursorY = pos[1];
    m.z = m.cursorZ = pos[2];
    m.cursorRot = 0.0f;
    m.mirrored = mirrored ? 1 : 0;
    m.pickModes = pickModes;
    Commands_Submit(LS_CMD_PLACE, &m, sizeof(m));
}

static void SubmitDemolishBuilding(const float pos[3], int category, bool payRubles = true)
{
    if (!pos || !Commands_Capturing()) return;
    BuildSyncMsg m = {};
    m.kind = BUILD_SYNC_KIND_DEMOLISH;
    m.mode = MakeSmokeBuildMode(payRubles);
    m.x = pos[0];
    m.y = pos[1];
    m.z = pos[2];
    m.demolishCategory = category;
    // Match dialog-confirmed demolition (0x83DA42) so occupied/realistic buildings demolish reliably.
    m.demolishArgs[0] = 1;
    m.demolishArgs[1] = 1;
    m.demolishArgs[2] = 1;
    m.fromDialog424 = 1;
    Commands_Submit(LS_CMD_DEMOLISH, &m, sizeof(m));
}

void SmokeWorld_SubmitSetting(const float pos[3], int category, int fieldIdx, unsigned long long value)
{
    if (!pos || !Commands_Capturing()) return;
    SettingWire w = {};
    w.field = fieldIdx;
    w.category = category;
    w.pos[0] = pos[0];
    w.pos[1] = pos[1];
    w.pos[2] = pos[2];
    w.value = value;
    Commands_Submit(LS_CMD_SETTING, &w, sizeof(w));
}

static void StepPlaceNamedBuilding(int gen, int stateOwner, const char* stepName, const char* role,
                                   unsigned long long submitTick, unsigned long long tick,
                                   bool residential, const char* const* customNames, int customCount,
                                   int* phase, int* tryIdx, int* bldBefore,
                                   float cands[4][3], int* candCount,
                                   unsigned long long* clientSubmitMs,
                                   bool* outPlaced, float outPos[3], int* outCat, char outType[64])
{
    if (*phase == SW_DONE) return;
    if (*phase == SW_PENDING && tick >= submitTick) {
        static const char* const kDepotNames[] = {
            "road_depo", "road_depot", "road_depot_small", "road_depot_medium", "depot_road"
        };
        const bool foundType = customNames
            ? SmokeProbe_FindBuildingTypeInMenu(customNames, customCount, 0xFFFFFFFFu, outType, 64u)
            : (residential
                ? SmokeProbe_FindResidentialTypeInMenu(outType, 64u)
                : SmokeProbe_FindBuildingTypeInMenu(kDepotNames, 5, 0x0Eu, outType, 64u));
        if (!foundType) {
            *phase = SW_DONE;
            LogWorldAct(gen, tick, stepName, role, "FAILED",
                        customNames ? "no_frontline_type_in_menu"
                                    : (residential ? "no_res_type_in_menu" : "no_depot_type_in_menu"));
            return;
        }
        *candCount = SmokeProbe_FindClearBuildSites(stateOwner, false, residential ? 45.0f : 36.0f,
                                                    cands, nullptr, 4);
        if (*candCount <= 0) {
            *phase = SW_DONE;
            LogWorldAct(gen, tick, stepName, role, "FAILED", "no_clear_build_site");
            return;
        }
        StateSummary s = {};
        (void)SmokeProbe_ReadSummary(&s);
        *bldBefore = s.buildings;
        *tryIdx = 0;
        const int pickModes = (stateOwner == 1 && !residential) ? 2 : 0;
        const int autoSearchOverride = customNames ? -1 : 0;
        if (clientSubmitMs && strcmp(role, "CLIENT") == 0) *clientSubmitMs = GetTickCount64();
        SubmitPlaceBuilding(outType, cands[0], true, pickModes, autoSearchOverride);
        *phase = SW_SUBMITTED;
        char det[128] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "type=%s,at=(%.1f,%.1f),try=1/%d",
                    outType, cands[0][0], cands[0][2], *candCount);
        LogWorldAct(gen, tick, stepName, role, "SUBMITTED", det);
        return;
    }
    if (*phase == SW_SUBMITTED) {
        StateSummary s = {};
        (void)SmokeProbe_ReadSummary(&s);
        if (s.buildings > *bldBefore &&
            SmokeProbe_FindNewestBuildingNear(cands[*tryIdx], 24.0f, outPos, outCat)) {
            if (!customNames) {
                unsigned long long progBits = 0ULL;
                float prog = 1.0f;
                if (SmokeProbe_ReadBuildingFieldAtPos(outPos, *outCat, BLD_PROGRESS_OFFSET, 4u, &progBits)) {
                    uint32_t u32 = static_cast<uint32_t>(progBits);
                    memcpy(&prog, &u32, sizeof(prog));
                }
                if (prog < 1.0f) {
                    unsigned char hasSoviet = 1u;
                    if (s_worldExeBase) {
                        (void)SafeReadPod(s_worldExeBase + WORLD_RVA + WORLD_HAS_SOVIET_BORDER_OFFSET, &hasSoviet);
                    }
                    SmokeWorld_SubmitSetting(outPos, *outCat, 6, (hasSoviet != 0u) ? 65ULL : 265ULL);
                    SmokeWorld_SubmitSetting(outPos, *outCat, SETTINGS_FIELD_PAY, (hasSoviet != 0u) ? 1ULL : 0x100ULL);
                }
            }
            *outPlaced = true;
            *phase = SW_DONE;
            if (clientSubmitMs) SmokeProbe_EmitClientLatency(stepName, role, *clientSubmitMs);
            char det[128] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "type=%s,bld=%d->%d,pos=(%.1f,%.1f)",
                        outType, *bldBefore, s.buildings, outPos[0], outPos[2]);
            LogWorldAct(gen, tick, stepName, role, "VERIFIED", det);
            return;
        }
        if (tick >= submitTick + 25ULL + static_cast<unsigned long long>(*tryIdx) * 20ULL) {
            if (*tryIdx + 1 < *candCount) {
                *bldBefore = s.buildings;
                ++(*tryIdx);
                const int pickModes = (stateOwner == 1 && !residential) ? 2 : 0;
                const int autoSearchOverride = customNames ? -1 : 0;
                if (clientSubmitMs && strcmp(role, "CLIENT") == 0) *clientSubmitMs = GetTickCount64();
                SubmitPlaceBuilding(outType, cands[*tryIdx], true, pickModes, autoSearchOverride);
                return;
            }
            *phase = SW_DONE;
            char det[96] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "type=%s,bld=%d->%d", outType, *bldBefore, s.buildings);
            LogWorldAct(gen, tick, stepName, role, "FAILED", det);
        }
    }
}

static void StepPlaceRoleBuilding(int gen, int stateOwner, const char* stepName, const char* role,
                                  unsigned long long submitTick, unsigned long long tick,
                                  bool residential, int* phase, int* tryIdx, int* bldBefore,
                                  float cands[4][3], int* candCount,
                                  unsigned long long* clientSubmitMs,
                                  bool* outPlaced, float outPos[3], int* outCat, char outType[64])
{
    StepPlaceNamedBuilding(gen, stateOwner, stepName, role, submitTick, tick, residential,
                           nullptr, 0, phase, tryIdx, bldBefore, cands, candCount,
                           clientSubmitMs, outPlaced, outPos, outCat, outType);
}

void SmokeWorld_TickFrontlinePlacements(SmokeWorldScenarios* s, bool isHost, bool twoStates,
                                        unsigned long long tick)
{
    if (!s) return;
    if (isHost) {
        StepPlaceRoleBuilding(s->generation, 1, "PLACE_DEPOT_HOST", "HOST", 48ULL, tick, false,
                              &s->placeHostPhase, &s->placeHostTryIdx, &s->placeHostBldBefore,
                              s->placeHostCand, &s->placeHostCandCount, nullptr,
                              &s->hasHostDepot, s->hostDepotPos, &s->hostDepotCat, s->hostDepotType);
        if (s->placeHostPhase == SW_DONE) {
            static const char* const kFlDefenceNames[] = {
                "srwar_barracks_small", "srwar_barracks", "srwar_hq_tank",
                "srwar_hq_motor", "srwar_fob", "srwar_fort_dzot"
            };
            StepPlaceNamedBuilding(s->generation, 1, "FRONTLINE_PLACE_DEFENCE", "HOST", 78ULL, tick, false,
                                   kFlDefenceNames, 6,
                                   &s->flDefPhase, &s->flDefTryIdx, &s->flDefBldBefore,
                                   s->flDefCand, &s->flDefCandCount, nullptr,
                                   &s->hasFlDef, s->flDefPos, &s->flDefCat, s->flDefType);
        }
    } else {
        static const char* const kFlFactoryNames[] = {
            "frontline_equipment_factory_small", "frontline_ammo_light_factory_small",
            "frontline_ammo_heavy_factory_small", "frontline_steel_composite_factory_small",
            "frontline_equipment_factory"
        };
        StepPlaceNamedBuilding(s->generation, twoStates ? 2 : 1, "FRONTLINE_PLACE_FACTORY", "CLIENT", 84ULL, tick, false,
                               kFlFactoryNames, 5,
                               &s->flFacPhase, &s->flFacTryIdx, &s->flFacBldBefore,
                               s->flFacCand, &s->flFacCandCount, &s->flFacSubmitMs,
                               &s->hasFlFac, s->flFacPos, &s->flFacCat, s->flFacType);
    }
}

static void StepForeignRefused(SmokeWorldScenarios* s, unsigned long long tick)
{
    if (s->foreignRefusePhase == SW_DONE) return;
    if (s->foreignRefusePhase == SW_PENDING && tick >= 120ULL) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        s->foreignRefuseBefore = sum.buildings + sum.constructions;
        const float foreignPos[3] = { -1500.0f, 15.0f, -1500.0f };
        char smallType[64] = {};
        static const char* const kSmallNames[] = { "monument_lenin_1", "substation", "road_depot" };
        if (!SmokeProbe_FindBuildingTypeInMenu(kSmallNames, 3, 0x0Eu, smallType, sizeof(smallType))) {
            strncpy_s(smallType, "road_depot", _TRUNCATE);
        }
        SubmitPlaceBuilding(smallType, foreignPos, true);
        s->foreignRefusePhase = SW_SUBMITTED;
        LogWorldAct(s->generation, tick, "PLACE_FOREIGN_REFUSED", "CLIENT", "SUBMITTED", "target=(-1500,-1500)");
        return;
    }
    if (s->foreignRefusePhase == SW_SUBMITTED && tick >= 150ULL) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        const int nowTotal = sum.buildings + sum.constructions;
        s->foreignRefusePhase = SW_DONE;
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "bldPlusCon=%d->%d", s->foreignRefuseBefore, nowTotal);
        LogWorldAct(s->generation, tick, "PLACE_FOREIGN_REFUSED", "CLIENT",
                    (nowTotal <= s->foreignRefuseBefore) ? "VERIFIED" : "FAILED", det);
    }
}

static void StepBorderZonePlace(SmokeWorldScenarios* s, unsigned long long tick)
{
    if (s->borderPlacePhase == SW_DONE) return;
    if (s->borderPlacePhase == SW_PENDING && tick >= 155ULL) {
        static const char* const kSmallNames[] = {
            "monument_lenin_1", "monument", "road_depot", "road_depot_small"
        };
        char typeName[64] = {};
        if (!SmokeProbe_FindBuildingTypeInMenu(kSmallNames, 4, 0x0Eu, typeName, sizeof(typeName))) {
            s->borderPlacePhase = SW_DONE;
            LogWorldAct(s->generation, tick, "PLACE_BORDER_ZONE", "HOST", "FAILED", "no_type_in_menu");
            return;
        }
        s->borderCandCount = SmokeProbe_FindClearBuildSites(1, true, 30.0f, s->borderCand, nullptr, 4);
        if (s->borderCandCount <= 0) {
            s->borderPlacePhase = SW_DONE;
            LogWorldAct(s->generation, tick, "PLACE_BORDER_ZONE", "HOST", "FAILED", "no_border_site");
            return;
        }
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        s->borderPlaceBefore = sum.buildings;
        s->borderPlaceTryIdx = 0;
        SubmitPlaceBuilding(typeName, s->borderCand[0], true);
        s->borderPlacePhase = SW_SUBMITTED;
        char det[96] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "type=%s,at=(%.1f,%.1f)",
                    typeName, s->borderCand[0][0], s->borderCand[0][2]);
        LogWorldAct(s->generation, tick, "PLACE_BORDER_ZONE", "HOST", "SUBMITTED", det);
        return;
    }
    if (s->borderPlacePhase == SW_SUBMITTED &&
        tick >= 180ULL + static_cast<unsigned long long>(s->borderPlaceTryIdx) * 15ULL) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        if (sum.buildings > s->borderPlaceBefore &&
            SmokeProbe_FindNewestBuildingNear(s->borderCand[s->borderPlaceTryIdx], 24.0f,
                                              s->borderBldPos, &s->borderBldCat)) {
            s->hasBorderBld = true;
            s->borderPlacePhase = SW_DONE;
            char det[96] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "bld=%d->%d,x=%.1f",
                        s->borderPlaceBefore, sum.buildings, s->borderBldPos[0]);
            LogWorldAct(s->generation, tick, "PLACE_BORDER_ZONE", "HOST", "VERIFIED", det);
            return;
        }
        if (s->borderPlaceTryIdx + 1 < s->borderCandCount) {
            ++s->borderPlaceTryIdx;
            static const char* const kSmallNames[] = {
                "monument_lenin_1", "monument", "road_depot", "road_depot_small"
            };
            char typeName[64] = {};
            (void)SmokeProbe_FindBuildingTypeInMenu(kSmallNames, 4, 0x0Eu, typeName, sizeof(typeName));
            SubmitPlaceBuilding(typeName, s->borderCand[s->borderPlaceTryIdx], true);
            return;
        }
        s->borderPlacePhase = SW_DONE;
        LogWorldAct(s->generation, tick, "PLACE_BORDER_ZONE", "HOST", "FAILED", "refused_in_border_zone");
    }
}

static void StepRealisticConstruction(SmokeWorldScenarios* s, unsigned long long tick)
{
    if (s->constrStage >= 5) return;
    if (s->constrStage == 0 && tick >= 195ULL) {
        float cands[4][3] = {};
        if (SmokeProbe_FindClearBuildSites(1, false, 36.0f, cands, nullptr, 4) <= 0) {
            s->constrStage = 5;
            LogWorldAct(s->generation, tick, "PLACE_CONSTR_STOP_PAY", "HOST", "FAILED", "no_site");
            return;
        }
        memcpy(s->constrCand, cands[0], sizeof(s->constrCand));
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        s->constrBeforeCon = sum.constructions;
        s->constrBeforeBld = sum.buildings;
        static const char* const kNames[] = { "road_depot", "road_depot_small", "monument_lenin_1" };
        char typeName[64] = {};
        (void)SmokeProbe_FindBuildingTypeInMenu(kNames, 3, 0x0Eu, typeName, sizeof(typeName));
        SubmitPlaceBuilding(typeName, s->constrCand, false);
        s->constrStage = 1;
        LogWorldAct(s->generation, tick, "PLACE_CONSTR_STOP_PAY", "HOST", "SUBMITTED", "placed_realistic");
        return;
    }
    if (s->constrStage == 1 && tick >= 215ULL) {
        if (!SmokeProbe_FindNewestBuildingNear(s->constrCand, 24.0f, s->constrBldPos, &s->constrBldCat)) {
            s->constrStage = 5;
            LogWorldAct(s->generation, tick, "PLACE_CONSTR_STOP_PAY", "HOST", "FAILED", "site_not_placed");
            return;
        }
        s->hasConstrBld = true;
        SmokeWorld_SubmitSetting(s->constrBldPos, s->constrBldCat, SETTINGS_FIELD_STOP, 1ull);
        s->constrStage = 2;
        return;
    }
    if (s->constrStage == 2 && tick >= 232ULL) {
        unsigned long long stopped = 0;
        const bool readOk = SmokeProbe_ReadBuildingFieldAtPos(s->constrBldPos, s->constrBldCat, 0x879u, 1u, &stopped);
        if (!readOk || stopped == 0) {
            s->constrStage = 5;
            LogWorldAct(s->generation, tick, "PLACE_CONSTR_STOP_PAY", "HOST", "FAILED", "stop_flag_not_set");
            return;
        }
        SmokeWorld_SubmitSetting(s->constrBldPos, s->constrBldCat, SETTINGS_FIELD_PAY, 1ull);
        s->constrStage = 3;
        return;
    }
    if (s->constrStage == 3 && tick >= 255ULL) {
        unsigned long long progBits = 0;
        float prog = 0.0f;
        if (SmokeProbe_ReadBuildingFieldAtPos(s->constrBldPos, s->constrBldCat, 0x604u, 4u, &progBits)) {
            unsigned u32 = static_cast<unsigned>(progBits);
            memcpy(&prog, &u32, sizeof(prog));
        }
        s->constrStage = 5;
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "progress=%.2f", prog);
        LogWorldAct(s->generation, tick, "PLACE_CONSTR_STOP_PAY", "HOST", (prog >= 0.05f) ? "VERIFIED" : "FAILED", det);
    }
}

void SmokeWorld_TickBlock1(SmokeWorldScenarios* s, bool isHost, bool twoStates, bool fullProfile,
                           unsigned long long tick)
{
    if (!s) return;
    if (isHost) {
        StepPlaceRoleBuilding(s->generation, 1, "PLACE_DEPOT_HOST", "HOST", 70ULL, tick, false,
                              &s->placeHostPhase, &s->placeHostTryIdx, &s->placeHostBldBefore,
                              s->placeHostCand, &s->placeHostCandCount, nullptr,
                              &s->hasHostDepot, s->hostDepotPos, &s->hostDepotCat, s->hostDepotType);
        if (s->placeHostPhase == SW_DONE) {
            StepPlaceRoleBuilding(s->generation, 1, "PLACE_RESIDENTIAL_HOST", "HOST", 100ULL, tick, true,
                                  &s->hostResPhase, &s->hostResTryIdx, &s->hostResBldBefore,
                                  s->hostResCand, &s->hostResCandCount, nullptr,
                                  &s->hasHostRes, s->hostResPos, &s->hostResCat, s->hostResType);
        }
        if (twoStates && fullProfile) {
            StepBorderZonePlace(s, tick);
        }
        if (fullProfile) {
            StepRealisticConstruction(s, tick);
        }
    } else {
        StepPlaceRoleBuilding(s->generation, twoStates ? 2 : 1, "PLACE_DEPOT_CLIENT", "CLIENT", 90ULL, tick, false,
                              &s->placeClientPhase, &s->placeClientTryIdx, &s->placeClientBldBefore,
                              s->placeClientCand, &s->placeClientCandCount, &s->placeClientSubmitMs,
                              &s->hasClientDepot, s->clientDepotPos, &s->clientDepotCat, s->clientDepotType);
        if (twoStates) {
            StepForeignRefused(s, tick);
        }
    }
}

static void SubmitStraightSegment(int category, const float a[3], const float b[3],
                                  int typeId, int variant, const RoadSyncRoadLink* startLink,
                                  const RoadSyncRoadLink* startOwnLink = nullptr,
                                  int pointCount = 4, bool payRub = true,
                                  int autoSearchOverride = -1)
{
    auto msg = std::make_unique<RoadSyncMsg>();
    float adjA[3] = { a[0], a[1], a[2] };
    float adjB[3] = { b[0], b[1], b[2] };
    float sampledY = 0.0f;
    if (startOwnLink && startOwnLink->hasNode) {
        memcpy(adjA, startOwnLink->node, 12);
    } else if (TwoStates_SampleTerrainHeight(adjA[0], adjA[2], &sampledY)) {
        adjA[1] = sampledY;
    }
    if (TwoStates_SampleTerrainHeight(adjB[0], adjB[2], &sampledY)) adjB[1] = sampledY;

    msg->mode = MakeSmokeBuildMode(payRub, autoSearchOverride);
    msg->seg.category = category;
    msg->seg.typeId = typeId;
    msg->seg.variant = variant;
    msg->seg.curveValue = 1.0f;
    memcpy(msg->seg.startNode, adjA, 12);
    memcpy(msg->seg.endNode, adjB, 12);
    if (startLink) msg->seg.startLink = *startLink;
    if (startOwnLink) {
        msg->seg.startOwnLink = *startOwnLink;
        if (startOwnLink->hasNode) msg->seg.snapFlags |= 0x01u;
    }
    const int pts = (pointCount < 2) ? 2
        : (pointCount > ROAD_SYNC_MAX_POINTS ? ROAD_SYNC_MAX_POINTS : pointCount);
    msg->seg.pointCount = pts;
    for (int i = 0; i < pts; ++i) {
        const float t = static_cast<float>(i + 1) / static_cast<float>(pts + 1);
        msg->seg.points[i].pos[0] = adjA[0] + (adjB[0] - adjA[0]) * t;
        msg->seg.points[i].pos[2] = adjA[2] + (adjB[2] - adjA[2]) * t;
        msg->seg.points[i].pos[1] = TwoStates_SampleTerrainHeight(msg->seg.points[i].pos[0],
                                                                  msg->seg.points[i].pos[2], &sampledY)
            ? sampledY
            : (adjA[1] + (adjB[1] - adjA[1]) * t);
    }
    const size_t wireBytes = ROAD_SYNC_MSG_HEADER_BYTES + RoadSync_PointBytes(msg->seg.pointCount);
    Commands_Submit(LS_CMD_SEGMENT, msg.get(), wireBytes);
}

static void StepRoadBuild(SmokeWorldScenarios* s, unsigned long long b2Tick, unsigned long long tick)
{
    if (s->roadBuildPhase == SW_DONE) return;
    if (s->roadBuildPhase == SW_PENDING && b2Tick >= 270ULL) {
        float cands[4][3] = {};
        float perp[3] = { 1.0f, 0.0f, 0.0f };
        RoadSyncRoadLink sample = {};
        float mid[3] = {};
        if (!RoadSync_FindSmokeSampleSegment(ROAD_SYNC_CATEGORY_ROAD, 1, false,
                                             &sample, mid, perp, &s->roadTypeId, &s->roadVariant)) {
            (void)RoadSync_FindSmokeSampleSegment(ROAD_SYNC_CATEGORY_ROAD, 0, false,
                                                  &sample, mid, perp, &s->roadTypeId, &s->roadVariant);
        }
        // Start test segment as dirt road (typeId=0) so upgrading 0 -> 1 (gravel) always applies cleanly.
        s->roadTypeId = 0;
        s->roadVariant = 0;
        if (SmokeProbe_FindClearBuildSites(1, false, 40.0f, cands, nullptr, 4) <= 0) {
            s->roadBuildPhase = SW_DONE;
            LogWorldAct(s->generation, tick, "ROAD_BUILD_HOST", "HOST", "FAILED", "no_clear_road_site");
            return;
        }
        const float along[3] = { -perp[2], 0.0f, perp[0] };
        s->roadStart[0] = cands[0][0] - along[0] * 14.0f;
        s->roadStart[1] = cands[0][1];
        s->roadStart[2] = cands[0][2] - along[2] * 14.0f;
        s->roadEnd[0] = cands[0][0] + along[0] * 14.0f;
        s->roadEnd[1] = cands[0][1];
        s->roadEnd[2] = cands[0][2] + along[2] * 14.0f;
        s->roadMidPos[0] = cands[0][0];
        s->roadMidPos[1] = cands[0][1];
        s->roadMidPos[2] = cands[0][2];

        SmokeProbe_ReadNetCounts(&s->roadBeforeCount, nullptr);
        SubmitStraightSegment(ROAD_SYNC_CATEGORY_ROAD, s->roadStart, s->roadEnd,
                              s->roadTypeId, s->roadVariant, nullptr);
        s->roadBuildPhase = SW_SUBMITTED;
        LogWorldAct(s->generation, tick, "ROAD_BUILD_HOST", "HOST", "SUBMITTED", "28m_road_segment");
        return;
    }
    if (s->roadBuildPhase == SW_SUBMITTED && b2Tick >= 300ULL) {
        int nowRoads = 0;
        SmokeProbe_ReadNetCounts(&nowRoads, nullptr);
        s->roadBuildPhase = SW_DONE;
        s->hasBuiltRoad = (nowRoads > s->roadBeforeCount);
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "roads=%d->%d", s->roadBeforeCount, nowRoads);
        LogWorldAct(s->generation, tick, "ROAD_BUILD_HOST", "HOST", s->hasBuiltRoad ? "VERIFIED" : "FAILED", det);
    }
}

static void StepFootpathJoin(SmokeWorldScenarios* s, unsigned long long b2Tick, unsigned long long tick)
{
    if (s->pathJoinPhase == SW_DONE) return;
    if (s->pathJoinPhase == SW_PENDING && b2Tick >= 310ULL) {
        RoadSyncRoadLink link = {};
        if (!s->hasBuiltRoad ||
            !RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, s->roadMidPos, 30.0f, &link, nullptr, nullptr)) {
            s->pathJoinPhase = SW_DONE;
            LogWorldAct(s->generation, tick, "FOOTPATH_JOIN_ROAD", "HOST", "FAILED", "built_road_not_found");
            return;
        }
        const float ex = link.edgeB[0] - link.edgeA[0];
        const float ez = link.edgeB[2] - link.edgeA[2];
        const float len = sqrtf(ex * ex + ez * ez);
        const float px = (len > 0.01f) ? (-ez / len) : 1.0f;
        const float pz = (len > 0.01f) ? (ex / len) : 0.0f;
        float joinStart[3] = {
            (link.edgeA[0] + link.edgeB[0]) * 0.5f,
            (link.edgeA[1] + link.edgeB[1]) * 0.5f,
            (link.edgeA[2] + link.edgeB[2]) * 0.5f,
        };
        s->pathEnd[0] = joinStart[0] + px * 16.0f;
        s->pathEnd[1] = joinStart[1];
        s->pathEnd[2] = joinStart[2] + pz * 16.0f;
        int pathType = 0, pathVar = 0;
        RoadSyncRoadLink pSample = {};
        (void)RoadSync_FindSmokeSampleSegment(ROAD_SYNC_CATEGORY_PEDESTRIAN, 1, false,
                                              &pSample, nullptr, nullptr, &pathType, &pathVar);
        SmokeProbe_ReadNetCounts(nullptr, &s->pathBeforeCount);
        SubmitStraightSegment(ROAD_SYNC_CATEGORY_PEDESTRIAN, joinStart, s->pathEnd, pathType, pathVar, &link);
        s->pathJoinPhase = SW_SUBMITTED;
        LogWorldAct(s->generation, tick, "FOOTPATH_JOIN_ROAD", "HOST", "SUBMITTED", "mid_edge_join");
        return;
    }
    if (s->pathJoinPhase == SW_SUBMITTED && b2Tick >= 340ULL) {
        int nowPaths = 0;
        SmokeProbe_ReadNetCounts(nullptr, &nowPaths);
        s->pathJoinPhase = SW_DONE;
        s->hasBuiltPath = (nowPaths > s->pathBeforeCount);
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "paths=%d->%d", s->pathBeforeCount, nowPaths);
        LogWorldAct(s->generation, tick, "FOOTPATH_JOIN_ROAD", "HOST", s->hasBuiltPath ? "VERIFIED" : "FAILED", det);
    }
}

static bool SubmitHoverDemolishAtPos(int category, const float nodePos[3])
{
    if (!nodePos || !Commands_Capturing()) return false;
    LsDemolishHoverMsg d = {};
    d.m.category = category;
    d.m.mode = MakeSmokeBuildMode(true);
    memcpy(d.m.cursor, nodePos, 12);
    d.hover.nodeKind = 1;
    memcpy(d.hover.node, nodePos, 12);
    Commands_Submit(LS_CMD_NET_DEMOLISH, &d, sizeof(d));
    return true;
}

static bool SubmitDemolishSegment(int category, const RoadSyncRoadLink& link, bool hoverOnly)
{
    if (!Commands_Capturing()) return false;
    if (hoverOnly) {
        return SubmitHoverDemolishAtPos(category, link.edgeB);
    }
    RoadSyncDemolishMsg d = {};
    d.category = category;
    d.mode = MakeSmokeBuildMode(true);
    d.cursor[0] = (link.edgeA[0] + link.edgeB[0]) * 0.5f;
    d.cursor[1] = (link.edgeA[1] + link.edgeB[1]) * 0.5f;
    d.cursor[2] = (link.edgeA[2] + link.edgeB[2]) * 0.5f;
    d.hasRange = 1;
    memcpy(d.rangeA, link.edgeA, 12);
    memcpy(d.rangeB, link.edgeB, 12);
    d.pieceCount = 1;
    memcpy(d.pieces[0].segStart, link.edgeA, 12);
    memcpy(d.pieces[0].segEnd, link.edgeB, 12);
    d.pieces[0].segPointCount = link.edgePoints;
    Commands_Submit(LS_CMD_NET_DEMOLISH, &d, sizeof(d));
    return true;
}

static bool SubmitSmokeNetUpgradePiece(int category, const RoadSyncRoadLink& link, int newType,
                                          int dirFlag = -1, int oldType = -1, int oldVar = 0,
                                          int autoSearchOverride = -1)
{
    if (!Commands_Capturing()) return false;
    RoadSyncUpgradeMsg u = {};
    u.mode = MakeSmokeBuildMode(true, autoSearchOverride);
    u.category = category;
    u.newType = newType;
    u.newVariant = 0;
    u.pieceCount = 1;
    memcpy(u.pieces[0].segStart, link.edgeA, 12);
    memcpy(u.pieces[0].segEnd, link.edgeB, 12);
    u.pieces[0].segPointCount = link.edgePoints;
    u.pieces[0].rangeStart = -1;
    u.pieces[0].rangeEnd = link.edgePoints;
    u.pieces[0].oldType = oldType;
    u.pieces[0].oldVariant = oldVar;
    u.pieces[0].flag39c = dirFlag;
    Commands_Submit(LS_CMD_UPGRADE, &u, sizeof(u));
    return true;
}

static bool SubmitSmokeRoadUpgradePiece(const RoadSyncRoadLink& link, int newType,
                                          int dirFlag = -1, int oldType = -1, int oldVar = 0,
                                          int autoSearchOverride = -1)
{
    return SubmitSmokeNetUpgradePiece(ROAD_SYNC_CATEGORY_ROAD, link, newType, dirFlag, oldType, oldVar,
                                      autoSearchOverride);
}

static void StepRoadUpgradeAndDemolish(SmokeWorldScenarios* s, unsigned long long b2Tick, unsigned long long tick)
{
    if (s->roadUpgradePhase == SW_PENDING && b2Tick >= 345ULL) {
        RoadSyncRoadLink link = {};
        int curType = 0;
        if (!s->hasBuiltRoad ||
            !RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, s->roadMidPos, 35.0f, &link, &curType, nullptr)) {
            s->roadUpgradePhase = SW_DONE;
            LogWorldAct(s->generation, tick, "ROAD_UPGRADE_HOST", "HOST", "FAILED", "target_road_not_found");
        } else {
            StateSummary sum = {};
            (void)SmokeProbe_ReadSummary(&sum);
            s->roadNetHashBefore = sum.hashNetworks;
            (void)SubmitSmokeRoadUpgradePiece(link, (curType == 0) ? 1 : 2);
            s->roadUpgradePhase = SW_SUBMITTED;
            LogWorldAct(s->generation, tick, "ROAD_UPGRADE_HOST", "HOST", "SUBMITTED", "upgrade_piece");
        }
    } else if (s->roadUpgradePhase == SW_SUBMITTED && b2Tick >= 375ULL) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        s->roadUpgradePhase = SW_DONE;
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "netHashChanged=%d",
                    (sum.hashNetworks != s->roadNetHashBefore) ? 1 : 0);
        LogWorldAct(s->generation, tick, "ROAD_UPGRADE_HOST", "HOST",
                    (sum.hashNetworks != s->roadNetHashBefore) ? "VERIFIED" : "FAILED", det);
    }

    if (s->roadDemolishPhase == SW_PENDING && b2Tick >= 380ULL) {
        SmokeProbe_ReadNetCounts(&s->roadDemoBeforeRoads, &s->roadDemoBeforePaths);
        RoadSyncRoadLink link = {};
        int issued = 0;
        if (s->hasBuiltPath &&
            RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_PEDESTRIAN, s->pathEnd, 30.0f, &link, nullptr, nullptr)) {
            const float dAx = link.edgeA[0] - s->pathEnd[0];
            const float dAz = link.edgeA[2] - s->pathEnd[2];
            const float dBx = link.edgeB[0] - s->pathEnd[0];
            const float dBz = link.edgeB[2] - s->pathEnd[2];
            const float* hoverNodePos = ((dAx * dAx + dAz * dAz) <= (dBx * dBx + dBz * dBz)) ? link.edgeA : link.edgeB;
            if (SubmitHoverDemolishAtPos(ROAD_SYNC_CATEGORY_PEDESTRIAN, hoverNodePos)) ++issued;
        }
        if (s->hasBuiltRoad &&
            RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, s->roadStart, 18.0f, &link, nullptr, nullptr)) {
            if (SubmitDemolishSegment(ROAD_SYNC_CATEGORY_ROAD, link, false)) ++issued;
        }
        s->roadBurstStage = 1;
        s->roadDemolishPhase = issued > 0 ? SW_SUBMITTED : SW_DONE;
        if (issued > 0) LogWorldAct(s->generation, tick, "ROAD_DEMOLISH_CLEANUP", "HOST", "SUBMITTED", "demolish_rapid_burst");
        else LogWorldAct(s->generation, tick, "ROAD_DEMOLISH_CLEANUP", "HOST", "FAILED", "nothing_to_demolish");
    } else if (s->roadDemolishPhase == SW_SUBMITTED && s->roadBurstStage == 1 && b2Tick >= 382ULL) {
        s->roadBurstStage = 2;
        RoadSyncRoadLink link = {};
        if (s->hasBuiltPath &&
            RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_PEDESTRIAN, s->pathEnd, 20.0f, &link, nullptr, nullptr)) {
            SubmitHoverDemolishAtPos(ROAD_SYNC_CATEGORY_PEDESTRIAN, link.edgeA);
        }
        if (s->hasBuiltRoad &&
            RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, s->roadEnd, 18.0f, &link, nullptr, nullptr)) {
            SubmitDemolishSegment(ROAD_SYNC_CATEGORY_ROAD, link, false);
        }
    } else if (s->roadDemolishPhase == SW_SUBMITTED && s->roadBurstStage == 2 && b2Tick >= 384ULL) {
        s->roadBurstStage = 3;
        RoadSyncRoadLink link = {};
        if (s->hasBuiltPath &&
            RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_PEDESTRIAN, s->pathEnd, 20.0f, &link, nullptr, nullptr)) {
            SubmitDemolishSegment(ROAD_SYNC_CATEGORY_PEDESTRIAN, link, false);
        }
        if (s->hasBuiltRoad &&
            RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, s->roadMidPos, 18.0f, &link, nullptr, nullptr)) {
            SubmitDemolishSegment(ROAD_SYNC_CATEGORY_ROAD, link, false);
        }
    } else if (s->roadDemolishPhase == SW_SUBMITTED && b2Tick >= 415ULL) {
        int nowRoads = 0, nowPaths = 0;
        SmokeProbe_ReadNetCounts(&nowRoads, &nowPaths);
        s->roadDemolishPhase = SW_DONE;
        const bool reduced = (nowRoads < s->roadDemoBeforeRoads) || (nowPaths < s->roadDemoBeforePaths);
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "roads=%d->%d,paths=%d->%d",
                    s->roadDemoBeforeRoads, nowRoads, s->roadDemoBeforePaths, nowPaths);
        LogWorldAct(s->generation, tick, "ROAD_DEMOLISH_CLEANUP", "HOST", reduced ? "VERIFIED" : "FAILED", det);
    }
}

void SmokeWorld_TickBlock2Roads(SmokeWorldScenarios* s, bool isHost, bool twoStates,
                                unsigned long long block2Offset, unsigned long long tick)
{
    (void)twoStates;
    if (!s || !isHost) return;
    const unsigned long long b2Tick = tick + block2Offset;
    StepRoadBuild(s, b2Tick, tick);
    StepFootpathJoin(s, b2Tick, tick);
    StepRoadUpgradeAndDemolish(s, b2Tick, tick);
}

static const float* PickNearestLinkEndpoint(const RoadSyncRoadLink& link, const float refPos[3])
{
    const float dAx = link.edgeA[0] - refPos[0];
    const float dAz = link.edgeA[2] - refPos[2];
    const float dBx = link.edgeB[0] - refPos[0];
    const float dBz = link.edgeB[2] - refPos[2];
    return ((dAx * dAx + dAz * dAz) <= (dBx * dBx + dBz * dBz)) ? link.edgeA : link.edgeB;
}

static bool SameRoadLinkEndpoints(const RoadSyncRoadLink& a, const RoadSyncRoadLink& b)
{
    auto nearXZ = [](const float p[3], const float q[3]) {
        return fabsf(p[0] - q[0]) < 0.25f && fabsf(p[2] - q[2]) < 0.25f;
    };
    const bool same = nearXZ(a.edgeA, b.edgeA) && nearXZ(a.edgeB, b.edgeB);
    const bool rev = nearXZ(a.edgeA, b.edgeB) && nearXZ(a.edgeB, b.edgeA);
    return (same || rev) && (a.edgePoints == b.edgePoints);
}

static void CleanupSmokeJoinSignRoad(const SmokeRoadJoinSignStep* st)
{
    if (!st) return;
    const float probes[3][3] = {
        { st->actualMid[0], st->actualMid[1], st->actualMid[2] },
        { (st->seg1Start[0] + st->actualMid[0]) * 0.5f, st->actualMid[1], (st->seg1Start[2] + st->actualMid[2]) * 0.5f },
        { (st->actualMid[0] + st->seg2End[0]) * 0.5f, st->actualMid[1], (st->actualMid[2] + st->seg2End[2]) * 0.5f },
    };
    RoadSyncRoadLink sent[3] = {};
    int sentCount = 0;
    for (int i = 0; i < 3; ++i) {
        RoadSyncRoadLink link = {};
        if (!RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, probes[i], 14.0f, &link, nullptr, nullptr)) {
            continue;
        }
        bool dup = false;
        for (int j = 0; j < sentCount; ++j) {
            if (SameRoadLinkEndpoints(sent[j], link)) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        sent[sentCount++] = link;
        (void)SubmitDemolishSegment(ROAD_SYNC_CATEGORY_ROAD, link, false);
    }
}

static void FailRoadJoinSignPair(SmokeRoadJoinSignStep* st, int gen, unsigned long long tick,
                                 const char* role, const char* joinName, const char* signName,
                                 const char* reason)
{
    st->stage = 8;
    if (!st->joinVerified) LogWorldAct(gen, tick, joinName, role, "FAILED", reason);
    if (signName && signName[0]) LogWorldAct(gen, tick, signName, role, "FAILED", reason);
    CleanupSmokeJoinSignRoad(st);
}

static void StepRoadJoinBuildAndMerge(SmokeRoadJoinSignStep* st, int gen, int stateOwner, int candSlot,
                                      const char* role, const char* joinName, const char* signName,
                                      unsigned long long startTick, unsigned long long tick)
{
    if (st->stage == 0) {
        if (tick < startTick) return;
        float cands[4][3] = {};
        const int nCand = SmokeProbe_FindClearBuildSites(stateOwner, false, 44.0f, cands, nullptr, 4);
        if (nCand <= 0) {
            FailRoadJoinSignPair(st, gen, tick, role, joinName, signName, "no_clear_road_site");
            return;
        }
        const float* base = cands[candSlot % nCand];
        const float zBase = base[2] - 8.0f;
        st->alongDir[0] = 1.0f; st->alongDir[1] = 0.0f; st->alongDir[2] = 0.0f;
        st->perpDir[0] = 0.0f;  st->perpDir[1] = 0.0f;  st->perpDir[2] = 1.0f;
        st->seg1Start[0] = base[0] - 18.0f; st->seg1Start[1] = base[1]; st->seg1Start[2] = zBase;
        st->joinMid[0]   = base[0];         st->joinMid[1]   = base[1]; st->joinMid[2]   = zBase;
        st->seg2End[0]   = base[0] + 18.0f; st->seg2End[1]   = base[1]; st->seg2End[2]   = zBase;
        st->branchEnd[0] = base[0];         st->branchEnd[1] = base[1]; st->branchEnd[2] = zBase + 16.0f;
        memcpy(st->actualMid, st->joinMid, 12);
        st->beforeRoads = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        SubmitStraightSegment(ROAD_SYNC_CATEGORY_ROAD, st->seg1Start, st->seg2End, 1, 0, nullptr, nullptr, 8, true);
        st->waitTick = tick + 28ULL;
        st->stage = 1;
        LogWorldAct(gen, tick, joinName, role, "SUBMITTED", "build_road_t_junction_seam");
        return;
    }

    if (st->stage == 1) {
        const int nowRoads = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        if (nowRoads <= st->beforeRoads && tick < st->waitTick) return;
        if (nowRoads <= st->beforeRoads) {
            FailRoadJoinSignPair(st, gen, tick, role, joinName, signName, "main_road_not_built");
            return;
        }
        RoadSyncRoadLink mainLink = {};
        if (!RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, st->joinMid, 16.0f, &mainLink, nullptr, nullptr)) {
            FailRoadJoinSignPair(st, gen, tick, role, joinName, signName, "main_road_link_not_found");
            return;
        }
        const float tStart[3] = {
            (mainLink.edgeA[0] + mainLink.edgeB[0]) * 0.5f,
            (mainLink.edgeA[1] + mainLink.edgeB[1]) * 0.5f,
            (mainLink.edgeA[2] + mainLink.edgeB[2]) * 0.5f,
        };
        st->branchEnd[0] = tStart[0];
        st->branchEnd[1] = tStart[1];
        st->branchEnd[2] = tStart[2] + 16.0f;
        int pathType = 0, pathVar = 0;
        RoadSyncRoadLink pSample = {};
        (void)RoadSync_FindSmokeSampleSegment(ROAD_SYNC_CATEGORY_PEDESTRIAN, 1, false,
                                              &pSample, nullptr, nullptr, &pathType, &pathVar);
        st->beforeRoads = nowRoads;
        st->beforePaths = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_PEDESTRIAN);
        // Attach a perpendicular footpath at the midpoint: reliably splits A->B into A->M and M->B.
        SubmitStraightSegment(ROAD_SYNC_CATEGORY_PEDESTRIAN, tStart, st->branchEnd, pathType, pathVar, &mainLink, nullptr, 4);
        st->waitTick = tick + 28ULL;
        st->stage = 2;
        return;
    }

    if (st->stage == 2) {
        const int nowRoads = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        const int nowPaths = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_PEDESTRIAN);
        if ((nowRoads <= st->beforeRoads || nowPaths <= st->beforePaths) && tick < st->waitTick) return;
        if (nowRoads <= st->beforeRoads || nowPaths <= st->beforePaths) {
            FailRoadJoinSignPair(st, gen, tick, role, joinName, signName, "footpath_did_not_split_road");
            return;
        }
        const float branchMid[3] = {
            st->branchEnd[0],
            st->branchEnd[1],
            st->branchEnd[2] - 8.0f,
        };
        RoadSyncRoadLink branchLink = {};
        if (!RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_PEDESTRIAN, branchMid, 12.0f, &branchLink, nullptr, nullptr)) {
            FailRoadJoinSignPair(st, gen, tick, role, joinName, signName, "split_footpath_link_not_found");
            return;
        }
        // Read the exact ROAD seam node from the left split road segment (the road splits at pointIndex,
        // which can differ by 1-2m from the footpath start point).
        const float leftRoadMid[3] = {
            (st->seg1Start[0] + st->joinMid[0]) * 0.5f,
            st->joinMid[1],
            (st->seg1Start[2] + st->joinMid[2]) * 0.5f,
        };
        RoadSyncRoadLink leftRoadLink = {};
        if (!RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, leftRoadMid, 14.0f, &leftRoadLink, nullptr, nullptr)) {
            FailRoadJoinSignPair(st, gen, tick, role, joinName, signName, "split_road_half_not_found");
            return;
        }
        memcpy(st->actualMid, PickNearestLinkEndpoint(leftRoadLink, st->joinMid), 12);

        st->beforeRoads = nowRoads;
        st->beforePaths = nowPaths;
        // Demolish the footpath: leaves a real 2-edge road seam node at actualMid.
        (void)SubmitDemolishSegment(ROAD_SYNC_CATEGORY_PEDESTRIAN, branchLink, false);
        st->waitTick = tick + 28ULL;
        st->stage = 3;
        return;
    }

    if (st->stage == 3) {
        const int nowPaths = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_PEDESTRIAN);
        if (nowPaths >= st->beforePaths && tick < st->waitTick) return;
        if (nowPaths >= st->beforePaths) {
            FailRoadJoinSignPair(st, gen, tick, role, joinName, signName, "split_footpath_not_demolished");
            return;
        }
        st->beforeRoads = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        st->submitMs = GetTickCount64();
        if (!RouteTools_SubmitSmokeJoinHub(st->actualMid)) {
            FailRoadJoinSignPair(st, gen, tick, role, joinName, signName, "join_hub_submit_refused");
            return;
        }
        st->waitTick = tick + 28ULL;
        st->stage = 4;
    }
}

static void StepRoadSignPlaceToggleErase(SmokeRoadJoinSignStep* st, int gen, const char* role,
                                         const char* joinName, const char* signName,
                                         unsigned long long tick)
{
    if (st->stage == 4) {
        const int nowRoads = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        if (nowRoads >= st->beforeRoads && tick < st->waitTick) return;
        if (nowRoads >= st->beforeRoads) {
            FailRoadJoinSignPair(st, gen, tick, role, joinName, signName, "join_hub_did_not_merge");
            return;
        }
        SmokeProbe_EmitClientLatency(joinName, role, st->submitMs);
        st->joinVerified = true;
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "segs=%d->%d", st->beforeRoads, nowRoads);
        LogWorldAct(gen, tick, joinName, role, "VERIFIED", det);

        const float sidePos[3] = {
            st->alongDir[0] * 5.0f + st->perpDir[0] * 2.5f,
            0.0f,
            st->alongDir[2] * 5.0f + st->perpDir[2] * 2.5f,
        };
        st->beforeRoads = nowRoads;
        st->submitMs = GetTickCount64();
        if (!HoverTools_SubmitSmokeRoadSign("road_sign_car", st->actualMid, sidePos, false, st->signNodePos)) {
            FailRoadJoinSignPair(st, gen, tick, role, joinName, signName, "sign_place_submit_failed");
            return;
        }
        LogWorldAct(gen, tick, signName, role, "SUBMITTED", "place_road_sign_car");
        st->waitTick = tick + 28ULL;
        st->stage = 5;
        return;
    }

    if (st->stage == 5) {
        const int nowRoads = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        const bool hasSign = HoverTools_HasRoadSignNearPos(st->signNodePos, 10.0f);
        if ((!hasSign || nowRoads <= st->beforeRoads) && tick < st->waitTick) return;
        if (!hasSign || nowRoads <= st->beforeRoads) {
            FailRoadJoinSignPair(st, gen, tick, role, joinName, signName, "sign_not_placed");
            return;
        }
        SmokeProbe_EmitClientLatency(signName, role, st->submitMs);
        const float sideNeg[3] = {
            -(st->alongDir[0] * 5.0f + st->perpDir[0] * 2.5f),
            0.0f,
            -(st->alongDir[2] * 5.0f + st->perpDir[2] * 2.5f),
        };
        if (!HoverTools_SubmitSmokeRoadSign("road_sign_car", st->signNodePos, sideNeg, true, nullptr)) {
            FailRoadJoinSignPair(st, gen, tick, role, joinName, signName, "sign_toggle_submit_failed");
            return;
        }
        st->waitTick = tick + 16ULL;
        st->stage = 6;
        return;
    }

    if (st->stage == 6) {
        if (tick < st->waitTick) return;
        if (!HoverTools_HasRoadSignNearPos(st->signNodePos, 10.0f)) {
            FailRoadJoinSignPair(st, gen, tick, role, joinName, signName, "sign_missing_after_opposite_cursor2");
            return;
        }
        st->beforeRoads = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        const float zeroOff[3] = { 0.0f, 0.0f, 0.0f };
        if (!HoverTools_SubmitSmokeRoadSign("road_sign_erase", st->signNodePos, zeroOff, true, nullptr)) {
            FailRoadJoinSignPair(st, gen, tick, role, joinName, signName, "sign_erase_submit_failed");
            return;
        }
        st->waitTick = tick + 28ULL;
        st->stage = 7;
        return;
    }

    if (st->stage == 7) {
        const int nowRoads = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        const bool hasSign = HoverTools_HasRoadSignNearPos(st->signNodePos, 10.0f);
        if ((hasSign || nowRoads >= st->beforeRoads) && tick < st->waitTick) return;
        const bool ok = !hasSign && (nowRoads < st->beforeRoads);
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "segs=%d->%d,hasSign=%d",
                    st->beforeRoads, nowRoads, hasSign ? 1 : 0);
        LogWorldAct(gen, tick, signName, role, ok ? "VERIFIED" : "FAILED", det);
        CleanupSmokeJoinSignRoad(st);
        st->stage = 8;
    }
}

void SmokeWorld_TickRoadJoinAndSigns(SmokeWorldScenarios* s, bool isHost, bool twoStates,
                                     unsigned long long hostStartTick,
                                     unsigned long long clientStartTick,
                                     unsigned long long tick)
{
    if (!s) return;
    if (isHost && hostStartTick > 0ULL && s->hostJoinSign.stage < 8) {
        if (s->hostJoinSign.stage <= 3) {
            StepRoadJoinBuildAndMerge(&s->hostJoinSign, s->generation, 1, 0, "HOST",
                                      "ROAD_JOIN_HUB_HOST", "ROAD_SIGN_PLACE_TOGGLE_HOST",
                                      hostStartTick, tick);
        } else {
            StepRoadSignPlaceToggleErase(&s->hostJoinSign, s->generation, "HOST",
                                         "ROAD_JOIN_HUB_HOST", "ROAD_SIGN_PLACE_TOGGLE_HOST", tick);
        }
    }
    if (!isHost && clientStartTick > 0ULL && s->clientJoinSign.stage < 8) {
        const int owner = twoStates ? 2 : 1;
        if (s->clientJoinSign.stage <= 3) {
            StepRoadJoinBuildAndMerge(&s->clientJoinSign, s->generation, owner, 0, "CLIENT",
                                      "ROAD_JOIN_HUB_CLIENT", "ROAD_SIGN_PLACE_TOGGLE_CLIENT",
                                      clientStartTick, tick);
        } else {
            StepRoadSignPlaceToggleErase(&s->clientJoinSign, s->generation, "CLIENT",
                                         "ROAD_JOIN_HUB_CLIENT", "ROAD_SIGN_PLACE_TOGGLE_CLIENT", tick);
        }
    }
}

static bool ReadLocalWorldBuildMode(int outMode[4], unsigned char* outAuto)
{
    if (!s_worldExeBase) return false;
    const unsigned char* w = s_worldExeBase + WORLD_RVA;
    return SafeReadPod(w + BUILD_MODE_RUB_OFFSET, &outMode[0]) &&
           SafeReadPod(w + BUILD_MODE_USD_OFFSET, &outMode[1]) &&
           SafeReadPod(w + BUILD_MODE_B00_OFFSET, &outMode[2]) &&
           SafeReadPod(w + BUILD_MODE_B04_OFFSET, &outMode[3]) &&
           SafeReadPod(w + WORLD_AUTO_SEARCH_OFFICES_OFFSET, outAuto);
}

static void WriteLocalWorldBuildMode(const int mode[4], unsigned char autoSearch)
{
    if (!s_worldExeBase || Commands_IsApplyingRemote()) return;
    unsigned char* w = const_cast<unsigned char*>(s_worldExeBase) + WORLD_RVA;
    (void)SafeWritePod(w + BUILD_MODE_RUB_OFFSET, mode[0]);
    (void)SafeWritePod(w + BUILD_MODE_USD_OFFSET, mode[1]);
    (void)SafeWritePod(w + BUILD_MODE_B00_OFFSET, mode[2]);
    (void)SafeWritePod(w + BUILD_MODE_B04_OFFSET, mode[3]);
    (void)SafeWritePod(w + WORLD_AUTO_SEARCH_OFFICES_OFFSET, autoSearch);
}

static constexpr unsigned long long kConstrPreJoinGraceTicks = 2ULL;
static constexpr unsigned long long kConstrClientMaxWindowTicks = 160ULL;
static const int kConstrHostDivergeMode[4] = { 1, 0, 0, 0 };
static const int kConstrCliDivergeMode[4] = { 0, 0, 0, 0 };
static constexpr unsigned char kConstrHostDivergeAuto = 1u;
static constexpr unsigned char kConstrCliDivergeAuto = 0u;

static bool MatchesLocalWorldBuildMode(const int expectedMode[4], unsigned char expectedAuto)
{
    int curMode[4] = {};
    unsigned char curAuto = 255u;
    return ReadLocalWorldBuildMode(curMode, &curAuto) &&
           curMode[0] == expectedMode[0] &&
           curMode[1] == expectedMode[1] &&
           curMode[2] == expectedMode[2] &&
           curMode[3] == expectedMode[3] &&
           curAuto == expectedAuto;
}

static bool SaveAndDivergeWorldBuildMode(SmokeWorldScenarios* s, const int targetMode[4],
                                         unsigned char targetAuto)
{
    if (!s) return false;
    if (!s->constrModeSaved && ReadLocalWorldBuildMode(s->constrSavedMode, &s->constrSavedAuto)) {
        s->constrModeSaved = true;
    }
    if (!s->constrModeSaved) return false;
    WriteLocalWorldBuildMode(targetMode, targetAuto);
    return true;
}

static bool RestoreAndVerifyWorldBuildMode(SmokeWorldScenarios* s)
{
    if (!s || !s->constrModeSaved) return true;
    WriteLocalWorldBuildMode(s->constrSavedMode, s->constrSavedAuto);
    s->constrModeSaved = false;
    return MatchesLocalWorldBuildMode(s->constrSavedMode, s->constrSavedAuto);
}

static bool VerifyMergedConstrSiteAt(const float targetPos[3], SmokeRoadConstrSiteInfo* outSite)
{
    SmokeRoadConstrSiteInfo info = {};
    const bool found = SmokeProbe_ReadRoadConstrSiteAtPos(targetPos, 24.0f, &info);
    if (outSite) *outSite = info;
    return found && info.sitePtr != 0ULL &&
           info.payRub == 1u && info.payUsd == 0u &&
           info.autoStop == 1u && info.ownerSlot == 1;
}

static void EmitConstrBmodVerdict(SmokeWorldScenarios* s, const char* stepName, const char* role,
                                  unsigned long long tick, int segsBefore, int segsAfter,
                                  bool merged, const int expectedMode[4], unsigned char expectedAuto,
                                  const float sitePos[3])
{
    const bool intact = !s->constrModeSaved || MatchesLocalWorldBuildMode(expectedMode, expectedAuto);
    SmokeRoadConstrSiteInfo site = {};
    const bool siteOk = merged && VerifyMergedConstrSiteAt(sitePos, &site);
    const bool restored = RestoreAndVerifyWorldBuildMode(s);
    const bool ok = merged && intact && siteOk && restored;
    char det[128] = {};
    _snprintf_s(det, sizeof(det), _TRUNCATE,
                "segs=%d->%d,pay=%u/%u,auto=%u,own=%d,site=%d,intact=%d,rest=%d",
                segsBefore, segsAfter,
                static_cast<unsigned>(site.payRub), static_cast<unsigned>(site.payUsd),
                static_cast<unsigned>(site.autoStop), site.ownerSlot,
                site.sitePtr != 0ULL ? 1 : 0, intact ? 1 : 0, restored ? 1 : 0);
    LogWorldAct(s->generation, tick, stepName, role, ok ? "VERIFIED" : "FAILED", det);
}

static void TickRoadJoinConstrBmodClient(SmokeWorldScenarios* s, unsigned long long startTick,
                                         unsigned long long tick)
{
    if (s->constrClientStage == 0) {
        if (tick < startTick) return;
        float cands[4][3] = {};
        if (SmokeProbe_FindClearBuildSites(1, true, 44.0f, cands, nullptr, 4) <= 0) {
            s->constrClientStage = 3;
            LogWorldAct(s->generation, tick, "ROAD_JOIN_HUB_CONSTR_BMOD_CLIENT", "CLIENT",
                        "FAILED", "no_clear_border_site");
            return;
        }
        memcpy(s->constrCliTargetPos, cands[0], sizeof(s->constrCliTargetPos));
        const int baseNear = SmokeProbe_CountRoadSegsNearPos(s->constrCliTargetPos, 24.0f);
        s->constrCliBaseSegs = (baseNear >= 0) ? baseNear : 0;
        s->constrCliSawSplit = false;
        s->constrCliPreMergeSegs = 0;
        s->constrCliMergeTick = 0ULL;
        s->constrCliWaitEndTick = startTick + kConstrClientMaxWindowTicks;
        // Diverge BuildMode + WORLD+0xC838 from Stage 0 so both RoadSync and JoinHub are exercised.
        (void)SaveAndDivergeWorldBuildMode(s, kConstrCliDivergeMode, kConstrCliDivergeAuto);
        char det[96] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "border=(%.1f,%.1f),baseSegs=%d",
                    s->constrCliTargetPos[0], s->constrCliTargetPos[2], s->constrCliBaseSegs);
        LogWorldAct(s->generation, tick, "ROAD_JOIN_HUB_CONSTR_BMOD_CLIENT", "CLIENT", "SUBMITTED", det);
        s->constrClientStage = 1;
        return;
    }
    if (s->constrClientStage == 1) {
        const int nowNear = SmokeProbe_CountRoadSegsNearPos(s->constrCliTargetPos, 24.0f);
        if (nowNear >= 0) {
            if (!s->constrCliSawSplit) {
                if (nowNear >= s->constrCliBaseSegs + 2) {
                    s->constrCliSawSplit = true;
                    s->constrCliPreMergeSegs = nowNear;
                }
            } else if (nowNear >= s->constrCliBaseSegs + 2) {
                // Track 3 -> 2 transition (branch demolish) without firing prematurely before JoinHub.
                s->constrCliPreMergeSegs = nowNear;
            } else if (nowNear <= s->constrCliBaseSegs + 1) {
                // Only fires after JoinHub merges the two unpaid halves (2 -> 1).
                s->constrCliMergeTick = tick;
                s->constrClientStage = 2;
                return;
            }
        }
        if (tick >= s->constrCliWaitEndTick) {
            (void)RestoreAndVerifyWorldBuildMode(s);
            s->constrClientStage = 3;
            LogWorldAct(s->generation, tick, "ROAD_JOIN_HUB_CONSTR_BMOD_CLIENT", "CLIENT", "FAILED",
                        !s->constrCliSawSplit ? "client_timeout_waiting_split" : "client_timeout_waiting_merge");
        }
        return;
    }
    if (s->constrClientStage == 2) {
        if (tick < s->constrCliMergeTick + 2ULL) return;
        const int nowNear = SmokeProbe_CountRoadSegsNearPos(s->constrCliTargetPos, 24.0f);
        const bool merged = (nowNear >= 0 &&
                             nowNear <= s->constrCliBaseSegs + 1 &&
                             nowNear < s->constrCliPreMergeSegs);
        EmitConstrBmodVerdict(s, "ROAD_JOIN_HUB_CONSTR_BMOD_CLIENT", "CLIENT", tick,
                              s->constrCliPreMergeSegs, nowNear, merged,
                              kConstrCliDivergeMode, kConstrCliDivergeAuto, s->constrCliTargetPos);
        s->constrClientStage = 3;
    }
}

static void FailConstrJoinHost(SmokeWorldScenarios* s, unsigned long long tick, const char* reason)
{
    (void)RestoreAndVerifyWorldBuildMode(s);
    FailRoadJoinSignPair(&s->constrJoinBmod, s->generation, tick, "HOST",
                         "ROAD_JOIN_HUB_CONSTR_BMOD_HOST", nullptr, reason);
}

static void ComputeSplitHalfMids(const SmokeRoadJoinSignStep* st, float leftMid[3], float rightMid[3])
{
    leftMid[0] = (st->seg1Start[0] + st->actualMid[0]) * 0.5f;
    leftMid[1] = st->actualMid[1];
    leftMid[2] = (st->seg1Start[2] + st->actualMid[2]) * 0.5f;
    rightMid[0] = (st->actualMid[0] + st->seg2End[0]) * 0.5f;
    rightMid[1] = st->actualMid[1];
    rightMid[2] = (st->actualMid[2] + st->seg2End[2]) * 0.5f;
}

static bool SubmitSmokeRoadPlanStartUnpaid()
{
    if (!Commands_Capturing()) return false;
    RoadSyncPlanStartMsg m = {};
    m.category = ROAD_SYNC_CATEGORY_ROAD;
    m.exceptGroup = 0;
    m.dollars = 0;
    m.rubles = 0;
    m.count = 0;
    m.group = -1;
    // Create active unpaid road sites with autoSearch=0 so no Construction Office auto-assigns
    // into site+0x880..0x888 before JoinEdges (0x564AF0 -> 0x565058..0x565085), while Host's live
    // WORLD+0xB20=1 / WORLD+0xC838=1 is carried by JoinHub into CreateMergedSite (0x2F68C0).
    m.mode = MakeSmokeBuildMode(false, 0);
    Commands_Submit(LS_CMD_PLAN_START, &m, sizeof(m));
    return true;
}

static void LogConstrJoinEdgeDiag(int idx, uintptr_t edge)
{
    uintptr_t pBeg = 0, pEnd = 0, a0Beg = 0, a0End = 0, site = 0;
    int typeId = -1, varId = -1, flag1BC = -1;
    unsigned char planned = 255u, built = 255u;
    float len = -1.0f;
    (void)SafeReadPod(reinterpret_cast<const uintptr_t*>(edge + 0x08u), &pBeg);
    (void)SafeReadPod(reinterpret_cast<const uintptr_t*>(edge + 0x10u), &pEnd);
    (void)SafeReadPod(reinterpret_cast<const uintptr_t*>(edge + 0xA0u), &a0Beg);
    (void)SafeReadPod(reinterpret_cast<const uintptr_t*>(edge + 0xA8u), &a0End);
    (void)SafeReadPod(reinterpret_cast<const float*>(edge + 0x11Cu), &len);
    (void)SafeReadPod(reinterpret_cast<const int*>(edge + 0x120u), &typeId);
    (void)SafeReadPod(reinterpret_cast<const int*>(edge + 0x124u), &varId);
    (void)SafeReadPod(reinterpret_cast<const uintptr_t*>(edge + 0x138u), &site);
    (void)SafeReadPod(reinterpret_cast<const unsigned char*>(edge + 0x140u), &planned);
    (void)SafeReadPod(reinterpret_cast<const unsigned char*>(edge + 0x141u), &built);
    (void)SafeReadPod(reinterpret_cast<const int*>(edge + 0x1BCu), &flag1BC);
    const long long pts = (pEnd > pBeg) ? static_cast<long long>((pEnd - pBeg) / 24u) : 0LL;
    const long long a0Cnt = (a0End > a0Beg) ? static_cast<long long>((a0End - a0Beg) / 24u) : 0LL;
    float prog = -1.0f;
    unsigned char payRub = 255u, payUsd = 255u, autoStop = 255u, isDemo = 255u;
    long long coCnt = -1LL;
    if (IsPointerLikeX64(site)) {
        uintptr_t coBeg = 0, coEnd = 0;
        (void)SafeReadPod(reinterpret_cast<const float*>(site + 0x604u), &prog);
        (void)SafeReadPod(reinterpret_cast<const unsigned char*>(site + BLD_PAY_RUB_OFFSET), &payRub);
        (void)SafeReadPod(reinterpret_cast<const unsigned char*>(site + BLD_PAY_USD_OFFSET), &payUsd);
        (void)SafeReadPod(reinterpret_cast<const unsigned char*>(site + BLD_STOPPED_OFFSET), &autoStop);
        (void)SafeReadPod(reinterpret_cast<const uintptr_t*>(site + 0x880u), &coBeg);
        (void)SafeReadPod(reinterpret_cast<const uintptr_t*>(site + 0x888u), &coEnd);
        (void)SafeReadPod(reinterpret_cast<const unsigned char*>(site + 0xEA8u), &isDemo);
        coCnt = (coEnd >= coBeg) ? static_cast<long long>((coEnd - coBeg) / 8u) : -2LL;
    }
    DiagLog_Printf("SMOKE",
                   "[SMOKE_JOIN_DIAG] e%d=%llX pts=%lld t=%d/%d f1BC=%d a0=%lld len=%.1f "
                   "plan=%u built=%u site=%llX prog=%.3f pay=%u/%u auto=%u co=%lld demo=%u",
                   idx, static_cast<unsigned long long>(edge), pts, typeId, varId, flag1BC, a0Cnt, len,
                   static_cast<unsigned>(planned), static_cast<unsigned>(built),
                   static_cast<unsigned long long>(site), prog,
                   static_cast<unsigned>(payRub), static_cast<unsigned>(payUsd),
                   static_cast<unsigned>(autoStop), coCnt, static_cast<unsigned>(isDemo));
}

static void LogConstrJoinHubFailureDiag(const float nodePos[3])
{
    if (!s_worldExeBase || !nodePos) return;
    const unsigned __int64 world = reinterpret_cast<unsigned __int64>(s_worldExeBase + WORLD_RVA);
    const unsigned __int64 node = RouteTools_FindNetworkNodeByPosForTest(world, nodePos, nullptr);
    if (!IsPointerLikeX64(node)) {
        DiagLog_Printf("SMOKE", "[SMOKE_JOIN_DIAG] node=0 at (%.1f,%.1f)", nodePos[0], nodePos[2]);
        return;
    }
    uintptr_t eBeg = 0, eEnd = 0;
    (void)SafeReadPod(reinterpret_cast<const uintptr_t*>(node + 0x28u), &eBeg);
    (void)SafeReadPod(reinterpret_cast<const uintptr_t*>(node + 0x30u), &eEnd);
    const size_t cnt = (IsPointerLikeX64(eBeg) && eEnd > eBeg) ? static_cast<size_t>((eEnd - eBeg) / 8u) : 0u;
    for (size_t i = 0; i < cnt && i < 2u; ++i) {
        uintptr_t edge = 0;
        if (SafeReadPod(reinterpret_cast<const uintptr_t*>(eBeg + i * 8u), &edge) && IsPointerLikeX64(edge)) {
            LogConstrJoinEdgeDiag(static_cast<int>(i), edge);
        }
    }
}

static bool BothSplitHalvesHaveConstrSites(const SmokeRoadJoinSignStep* st,
                                           unsigned long long* outLeftPtr = nullptr,
                                           unsigned long long* outRightPtr = nullptr)
{
    float leftMid[3] = {};
    float rightMid[3] = {};
    ComputeSplitHalfMids(st, leftMid, rightMid);
    SmokeRoadConstrSiteInfo leftSite = {};
    SmokeRoadConstrSiteInfo rightSite = {};
    const bool okL = SmokeProbe_ReadRoadConstrSiteAtPos(leftMid, 12.0f, &leftSite);
    const bool okR = SmokeProbe_ReadRoadConstrSiteAtPos(rightMid, 12.0f, &rightSite);
    if (outLeftPtr) *outLeftPtr = leftSite.sitePtr;
    if (outRightPtr) *outRightPtr = rightSite.sitePtr;
    return okL && okR &&
           leftSite.sitePtr != 0ULL && rightSite.sitePtr != 0ULL &&
           leftSite.sitePtr != rightSite.sitePtr;
}

static void StepConstrRoadSeamBuild(SmokeWorldScenarios* s, unsigned long long startTick,
                                    unsigned long long tick)
{
    SmokeRoadJoinSignStep* st = &s->constrJoinBmod;
    if (st->stage == 0) {
        if (tick < startTick) return;
        float cands[4][3] = {};
        if (SmokeProbe_FindClearBuildSites(1, true, 44.0f, cands, nullptr, 4) <= 0) {
            FailConstrJoinHost(s, tick, "no_clear_road_site");
            return;
        }
        // Diverge Host BuildMode + WORLD+0xC838 from Stage 0 in border zone.
        (void)SaveAndDivergeWorldBuildMode(s, kConstrHostDivergeMode, kConstrHostDivergeAuto);
        const float* base = cands[0];
        st->alongDir[0] = 1.0f; st->alongDir[1] = 0.0f; st->alongDir[2] = 0.0f;
        st->perpDir[0] = 0.0f;  st->perpDir[1] = 0.0f;  st->perpDir[2] = 1.0f;
        st->seg1Start[0] = base[0] - 24.0f; st->seg1Start[1] = base[1]; st->seg1Start[2] = base[2];
        st->joinMid[0]   = base[0];         st->joinMid[1]   = base[1]; st->joinMid[2]   = base[2];
        st->seg2End[0]   = base[0] + 14.0f; st->seg2End[1]   = base[1]; st->seg2End[2]   = base[2];
        memcpy(st->actualMid, st->joinMid, 12);
        st->beforeRoads = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        // SOVIET64.exe AutoJoin (0x563B40 -> 0x563D42) skips auto-joining adjacent ROAD edges
        // whenever either edge has >= 120 (0x78) interior points, while manual JoinEdges (0x564AF0)
        // has no point-count limit. Two fresh planned gravel roads (122 pts + 4 pts) started via
        // LS_CMD_PLAN_START (0x54BF10) get seg+0x140=0, seg+0x141=0, and two active seg+0x138 sites.
        SubmitStraightSegment(ROAD_SYNC_CATEGORY_ROAD, st->seg1Start, st->joinMid,
                              1, 0, nullptr, nullptr, 122, false, 0);
        st->waitTick = tick + 28ULL;
        st->stage = 1;
        LogWorldAct(s->generation, tick, "ROAD_JOIN_HUB_CONSTR_BMOD_HOST", "HOST",
                    "SUBMITTED", "build_constr_border_road_seam");
        return;
    }
    if (st->stage == 1) {
        const int nowRoads = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        if (nowRoads <= st->beforeRoads && tick < st->waitTick) return;
        if (nowRoads <= st->beforeRoads) {
            FailConstrJoinHost(s, tick, "constr_seg1_not_built");
            return;
        }
        const float seg1Mid[3] = {
            (st->seg1Start[0] + st->joinMid[0]) * 0.5f,
            st->joinMid[1],
            (st->seg1Start[2] + st->joinMid[2]) * 0.5f,
        };
        RoadSyncRoadLink seg1Link = {};
        if (!RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, seg1Mid, 14.0f,
                                              &seg1Link, nullptr, nullptr)) {
            FailConstrJoinHost(s, tick, "constr_seg1_link_not_found");
            return;
        }
        memcpy(st->actualMid, PickNearestLinkEndpoint(seg1Link, st->joinMid), 12);
        RoadSyncRoadLink ownNodeLink = {};
        ownNodeLink.hasNode = 1;
        memcpy(ownNodeLink.node, st->actualMid, 12);
        st->beforeRoads = nowRoads;
        SubmitStraightSegment(ROAD_SYNC_CATEGORY_ROAD, st->actualMid, st->seg2End,
                              1, 0, nullptr, &ownNodeLink, 4, false, 0);
        st->waitTick = tick + 28ULL;
        st->stage = 2;
        return;
    }
    if (st->stage == 2) {
        const int nowRoads = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        if (nowRoads <= st->beforeRoads && tick < st->waitTick) return;
        if (nowRoads <= st->beforeRoads) {
            FailConstrJoinHost(s, tick, "constr_seg2_not_built");
            return;
        }
        if (!SubmitSmokeRoadPlanStartUnpaid()) {
            FailConstrJoinHost(s, tick, "constr_plan_start_submit_failed");
            return;
        }
        st->waitTick = tick + 28ULL;
        st->stage = 3;
        return;
    }
    if (st->stage == 3) {
        unsigned long long leftPtr = 0ULL;
        unsigned long long rightPtr = 0ULL;
        const bool sitesReady = BothSplitHalvesHaveConstrSites(st, &leftPtr, &rightPtr);
        if (!sitesReady && tick < st->waitTick) return;
        if (!sitesReady) {
            char det[96] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "constr_plan_sites_missing(L=%llX,R=%llX)",
                        leftPtr, rightPtr);
            FailConstrJoinHost(s, tick, det);
            return;
        }
        s->constrHostJoinReadyTick = tick + kConstrPreJoinGraceTicks;
        st->stage = 4;
    }
}

static void TickRoadJoinConstrBmodHost(SmokeWorldScenarios* s, unsigned long long startTick,
                                       unsigned long long tick)
{
    SmokeRoadJoinSignStep* st = &s->constrJoinBmod;
    if (st->stage >= 8) return;
    if (st->stage < 4) {
        StepConstrRoadSeamBuild(s, startTick, tick);
        return;
    }
    if (st->stage == 4) {
        if (tick < s->constrHostJoinReadyTick) return;
        const int nearBefore = SmokeProbe_CountRoadSegsNearPos(st->actualMid, 24.0f);
        st->beforeRoads = (nearBefore >= 0) ? nearBefore : SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        st->submitMs = GetTickCount64();
        if (!RouteTools_SubmitSmokeJoinHub(st->actualMid)) {
            LogConstrJoinHubFailureDiag(st->actualMid);
            FailConstrJoinHost(s, tick, "join_hub_submit_refused");
            return;
        }
        st->waitTick = tick + 28ULL;
        st->stage = 5;
        return;
    }
    if (st->stage == 5) {
        const int nearNow = SmokeProbe_CountRoadSegsNearPos(st->actualMid, 24.0f);
        const int nowRoads = (nearNow >= 0) ? nearNow : SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        if (nowRoads >= st->beforeRoads && tick < st->waitTick) return;
        const bool merged = (nowRoads >= 0 && nowRoads < st->beforeRoads);
        if (!merged) LogConstrJoinHubFailureDiag(st->actualMid);
        EmitConstrBmodVerdict(s, "ROAD_JOIN_HUB_CONSTR_BMOD_HOST", "HOST", tick,
                              st->beforeRoads, nowRoads, merged,
                              kConstrHostDivergeMode, kConstrHostDivergeAuto, st->actualMid);
        // Delay cleanup until demolishClean (tick 940) so AFTER_BLOCK4 parity verifies the live merged site.
        s->hasConstrJoinRoad = true;
        st->stage = 8;
    }
}

void SmokeWorld_TickRoadJoinConstrBmod(SmokeWorldScenarios* s, bool isHost,
                                       unsigned long long startTick,
                                       unsigned long long tick)
{
    if (!s || startTick == 0ULL) return;
    if (!isHost) {
        TickRoadJoinConstrBmodClient(s, startTick, tick);
        return;
    }
    TickRoadJoinConstrBmodHost(s, startTick, tick);
}

static void CopyOffsetTerrainSite(const float base[3], float dx, float dz, float outPos[3])
{
    outPos[0] = base[0] + dx;
    outPos[1] = base[1];
    outPos[2] = base[2] + dz;
    float h = 0.0f;
    if (TwoStates_SampleTerrainHeight(outPos[0], outPos[2], &h) && isfinite(h)) {
        outPos[1] = h;
    }
}

static bool IsSiteFarFromXZ(const float cand[3], const float other[3], float minDist)
{
    if (other[0] == 0.0f && other[2] == 0.0f) return true;
    const float dx = cand[0] - other[0];
    const float dz = cand[2] - other[2];
    return (dx * dx + dz * dz) >= (minDist * minDist);
}

static void PickDistinctTreeSite(const float cands[][3], int candCount, const float anchor[3],
                                 int owner, const float avoid0[3], const float avoid1[3],
                                 const float avoid2[3], const float avoid3[3], float outPos[3])
{
    for (int pass = 0; pass < 2; ++pass) {
        const int minIdx = (pass == 0) ? 4 : 0;
        for (int i = candCount - 1; i >= minIdx; --i) {
            if (IsSiteFarFromXZ(cands[i], avoid0, 44.0f) &&
                IsSiteFarFromXZ(cands[i], avoid1, 44.0f) &&
                IsSiteFarFromXZ(cands[i], avoid2, 44.0f) &&
                (!avoid3 || IsSiteFarFromXZ(cands[i], avoid3, 44.0f))) {
                memcpy(outPos, cands[i], 12);
                return;
            }
        }
    }
    static const float kOffsets[8][2] = {
        { -48.0f, 48.0f }, { 48.0f, -48.0f }, { -52.0f, 0.0f }, { 52.0f, 0.0f },
        { 0.0f, 52.0f }, { 0.0f, -52.0f }, { 48.0f, 48.0f }, { -48.0f, -48.0f }
    };
    for (int k = 0; k < 8; ++k) {
        float cand[3] = {};
        CopyOffsetTerrainSite(anchor, kOffsets[k][0], kOffsets[k][1], cand);
        if (cand[1] < 2.2f) continue;
        if (TwoStates_IsActive() && TwoStates_GetZoneAt(cand[0], cand[2]) != owner) continue;
        if (IsSiteFarFromXZ(cand, avoid0, 40.0f) &&
            IsSiteFarFromXZ(cand, avoid1, 40.0f) &&
            IsSiteFarFromXZ(cand, avoid2, 40.0f) &&
            (!avoid3 || IsSiteFarFromXZ(cand, avoid3, 40.0f))) {
            memcpy(outPos, cand, 12);
            return;
        }
    }
    CopyOffsetTerrainSite(anchor, -48.0f, 48.0f, outPos);
}

void SmokeWorld_CacheTerrainSitesOnce(SmokeWorldScenarios* s, bool twoStates)
{
    if (!s || s->terrainSitesCached) return;
    float hostCands[20][3] = {};
    const int nHost = SmokeProbe_FindClearBuildSites(1, false, 36.0f, hostCands, nullptr, 20);
    if (nHost <= 0) return;

    s->terrainSitesCached = true;
    memcpy(s->terrHostPos, hostCands[nHost - 1], sizeof(s->terrHostPos));
    if (nHost >= 2) {
        memcpy(s->terrPausedPos, hostCands[nHost - 2], sizeof(s->terrPausedPos));
    } else {
        CopyOffsetTerrainSite(s->terrHostPos, 38.0f, 0.0f, s->terrPausedPos);
    }

    float cliCands[20][3] = {};
    int nCli = 0;
    if (twoStates) {
        nCli = SmokeProbe_FindClearBuildSites(2, false, 36.0f, cliCands, nullptr, 20);
        if (nCli > 0) {
            memcpy(s->terrClientPos, cliCands[nCli - 1], sizeof(s->terrClientPos));
        }
    }
    if (!twoStates || nCli <= 0) {
        if (nHost >= 3) {
            memcpy(s->terrClientPos, hostCands[nHost - 3], sizeof(s->terrClientPos));
        } else {
            CopyOffsetTerrainSite(s->terrHostPos, 0.0f, 38.0f, s->terrClientPos);
        }
    }

    PickDistinctTreeSite(hostCands, nHost, s->terrHostPos, 1,
                         s->terrHostPos, s->terrPausedPos, s->terrClientPos, nullptr, s->treeHostPos);
    if (twoStates && nCli > 0) {
        PickDistinctTreeSite(cliCands, nCli, s->terrClientPos, 2,
                             s->terrHostPos, s->terrPausedPos, s->terrClientPos, s->treeHostPos, s->treeClientPos);
    } else {
        PickDistinctTreeSite(hostCands, nHost, s->terrClientPos, 1,
                             s->terrHostPos, s->terrPausedPos, s->terrClientPos, s->treeHostPos, s->treeClientPos);
    }
}

static bool SubmitTerrainBrushBurst(int mode, const float pos[3], float radius,
                                    float targetH, unsigned char payFlags, int count)
{
    bool allOk = (count > 0);
    for (int i = 0; i < count; ++i) {
        if (!BrushTools_SubmitSmokeTerrainStroke(mode, pos, radius, targetH, payFlags)) {
            allOk = false;
            break;
        }
    }
    return allOk;
}

static void StoreGridSnapshotInSeq(SmokeTerrainSeqState* seq, const SmokeTerrainGridSample& grid)
{
    memcpy(seq->prevHeights, grid.heights, sizeof(seq->prevHeights));
    seq->prevValidCount = grid.validCount;
    seq->lastHashQ = grid.hashQ;
}

static float MeasureSeqGridDelta(const SmokeTerrainSeqState& seq,
                                 const SmokeTerrainGridSample& cur, int* outChanged)
{
    SmokeTerrainGridSample prev = {};
    memcpy(prev.heights, seq.prevHeights, sizeof(prev.heights));
    prev.validCount = seq.prevValidCount;
    return SmokeProbe_ComputeTerrainGridMaxDelta(prev, cur, outChanged);
}

static void LogSmokeTerrainOp(const char* role, const char* op, int mode, const float pos[3],
                              float maxDelta, int changed, float centerBefore, float centerAfter,
                              unsigned int hashBefore, unsigned int hashAfter)
{
    DiagLog_Printf("SMOKE",
                   "[SMOKE_TERRAIN] role=%s op=%s mode=%d x=%.1f z=%.1f maxDelta=%.3f changed=%d "
                   "center=%.3f->%.3f hash=0x%08X->0x%08X",
                   role, op, mode, static_cast<double>(pos[0]), static_cast<double>(pos[2]),
                   static_cast<double>(maxDelta), changed,
                   static_cast<double>(centerBefore), static_cast<double>(centerAfter),
                   hashBefore, hashAfter);
}

static void AdvanceTerrainBrushSeq(int gen, const char* role, const char* stepName,
                                   bool isClientRole, const float cachedSite[3],
                                   int owner, unsigned long long tick, SmokeTerrainSeqState* seq)
{
    if (seq->stage >= 5) return;

    if (seq->stage == 0) {
        if (cachedSite[0] != 0.0f || cachedSite[2] != 0.0f) {
            memcpy(seq->pos, cachedSite, sizeof(seq->pos));
        } else {
            float cands[4][3] = {};
            if (SmokeProbe_FindClearBuildSites(owner, false, 35.0f, cands, nullptr, 4) <= 0) {
                seq->stage = 5;
                LogWorldAct(gen, tick, stepName, role, "FAILED", "no_clear_terrain_site");
                return;
            }
            memcpy(seq->pos, cands[0], sizeof(seq->pos));
        }
        SmokeTerrainGridSample g0 = {};
        if (!SmokeProbe_SampleTerrainGrid(seq->pos[0], seq->pos[2], 4.0f, &g0) ||
            !SubmitTerrainBrushBurst(0, seq->pos, 7.5f, g0.centerH + 6.0f, 0x02u, 10)) {
            seq->stage = 5;
            LogWorldAct(gen, tick, stepName, role, "FAILED", "raise_submit_failed");
            return;
        }
        seq->pos[1] = g0.centerH;
        seq->origCenterH = g0.centerH;
        StoreGridSnapshotInSeq(seq, g0);
        seq->stageTick = tick;
        seq->submitMs = GetTickCount64();
        seq->stage = 1;
        LogWorldAct(gen, tick, stepName, role, "SUBMITTED", "raise_smooth_level_lower");
        return;
    }

    if (tick < seq->stageTick + 4ULL) return;
    SmokeTerrainGridSample cur = {};
    if (!SmokeProbe_SampleTerrainGrid(seq->pos[0], seq->pos[2], 4.0f, &cur)) return;

    static const float kMinDelta[4] = { 0.05f, 0.015f, 0.03f, 0.05f };
    static const char* const kOpNames[4] = { "RAISE", "SMOOTH", "LEVEL", "LOWER" };
    static const int kOpModes[4] = { 0, 4, 3, 1 };

    const int idx = seq->stage - 1;
    int changed = 0;
    const float delta = MeasureSeqGridDelta(*seq, cur, &changed);
    const bool timedOut = (tick >= seq->stageTick + 24ULL);
    if ((delta < kMinDelta[idx] || changed < 1) && !timedOut) return;

    const float prevCenter = seq->prevHeights[12];
    const unsigned int prevHash = seq->lastHashQ;
    LogSmokeTerrainOp(role, kOpNames[idx], kOpModes[idx], seq->pos,
                      delta, changed, prevCenter, cur.centerH, prevHash, cur.hashQ);
    StoreGridSnapshotInSeq(seq, cur);

    if (seq->stage == 1) {
        seq->dRaise = delta;
        if (delta < kMinDelta[0] || changed < 1 || !SubmitTerrainBrushBurst(4, seq->pos, 18.0f, cur.centerH, 0x02u, 12)) {
            seq->stage = 5;
            LogWorldAct(gen, tick, stepName, role, "FAILED", "raise_noop_or_smooth_submit_fail");
            return;
        }
        seq->stageTick = tick;
        seq->stage = 2;
        return;
    }
    if (seq->stage == 2) {
        seq->dSmooth = delta;
        if (delta < kMinDelta[1] || changed < 1 || !SubmitTerrainBrushBurst(3, seq->pos, 18.0f, seq->origCenterH, 0x02u, 10)) {
            seq->stage = 5;
            LogWorldAct(gen, tick, stepName, role, "FAILED", "smooth_noop_or_level_submit_fail");
            return;
        }
        seq->stageTick = tick;
        seq->stage = 3;
        return;
    }
    if (seq->stage == 3) {
        seq->dLevel = delta;
        if (delta < kMinDelta[2] || changed < 1 ||
            !SubmitTerrainBrushBurst(1, seq->pos, 12.0f, seq->origCenterH - 3.0f, 0x02u | 0x08u, 6)) {
            seq->stage = 5;
            LogWorldAct(gen, tick, stepName, role, "FAILED", "level_noop_or_lower_submit_fail");
            return;
        }
        seq->stageTick = tick;
        seq->submitMs = GetTickCount64();
        seq->stage = 4;
        return;
    }

    seq->dLower = delta;
    seq->stage = 5;
    const bool allDeformed = (seq->dRaise >= kMinDelta[0]) && (seq->dSmooth >= kMinDelta[1]) &&
                             (seq->dLevel >= kMinDelta[2]) && (seq->dLower >= kMinDelta[3]) &&
                             (changed >= 1);
    if (allDeformed && isClientRole) {
        SmokeProbe_EmitClientLatency(stepName, role, seq->submitMs);
    }
    char det[128] = {};
    _snprintf_s(det, sizeof(det), _TRUNCATE,
                "dRaise=%.3f,dSmooth=%.3f,dLevel=%.3f,dLower=%.3f,hash=0x%08X",
                static_cast<double>(seq->dRaise), static_cast<double>(seq->dSmooth),
                static_cast<double>(seq->dLevel), static_cast<double>(seq->dLower),
                cur.hashQ);
    LogWorldAct(gen, tick, stepName, role, allDeformed ? "VERIFIED" : "FAILED", det);
}

void SmokeWorld_TickTerrainBrush(SmokeWorldScenarios* s, bool isHost,
                                 unsigned long long startTick, unsigned long long tick)
{
    if (!s || startTick == 0ULL || tick < startTick) return;
    const bool twoStates = TwoStates_IsActive();
    SmokeWorld_CacheTerrainSitesOnce(s, twoStates);
    if (isHost) {
        if (s->terrainBrushPhase == SW_DONE) return;
        AdvanceTerrainBrushSeq(s->generation, "HOST", "TERRAIN_BRUSH_HOST", false,
                               s->terrHostPos, 1, tick, &s->hostTerrSeq);
        memcpy(s->terrainBrushPos, s->hostTerrSeq.pos, sizeof(s->terrainBrushPos));
        s->terrainBrushStartTick = s->hostTerrSeq.stageTick;
        s->terrainBrushPhase = (s->hostTerrSeq.stage >= 5) ? SW_DONE : SW_SUBMITTED;
    } else {
        AdvanceTerrainBrushSeq(s->generation, "CLIENT", "TERRAIN_BRUSH_CLIENT", true,
                               s->terrClientPos, twoStates ? 2 : 1, tick, &s->clientTerrSeq);
    }
}

void SmokeWorld_EmitTerrainParityCheck(SmokeWorldScenarios* s, bool isHost, const char* tag,
                                       unsigned long long tick)
{
    if (!s || !tag || !s->terrainSitesCached) return;
    const bool isPausedTag = (strcmp(tag, "PAUSED") == 0);
    bool* loggedFlag = isPausedTag ? &s->terrainParityPausedLogged : &s->terrainParityUnpausedLogged;
    if (*loggedFlag) return;

    const float* siteA = isPausedTag ? s->terrPausedPos : s->terrHostPos;
    const float* siteB = s->terrClientPos;
    SmokeTerrainGridSample gA = {};
    SmokeTerrainGridSample gB = {};
    if (!SmokeProbe_SampleTerrainGrid(siteA[0], siteA[2], 4.0f, &gA) ||
        !SmokeProbe_SampleTerrainGrid(siteB[0], siteB[2], 4.0f, &gB)) {
        return;
    }
    *loggedFlag = true;
    DiagLog_Printf("SMOKE",
                   "[SMOKE_TERRAIN_PARITY] tag=%s role=%s tick=%llu hostHash=0x%08X hostCenter=%.2f "
                   "cliHash=0x%08X cliCenter=%.2f",
                   tag, isHost ? "HOST" : "CLIENT", tick,
                   gA.hashQ, static_cast<double>(gA.centerH),
                   gB.hashQ, static_cast<double>(gB.centerH));
}

bool SmokeWorld_IsPausedTerrainBrushDone(const SmokeWorldScenarios* s)
{
    return s && s->pausedTerrPhase == SW_DONE;
}

void SmokeWorld_TickPausedTerrainBrush(SmokeWorldScenarios* s, bool isHost, unsigned long long tick)
{
    if (!s || !isHost || s->pausedTerrPhase == SW_DONE) return;
    SmokeWorld_CacheTerrainSitesOnce(s, TwoStates_IsActive());

    if (s->pausedTerrPhase == SW_PENDING) {
        SmokeTerrainGridSample g0 = {};
        if (!s->terrainSitesCached ||
            !SmokeProbe_SampleTerrainGrid(s->terrPausedPos[0], s->terrPausedPos[2], 4.0f, &g0) ||
            !SubmitTerrainBrushBurst(0, s->terrPausedPos, 12.0f, g0.centerH + 4.0f, 0x02u, 6)) {
            s->pausedTerrPhase = SW_DONE;
            LogWorldAct(s->generation, tick, "PAUSED_TERRAIN_BRUSH_HOST", "HOST", "FAILED", "paused_raise_submit_fail");
            return;
        }
        memcpy(s->pausedTerrBeforeHeights, g0.heights, sizeof(s->pausedTerrBeforeHeights));
        s->pausedTerrBeforeValid = g0.validCount;
        s->pausedTerrBeforeCenter = g0.centerH;
        s->pausedTerrBeforeHash = g0.hashQ;
        s->pausedTerrTick = tick;
        s->pausedTerrSubmitMs = GetTickCount64();
        s->pausedTerrPhase = SW_SUBMITTED;
        LogWorldAct(s->generation, tick, "PAUSED_TERRAIN_BRUSH_HOST", "HOST", "SUBMITTED", "paused_raise");
        return;
    }

    SmokeTerrainGridSample cur = {};
    if (!SmokeProbe_SampleTerrainGrid(s->terrPausedPos[0], s->terrPausedPos[2], 4.0f, &cur)) return;
    SmokeTerrainGridSample prev = {};
    memcpy(prev.heights, s->pausedTerrBeforeHeights, sizeof(prev.heights));
    prev.validCount = s->pausedTerrBeforeValid;
    int changed = 0;
    const float delta = SmokeProbe_ComputeTerrainGridMaxDelta(prev, cur, &changed);
    const bool timedOut = (GetTickCount64() - s->pausedTerrSubmitMs >= 2200ULL);
    if (delta < 0.05f && !timedOut) return;

    s->pausedTerrPhase = SW_DONE;
    const unsigned long long tickDelta = (tick >= s->pausedTerrTick) ? (tick - s->pausedTerrTick) : 0ULL;
    const bool ok = (delta >= 0.05f) && (changed >= 1) && (tickDelta == 0ULL);
    LogSmokeTerrainOp("HOST", "PAUSED_RAISE", 0, s->terrPausedPos, delta, changed,
                      s->pausedTerrBeforeCenter, cur.centerH, s->pausedTerrBeforeHash, cur.hashQ);
    char det[128] = {};
    _snprintf_s(det, sizeof(det), _TRUNCATE,
                "maxDelta=%.3f,changed=%d,tickDelta=%llu,whilePaused=1,hash=0x%08X",
                static_cast<double>(delta), changed, tickDelta, cur.hashQ);
    LogWorldAct(s->generation, tick, "PAUSED_TERRAIN_BRUSH_HOST", "HOST", ok ? "VERIFIED" : "FAILED", det);
}

void SmokeWorld_TickNetDemolPlaceSecondRoad(SmokeWorldScenarios* s, bool isHost,
                                            unsigned long long startTick, unsigned long long tick)
{
    if (!s || !isHost || !s_worldExeBase || startTick == 0ULL || s->netDemolPlacePhase >= 5) return;

    if (s->netDemolPlacePhase == 0 && tick >= startTick) {
        static const char* const kDepotNames[] = {
            "road_depot", "road_depot_small", "road_depot_medium", "depot_road"
        };
        float cands[10][3] = {};
        const int nCands = SmokeProbe_FindClearBuildSites(1, false, 42.0f, cands, nullptr, 10);
        const bool hasType = SmokeProbe_FindSmallestResidentialTypeInMenu(s->netDemolBldType, sizeof(s->netDemolBldType)) ||
                             SmokeProbe_FindBuildingTypeInMenu(kDepotNames, 4, 0x0Eu, s->netDemolBldType, sizeof(s->netDemolBldType));
        if (nCands <= 0 || !hasType) {
            s->netDemolPlacePhase = 5;
            LogWorldAct(s->generation, tick, "NET_DEMOL_PLACE_SECOND_ROAD", "HOST", "FAILED", "no_site_or_type");
            return;
        }
        const float* base = cands[nCands - 1];
        int roadType = 0, roadVar = 0;
        RoadSyncRoadLink rSample = {};
        (void)RoadSync_FindSmokeSampleSegment(ROAD_SYNC_CATEGORY_ROAD, 1, false,
                                              &rSample, nullptr, nullptr, &roadType, &roadVar);
        s->netDemolSegA[0] = base[0] - 14.0f; s->netDemolSegA[1] = base[1]; s->netDemolSegA[2] = base[2] - 18.0f;
        s->netDemolSegM[0] = base[0] + 14.0f; s->netDemolSegM[1] = base[1]; s->netDemolSegM[2] = base[2] - 18.0f;
        s->netDemolSegB[0] = base[0];         s->netDemolSegB[1] = base[1]; s->netDemolSegB[2] = base[2] - 32.0f;
        const float seg2A[3] = { base[0] - 12.0f, base[1], base[2] - 32.0f };
        const float seg2B[3] = { base[0] + 12.0f, base[1], base[2] - 32.0f };
        s->netDemolBldCand[0] = base[0];
        s->netDemolBldCand[1] = base[1];
        s->netDemolBldCand[2] = base[2] + 4.0f;

        s->netDemolRoadsBefore = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        SubmitStraightSegment(ROAD_SYNC_CATEGORY_ROAD, s->netDemolSegA, s->netDemolSegM, roadType, roadVar, nullptr, nullptr, 4, true, 1);
        SubmitStraightSegment(ROAD_SYNC_CATEGORY_ROAD, seg2A, seg2B, roadType, roadVar, nullptr, nullptr, 4, true, 1);
        s->netDemolPlaceTick = tick + 14ULL;
        s->netDemolPlacePhase = 1;
        LogWorldAct(s->generation, tick, "NET_DEMOL_PLACE_SECOND_ROAD", "HOST", "SUBMITTED", "build_demol_place");
        return;
    }

    if (s->netDemolPlacePhase == 1 && tick >= s->netDemolPlaceTick) {
        s->netDemolRoadsBuilt = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        RoadSyncRoadLink seg2Link = {};
        s->netDemolSeg2Built = RoadSync_FindSmokeSegmentNearPos(
            ROAD_SYNC_CATEGORY_ROAD, s->netDemolSegB, 10.0f, &seg2Link, nullptr, nullptr);
        if (s->netDemolSeg2Built) {
            (void)SubmitDemolishSegment(ROAD_SYNC_CATEGORY_ROAD, seg2Link, false);
        } else {
            (void)SubmitHoverDemolishAtPos(ROAD_SYNC_CATEGORY_ROAD, s->netDemolSegB);
        }
        // Dirty Host local MIRROR_EFFECTIVE_OFFSET asymmetrically before placing mirrored building
        (void)SafeWritePod(const_cast<unsigned char*>(s_worldExeBase) + WORLD_THIS_RVA + MIRROR_EFFECTIVE_OFFSET,
                           static_cast<unsigned char>(0u));
        s->netDemolPlaceTick = tick + 12ULL;
        s->netDemolPlacePhase = 2;
        return;
    }

    if (s->netDemolPlacePhase == 2 && tick >= s->netDemolPlaceTick) {
        s->netDemolRoadsAfterDemol = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        s->netDemolSecRoadBefore = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_SECOND_ROAD);
        RoadSyncRoadLink checkGone = {};
        s->netDemolSeg2Demolished = !RoadSync_FindSmokeSegmentNearPos(
            ROAD_SYNC_CATEGORY_ROAD, s->netDemolSegB, 6.0f, &checkGone, nullptr, nullptr);
        float prePos[3] = {};
        int preCat = -1;
        s->netDemolHadPreBld = SmokeProbe_FindNewestBuildingNear(s->netDemolBldCand, 16.0f, prePos, &preCat);
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        s->netDemolBldBefore = sum.buildings + sum.constructions;
        SubmitPlaceBuilding(s->netDemolBldType, s->netDemolBldCand, true, 0, 1, 1 /*mirrored*/);
        s->netDemolPlaceTick = tick + 16ULL;
        s->netDemolPlacePhase = 3;
        return;
    }

    if (s->netDemolPlacePhase == 3 && tick >= s->netDemolPlaceTick) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        const int bldTotalNow = sum.buildings + sum.constructions;
        const int roadsNow = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        const int secRoadNow = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_SECOND_ROAD);
        s->netDemolHasPlacedBld = SmokeProbe_FindNewestBuildingNear(
            s->netDemolBldCand, 24.0f, s->netDemolBldPos, &s->netDemolBldCat);
        const bool demolWorked = s->netDemolSeg2Built && s->netDemolSeg2Demolished;
        const bool placeWorked = !s->netDemolHadPreBld && s->netDemolHasPlacedBld;
        const bool ok = demolWorked && placeWorked;

        DiagLog_Printf("SMOKE",
                       "[SMOKE_SECOND_ROAD_PLACE] blds=%d->%d roads=%d->%d->%d->%d secRoad=%d->%d "
                       "mirrorDirty=1 mirror=1 ok=%d",
                       s->netDemolBldBefore, bldTotalNow,
                       s->netDemolRoadsBefore, s->netDemolRoadsBuilt, s->netDemolRoadsAfterDemol, roadsNow,
                       s->netDemolSecRoadBefore, secRoadNow, ok ? 1 : 0);

        if (s->netDemolHasPlacedBld) {
            SubmitDemolishBuilding(s->netDemolBldPos, s->netDemolBldCat, true);
        }
        const float remMid[3] = {
            0.5f * (s->netDemolSegA[0] + s->netDemolSegM[0]),
            s->netDemolSegA[1],
            s->netDemolSegA[2]
        };
        RoadSyncRoadLink remLink = {};
        if (RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, remMid, 16.0f, &remLink, nullptr, nullptr)) {
            (void)SubmitDemolishSegment(ROAD_SYNC_CATEGORY_ROAD, remLink, false);
        }
        s->netDemolPlacePhase = 5;

        char det[128] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE,
                    "blds=%d->%d,roads=%d->%d->%d->%d,secRoad=%d->%d",
                    s->netDemolBldBefore, bldTotalNow,
                    s->netDemolRoadsBefore, s->netDemolRoadsBuilt, s->netDemolRoadsAfterDemol, roadsNow,
                    s->netDemolSecRoadBefore, secRoadNow);
        LogWorldAct(s->generation, tick, "NET_DEMOL_PLACE_SECOND_ROAD", "HOST", ok ? "VERIFIED" : "FAILED", det);
    }
}

static int CountDemolitionSiteFlags(const SmokeWorldScenarios* s)
{
    if (!s) return 0;
    struct BldSlot { bool active; const float* pos; int cat; };
    const BldSlot slots[4] = {
        { s->hasHostDepot, s->hostDepotPos, s->hostDepotCat },
        { s->hasHostRes, s->hostResPos, s->hostResCat },
        { s->hasBorderBld, s->borderBldPos, s->borderBldCat },
        { (s->constrStage >= 5 && s->hasConstrBld), s->constrBldPos, s->constrBldCat },
    };
    int sites = 0;
    for (int i = 0; i < 4; ++i) {
        if (!slots[i].active) continue;
        unsigned long long ea8 = 0;
        if (SmokeProbe_ReadBuildingFieldAtPos(slots[i].pos, slots[i].cat, 0xEA8u, 1u, &ea8) && ea8 != 0) {
            ++sites;
        }
    }
    return sites;
}

void SmokeWorld_TickDemolishCleanup(SmokeWorldScenarios* s, bool isHost,
                                    unsigned long long startTick, unsigned long long tick)
{
    if (!s || !isHost || startTick == 0ULL || s->demolishAllPhase == SW_DONE) return;
    if (s->demolishAllPhase == SW_PENDING && tick >= startTick) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        s->demolishBeforeBld = sum.buildings;
        s->demolishStartTick = tick;
        int issued = 0;
        if (s->hasHostDepot) { SubmitDemolishBuilding(s->hostDepotPos, s->hostDepotCat); ++issued; }
        if (s->hasHostRes) { SubmitDemolishBuilding(s->hostResPos, s->hostResCat); ++issued; }
        if (s->hasBorderBld) { SubmitDemolishBuilding(s->borderBldPos, s->borderBldCat); ++issued; }
        if (s->constrStage >= 5 && s->hasConstrBld) {
            SubmitDemolishBuilding(s->constrBldPos, s->constrBldCat);
            ++issued;
        }
        if (s->hasConstrJoinRoad) {
            CleanupSmokeJoinSignRoad(&s->constrJoinBmod);
            s->hasConstrJoinRoad = false;
        }
        s->demolishAllPhase = issued > 0 ? SW_SUBMITTED : SW_DONE;
        if (issued > 0) LogWorldAct(s->generation, tick, "DEMOLISH_TEST_BUILDINGS", "HOST", "SUBMITTED", "cleanup_test_blds");
        else LogWorldAct(s->generation, tick, "DEMOLISH_TEST_BUILDINGS", "HOST", "FAILED", "no_placed_blds");
        return;
    }
    if (s->demolishAllPhase == SW_SUBMITTED && tick >= s->demolishStartTick + 35ULL) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        const int demoSites = CountDemolitionSiteFlags(s);
        const bool ok = (sum.buildings < s->demolishBeforeBld) || (demoSites > 0);
        s->demolishAllPhase = SW_DONE;
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "bld=%d->%d,sites=%d",
                    s->demolishBeforeBld, sum.buildings, demoSites);
        LogWorldAct(s->generation, tick, "DEMOLISH_TEST_BUILDINGS", "HOST", ok ? "VERIFIED" : "FAILED", det);
    }
}

void SmokeWorld_SubmitPostResyncPaidSite(SmokeWorldScenarios* s, bool isHost,
                                         unsigned long long submitTick, unsigned long long tick)
{
    if (!s || !isHost || s->postResyncPaidSubmitted || submitTick == 0ULL || tick < submitTick) return;
    s->postResyncPaidSubmitted = true;
    char resType[64] = {};
    if (!SmokeProbe_FindResidentialTypeInMenu(resType, sizeof(resType))) {
        return;
    }
    float cands[4][3] = {};
    if (SmokeProbe_FindClearBuildSites(1, false, 45.0f, cands, nullptr, 4) <= 0) {
        return;
    }
    // Leave an active ruble-paid construction site running across LIVE_RESYNC -> POST_RESYNC (v1.8.9 Bug #2 guard).
    SubmitPlaceBuilding(resType, cands[0], true, 0);
}

void SmokeWorld_ResetPostResyncPaidSite(SmokeWorldScenarios* s)
{
    if (s) s->postResyncPaidSubmitted = false;
}

static void StepMultiNetBuildAndDemolish(SmokeMultiNetStep* st, int gen, int primaryCat, int fallbackCat,
                                         int candSlot, float segLen, bool hoverDemolish,
                                         unsigned long long buildTick, unsigned long long tick,
                                         const char* stepName)
{
    if (!st || buildTick == 0 || st->stage == 3) return;

    if (st->stage == 0 && tick >= buildTick) {
        int cat = primaryCat;
        int typeId = 0;
        int variant = 0;
        RoadSyncRoadLink sample = {};
        if (!RoadSync_FindSmokeSampleSegment(cat, 0, false, &sample, nullptr, nullptr, &typeId, &variant) &&
            fallbackCat >= 0 &&
            RoadSync_FindSmokeSampleSegment(fallbackCat, 0, false, &sample, nullptr, nullptr, &typeId, &variant)) {
            cat = fallbackCat;
        }
        float cands[4][3] = {};
        const int nCand = SmokeProbe_FindClearBuildSites(1, false, 38.0f, cands, nullptr, 4);
        if (nCand <= 0) {
            st->stage = 3;
            LogWorldAct(gen, tick, stepName, "HOST", "FAILED", "no_clear_site");
            return;
        }
        const float* base = cands[candSlot % nCand];
        const float half = segLen * 0.5f;
        const float p0[3] = { base[0] - half, base[1], base[2] + 6.0f };
        const float p1[3] = { base[0] + half, base[1], base[2] + 6.0f };
        st->category = cat;
        st->typeId = typeId;
        st->variant = variant;
        st->beforeCount = SmokeProbe_ReadNetCategoryCount(cat);
        memcpy(st->midPos, base, 12);
        st->midPos[2] += 6.0f;
        SubmitStraightSegment(cat, p0, p1, typeId, variant, nullptr);
        st->stage = 1;
        st->waitTick = tick + 25ULL;
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "cat=%d,type=%d,var=%d", cat, typeId, variant);
        LogWorldAct(gen, tick, stepName, "HOST", "SUBMITTED", det);
        return;
    }

    if (st->stage == 1 && tick >= st->waitTick) {
        const int nowCount = SmokeProbe_ReadNetCategoryCount(st->category);
        if (nowCount <= st->beforeCount) {
            st->stage = 3;
            char det[64] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "build_failed=%d->%d", st->beforeCount, nowCount);
            LogWorldAct(gen, tick, stepName, "HOST", "FAILED", det);
            return;
        }
        st->builtCount = nowCount;
        RoadSyncRoadLink link = {};
        if (!RoadSync_FindSmokeSegmentNearPos(st->category, st->midPos, 45.0f, &link, nullptr, nullptr) ||
            !SubmitDemolishSegment(st->category, link, hoverDemolish)) {
            st->stage = 3;
            LogWorldAct(gen, tick, stepName, "HOST", "FAILED", "demolish_target_missing");
            return;
        }
        st->stage = 2;
        st->waitTick = tick + 25ULL;
        return;
    }

    if (st->stage == 2 && tick >= st->waitTick) {
        const int afterCount = SmokeProbe_ReadNetCategoryCount(st->category);
        st->stage = 3;
        const bool ok = (afterCount < st->builtCount);
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "cat=%d,segs=%d->%d->%d",
                    st->category, st->beforeCount, st->builtCount, afterCount);
        LogWorldAct(gen, tick, stepName, "HOST", ok ? "VERIFIED" : "FAILED", det);
    }
}

void SmokeWorld_TickMultiNetworks(SmokeWorldScenarios* s, bool isHost,
                                  unsigned long long powerTick, unsigned long long pipeTick,
                                  unsigned long long railTick, unsigned long long tick,
                                  unsigned long long secondRoadTick)
{
    if (!s || !isHost) return;
    StepMultiNetBuildAndDemolish(&s->powerStep, s->generation, ROAD_SYNC_CATEGORY_POWER_HIGH,
                                 ROAD_SYNC_CATEGORY_POWER_LOW, 1, 22.0f, false, powerTick, tick,
                                 "NET_POWER_BUILD_DEMOLISH");
    StepMultiNetBuildAndDemolish(&s->pipeStep, s->generation, ROAD_SYNC_CATEGORY_WATERPIPE,
                                 ROAD_SYNC_CATEGORY_PIPE, 2, 20.0f, false, pipeTick, tick,
                                 "NET_PIPE_BUILD_DEMOLISH");
    StepMultiNetBuildAndDemolish(&s->railStep, s->generation, ROAD_SYNC_CATEGORY_RAIL, -1,
                                 3, 28.0f, false, railTick, tick, "NET_RAIL_BUILD_DEMOLISH");
    StepMultiNetBuildAndDemolish(&s->secondRoadStep, s->generation, ROAD_SYNC_CATEGORY_SECOND_ROAD, -1,
                                 2, 20.0f, false, secondRoadTick, tick, "NET_SECOND_ROAD_BUILD_DEMOLISH");
}

static bool ReadRoadSegDirAndTypeNearPos(const float nearPos[3], float maxDistXZ,
                                         int* outType, int* outDir)
{
    if (!s_worldExeBase || !nearPos || !outType || !outDir) return false;
    uintptr_t mgr = 0;
    if (!SafeReadPod(s_worldExeBase + WORLD_RVA + WORLD_ROAD_MANAGER_OFFSET, &mgr) ||
        !IsPointerLikeX64(mgr)) {
        return false;
    }
    uintptr_t beg = 0;
    uintptr_t end = 0;
    if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(mgr + 0x2B0u), &beg) ||
        !SafeReadPod(reinterpret_cast<const uintptr_t*>(mgr + 0x2B8u), &end) ||
        !IsPointerLikeX64(beg) || end < beg || ((end - beg) % sizeof(uintptr_t)) != 0u) {
        return false;
    }
    const size_t count = static_cast<size_t>((end - beg) / sizeof(uintptr_t));
    if (count > 262144u) return false;
    float bestSq = maxDistXZ * maxDistXZ;
    bool found = false;
    for (size_t i = 0; i < count; ++i) {
        uintptr_t seg = 0;
        uintptr_t n0 = 0;
        uintptr_t n1 = 0;
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + i * sizeof(uintptr_t)), &seg) ||
            !IsPointerLikeX64(seg) ||
            !SafeReadPod(reinterpret_cast<const uintptr_t*>(seg + 0x20u), &n0) ||
            !SafeReadPod(reinterpret_cast<const uintptr_t*>(seg + 0x28u), &n1) ||
            !IsPointerLikeX64(n0) || !IsPointerLikeX64(n1)) {
            continue;
        }
        float p0[3] = {};
        float p1[3] = {};
        if (!SafeReadPod(reinterpret_cast<const float(*)[3]>(n0 + 4u), &p0) ||
            !SafeReadPod(reinterpret_cast<const float(*)[3]>(n1 + 4u), &p1)) {
            continue;
        }
        const float mx = (p0[0] + p1[0]) * 0.5f;
        const float mz = (p0[2] + p1[2]) * 0.5f;
        const float dx = mx - nearPos[0];
        const float dz = mz - nearPos[2];
        const float distSq = dx * dx + dz * dz;
        if (distSq <= bestSq) {
            int segType = 0;
            int segDir = 0;
            if (SafeReadPod(reinterpret_cast<const int*>(seg + SEG_TYPE_OFFSET), &segType) &&
                SafeReadPod(reinterpret_cast<const int*>(seg + SEG_DIRECTION_OFFSET), &segDir)) {
                bestSq = distSq;
                *outType = segType;
                *outDir = segDir;
                found = true;
            }
        }
    }
    return found;
}

static void FinishOneWayScenario(SmokeWorldScenarios* s, unsigned long long tick,
                                 bool ok, const char* detail)
{
    if (s->oneWayRuleModified) {
        s->oneWayRuleModified = false;
        (void)Commands_SubmitSmokeDemolitionModeRule(s->oneWayOrigRule, nullptr);
    }
    s->oneWayPhase = 5;
    LogWorldAct(s->generation, tick, "ROAD_ONEWAY_TWOWAY_HOST", "HOST", ok ? "VERIFIED" : "FAILED", detail);
}

void SmokeWorld_TickOneWayTwoWay(SmokeWorldScenarios* s, bool isHost,
                                 unsigned long long startTick, unsigned long long tick)
{
    if (!s || !isHost || !s_worldExeBase || startTick == 0ULL || s->oneWayPhase >= 5) return;

    if (s->oneWayPhase == 0) {
        if (tick < startTick) return;
        float cands[4][3] = {};
        const int nCand = SmokeProbe_FindClearBuildSites(1, false, 36.0f, cands, nullptr, 4);
        if (nCand <= 0) {
            FinishOneWayScenario(s, tick, false, "no_clear_site");
            return;
        }
        const float* base = cands[(nCand > 1) ? 1 : 0];
        const float zOff = (nCand > 1) ? 0.0f : 18.0f;
        const float p0[3] = { base[0] - 12.0f, base[1], base[2] + zOff };
        const float p1[3] = { base[0] + 12.0f, base[1], base[2] + zOff };
        s->oneWayMidPos[0] = base[0];
        s->oneWayMidPos[1] = base[1];
        s->oneWayMidPos[2] = base[2] + zOff;
        s->oneWayRoadsBefore = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        s->oneWayStageTick = tick;
        s->oneWayPhase = 1;
        SubmitStraightSegment(ROAD_SYNC_CATEGORY_ROAD, p0, p1, 1, 0, nullptr);
        LogWorldAct(s->generation, tick, "ROAD_ONEWAY_TWOWAY_HOST", "HOST", "SUBMITTED", "build_then_toggle_oneway");
        return;
    }

    if (s->oneWayPhase == 1) {
        const int nowRoads = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        RoadSyncRoadLink link = {};
        int curType = -1;
        int curVar = 0;
        int segType = -1;
        int segDir = -1;
        const bool ready = (nowRoads > s->oneWayRoadsBefore) &&
                           RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, s->oneWayMidPos,
                                                            16.0f, &link, &curType, &curVar) &&
                           ReadRoadSegDirAndTypeNearPos(s->oneWayMidPos, 16.0f, &segType, &segDir);
        if (!ready) {
            if (tick >= s->oneWayStageTick + 25ULL) {
                FinishOneWayScenario(s, tick, false, "road_build_timeout");
            }
            return;
        }
        s->oneWayRoadsBuilt = nowRoads;
        s->oneWaySegType = segType;
        s->oneWaySegVar = curVar;
        int curRule = 0;
        if (SafeReadPod(reinterpret_cast<const int*>(s_worldExeBase + WORLD_RVA + 0x5E0u), &curRule) &&
            curRule <= 1 && Commands_SubmitSmokeDemolitionModeRule(2, &s->oneWayOrigRule)) {
            s->oneWayRuleModified = true;
        }
        (void)SubmitSmokeRoadUpgradePiece(link, 0, 1, segType, curVar, 1);
        s->oneWayStageTick = tick;
        s->oneWayPhase = 2;
        return;
    }

    if (s->oneWayPhase == 2) {
        if (tick < s->oneWayStageTick + 6ULL) return;
        const int nowRoads = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        RoadSyncRoadLink link = {};
        int segType = -1;
        int segDir = -1;
        const bool okOneWay = (nowRoads == s->oneWayRoadsBuilt) &&
                              RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, s->oneWayMidPos,
                                                               16.0f, &link, nullptr, nullptr) &&
                              ReadRoadSegDirAndTypeNearPos(s->oneWayMidPos, 16.0f, &segType, &segDir) &&
                              (segDir == 1 && segType == s->oneWaySegType);
        if (!okOneWay) {
            if (tick >= s->oneWayStageTick + 24ULL) {
                FinishOneWayScenario(s, tick, false, "oneway_toggle_timeout_or_demolished");
            }
            return;
        }
        // Toggle back to Two-Way via the road_oneway_cancel (oldType=-1, dir=0) path with autoSearch=1.
        (void)SubmitSmokeRoadUpgradePiece(link, 0, 0, -1, 0, 1);
        s->oneWayStageTick = tick;
        s->oneWayPhase = 3;
        return;
    }

    if (s->oneWayPhase == 3) {
        if (tick < s->oneWayStageTick + 6ULL) return;
        const int nowRoads = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        RoadSyncRoadLink link = {};
        int segType = -1;
        int segDir = -1;
        const bool okTwoWay = (nowRoads == s->oneWayRoadsBuilt) &&
                              RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, s->oneWayMidPos,
                                                               16.0f, &link, nullptr, nullptr) &&
                              ReadRoadSegDirAndTypeNearPos(s->oneWayMidPos, 16.0f, &segType, &segDir) &&
                              (segDir == 0 && segType == s->oneWaySegType);
        if (!okTwoWay) {
            if (tick >= s->oneWayStageTick + 24ULL) {
                if (nowRoads < s->oneWayRoadsBuilt) {
                    FinishOneWayScenario(s, tick, false, "unintended_demolition_on_twoway");
                } else {
                    if (s->oneWayRuleModified) {
                        s->oneWayRuleModified = false;
                        (void)Commands_SubmitSmokeDemolitionModeRule(s->oneWayOrigRule, nullptr);
                    }
                    if (RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, s->oneWayMidPos,
                                                         16.0f, &link, nullptr, nullptr)) {
                        (void)SubmitDemolishSegment(ROAD_SYNC_CATEGORY_ROAD, link, false);
                    }
                    FinishOneWayScenario(s, tick, false, "twoway_toggle_timeout");
                }
            }
            return;
        }
        DiagLog_Printf("SMOKE",
                       "[SMOKE_ONEWAY] segType=%d dir=0->1->0 roads=%d==%d autoSearch=1 demol=0",
                       segType, s->oneWayRoadsBuilt, nowRoads);
        // Restore non-realistic demolition rule BEFORE cleanup demolish so the test road deletes immediately.
        if (s->oneWayRuleModified) {
            s->oneWayRuleModified = false;
            (void)Commands_SubmitSmokeDemolitionModeRule(s->oneWayOrigRule, nullptr);
        }
        (void)SubmitDemolishSegment(ROAD_SYNC_CATEGORY_ROAD, link, false);
        s->oneWayStageTick = tick;
        s->oneWayPhase = 4;
        return;
    }

    if (s->oneWayPhase == 4) {
        const int nowRoads = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        if (nowRoads < s->oneWayRoadsBuilt || tick >= s->oneWayStageTick + 24ULL) {
            char det[96] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "segType=%d,roads=%d->%d->%d,demol=0",
                        s->oneWaySegType, s->oneWayRoadsBefore, s->oneWayRoadsBuilt, nowRoads);
            FinishOneWayScenario(s, tick, (nowRoads < s->oneWayRoadsBuilt), det);
        }
    }
}

bool SmokeWorld_SubmitChaosBuild(int stateOwner, bool conflictBorder, unsigned long long* rng)
{
    if (!rng || !Commands_Capturing()) return false;
    char typeName[64] = {};
    static const char* const kFallbackNames[] = { "road_depot", "monument_emblem", "substation" };
    if (!SmokeProbe_FindResidentialTypeInMenu(typeName, sizeof(typeName)) &&
        !SmokeProbe_FindBuildingTypeInMenu(kFallbackNames, 3, 0x0Eu, typeName, sizeof(typeName))) {
        return false;
    }
    float cands[4][3] = {};
    const int n = SmokeProbe_FindClearBuildSites(stateOwner, conflictBorder, 40.0f, cands, nullptr, 4);
    if (n <= 0) return false;
    const size_t idx = static_cast<size_t>(SmokePoison_NextU64(rng) % static_cast<uint64_t>(n));
    const int pickMode = static_cast<int>(SmokePoison_NextU64(rng) % 3ULL);
    const bool payRub = (SmokePoison_NextU64(rng) % 4ULL) != 0ULL;
    SubmitPlaceBuilding(typeName, cands[idx], payRub, pickMode);
    return true;
}

bool SmokeWorld_SubmitChaosNetSegment(int category, int stateOwner, unsigned long long* rng)
{
    if (!rng || !Commands_Capturing()) return false;
    int typeId = 0;
    int variant = 0;
    RoadSyncRoadLink sample = {};
    (void)RoadSync_FindSmokeSampleSegment(category, 0, false, &sample, nullptr, nullptr, &typeId, &variant);
    if (category == ROAD_SYNC_CATEGORY_ROAD) {
        typeId = 0;
        variant = 0;
    }
    float cands[4][3] = {};
    const int n = SmokeProbe_FindClearBuildSites(stateOwner, false, 40.0f, cands, nullptr, 4);
    if (n <= 0) return false;
    const size_t idx = static_cast<size_t>(SmokePoison_NextU64(rng) % static_cast<uint64_t>(n));
    const float ang = SmokePoison_NextFloat(rng, 0.0f, 3.14159f);
    const float dx = cosf(ang) * 11.0f;
    const float dz = sinf(ang) * 11.0f;
    const float p0[3] = { cands[idx][0] - dx, cands[idx][1], cands[idx][2] - dz };
    const float p1[3] = { cands[idx][0] + dx, cands[idx][1], cands[idx][2] + dz };
    SubmitStraightSegment(category, p0, p1, typeId, variant, nullptr);
    return true;
}

bool SmokeWorld_SubmitChaosNetDemolish(int category, bool hoverOnly, unsigned long long* rng)
{
    if (!rng || !Commands_Capturing()) return false;
    RoadSyncRoadLink sample = {};
    if (!RoadSync_FindSmokeSampleSegment(category, 1, false, &sample, nullptr, nullptr, nullptr, nullptr) &&
        !RoadSync_FindSmokeSampleSegment(category, 0, false, &sample, nullptr, nullptr, nullptr, nullptr)) {
        return false;
    }
    return SubmitDemolishSegment(category, sample, hoverOnly);
}

void SmokeWorld_TickUtilityHashInvariance(SmokeWorldScenarios* s, bool isHost,
                                          unsigned long long checkTick, unsigned long long tick)
{
    if (!s || isHost || checkTick == 0ULL || s->utilHashDone || tick < checkTick) return;
    s->utilHashDone = true;
    char utilName[64] = {};
    char cargoName[64] = {};
    const bool ok = SmokeProbe_RunUtilityHashInvarianceCheck(utilName, sizeof(utilName),
                                                             cargoName, sizeof(cargoName));
    char det[160] = {};
    _snprintf_s(det, sizeof(det), _TRUNCATE,
                ok ? "util=%s,cargo=%s,hashInv=1,cargoChanged=1,restored=1"
                   : "util=%s,cargo=%s,check_failed",
                utilName[0] ? utilName : "none", cargoName[0] ? cargoName : "none");
    LogWorldAct(s->generation, tick, "UTILITY_TRANSIENT_HASH_INVARIANCE", "CLIENT",
                ok ? "VERIFIED" : "FAILED", det);
}

static void SubmitPedDragResCandidate(SmokeWorldScenarios* s, unsigned long long tick)
{
    static const float kOffsets[4] = { 14.0f, 18.0f, 22.0f, -16.0f };
    const int idx = (s->pedDragResTryIdx >= 0 && s->pedDragResTryIdx < 4) ? s->pedDragResTryIdx : 0;
    float bldPos[3] = {
        s->pedDragCenter[0], s->pedDragCenter[1],
        s->pedDragCenter[2] + kOffsets[idx]
    };
    float sy = bldPos[1];
    if (TwoStates_SampleTerrainHeight(bldPos[0], bldPos[2], &sy)) bldPos[1] = sy;
    memcpy(s->pedDragLastTriedPos, bldPos, sizeof(s->pedDragLastTriedPos));
    s->pedDragSubmitMs = GetTickCount64();
    SubmitPlaceBuilding(s->pedDragResType, bldPos, true, 0);
    s->pedDragWaitTick = tick + 8ULL;
}

static void TickPedDragClient(SmokeWorldScenarios* s, bool twoStates,
                              unsigned long long cliPathTick, unsigned long long cliPlaceTick,
                              unsigned long long tick)
{
    if (cliPathTick == 0ULL || cliPlaceTick == 0ULL || s->pedDragClientPhase >= 3) return;
    if (s->pedDragClientPhase == 0 && tick >= cliPathTick) {
        const int owner = twoStates ? 2 : 1;
        float cands[4][3] = {};
        const int nCand = SmokeProbe_FindClearBuildSites(owner, false, 48.0f, cands, nullptr, 4);
        if (nCand <= 0 || !SmokeProbe_FindResidentialTypeInMenu(s->pedDragResType, sizeof(s->pedDragResType))) {
            s->pedDragClientPhase = 3;
            LogWorldAct(s->generation, tick, "PED_CONCURRENT_DRAG_PLACE", "CLIENT", "FAILED",
                        (nCand <= 0) ? "no_clear_site" : "no_res_type");
            return;
        }
        const float* base = cands[(nCand > 1) ? (nCand - 1) : 0];
        memcpy(s->pedDragCenter, base, sizeof(s->pedDragCenter));
        int pathType = 0;
        int pathVar = 0;
        RoadSyncRoadLink pSample = {};
        (void)RoadSync_FindSmokeSampleSegment(ROAD_SYNC_CATEGORY_PEDESTRIAN, 0, false,
                                              &pSample, nullptr, nullptr, &pathType, &pathVar);
        s->pedDragPedBefore = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_PEDESTRIAN);
        const float p0[3] = { base[0] - 8.0f, base[1], base[2] };
        const float p1[3] = { base[0] + 8.0f, base[1], base[2] };
        SubmitStraightSegment(ROAD_SYNC_CATEGORY_PEDESTRIAN, p0, p1, pathType, pathVar, nullptr);
        s->pedDragClientPhase = 1;
        s->pedDragWaitTick = cliPlaceTick;
        LogWorldAct(s->generation, tick, "PED_CONCURRENT_DRAG_PLACE", "CLIENT", "SUBMITTED", "footpath_16m");
        return;
    }
    if (s->pedDragClientPhase == 1 && tick >= s->pedDragWaitTick) {
        const int nowPaths = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_PEDESTRIAN);
        if (nowPaths <= s->pedDragPedBefore) {
            s->pedDragClientPhase = 3;
            LogWorldAct(s->generation, tick, "PED_CONCURRENT_DRAG_PLACE", "CLIENT", "FAILED", "footpath_not_built");
            return;
        }
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        s->pedDragBldBefore = sum.buildings;
        s->pedDragPedBefore = nowPaths;
        s->pedDragResTryIdx = 0;
        SubmitPedDragResCandidate(s, tick);
        s->pedDragClientPhase = 2;
        return;
    }
    if (s->pedDragClientPhase == 2) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        if (sum.buildings > s->pedDragBldBefore &&
            SmokeProbe_FindNewestBuildingNear(s->pedDragLastTriedPos, 28.0f, nullptr, nullptr)) {
            const int nowPaths = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_PEDESTRIAN);
            SmokeProbe_EmitClientLatency("PED_CONCURRENT_DRAG_PLACE", "CLIENT", s->pedDragSubmitMs);
            s->pedDragClientPhase = 3;
            char det[96] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "bld=%d->%d,pedSegs=%d->%d",
                        s->pedDragBldBefore, sum.buildings, s->pedDragPedBefore, nowPaths);
            LogWorldAct(s->generation, tick, "PED_CONCURRENT_DRAG_PLACE", "CLIENT", "VERIFIED", det);
            return;
        }
        if (tick >= s->pedDragWaitTick) {
            if (s->pedDragResTryIdx + 1 < 4) {
                ++s->pedDragResTryIdx;
                SubmitPedDragResCandidate(s, tick);
                return;
            }
            s->pedDragClientPhase = 3;
            LogWorldAct(s->generation, tick, "PED_CONCURRENT_DRAG_PLACE", "CLIENT", "FAILED", "res_place_timeout");
        }
    }
}

static void TickPedDragHost(SmokeWorldScenarios* s,
                            unsigned long long hostSetupTick, unsigned long long hostVerifyTick,
                            unsigned long long tick)
{
    if (hostSetupTick == 0ULL || hostVerifyTick == 0ULL || s->pedDragHostPhase >= 2) return;
    if (s->pedDragHostPhase == 0 && tick >= hostSetupTick) {
        float cands[4][3] = {};
        if (SmokeProbe_FindClearBuildSites(1, false, 36.0f, cands, nullptr, 4) <= 0) {
            s->pedDragHostPhase = 2;
            LogWorldAct(s->generation, tick, "PED_CONCURRENT_DRAG_HOST", "HOST", "FAILED", "no_clear_west_site");
            return;
        }
        float westA[3] = { cands[0][0] - 8.0f, cands[0][1], cands[0][2] };
        float westB[3] = { cands[0][0] + 8.0f, cands[0][1], cands[0][2] };
        float sy = 0.0f;
        if (TwoStates_SampleTerrainHeight(westA[0], westA[2], &sy)) westA[1] = sy;
        if (TwoStates_SampleTerrainHeight(westB[0], westB[2], &sy)) westB[1] = sy;
        if (RoadSync_SetupSmokePedestrianDrag(westA, westB, &s->pedDragSnap)) {
            s->pedDragHostPhase = 1;
            LogWorldAct(s->generation, tick, "PED_CONCURRENT_DRAG_HOST", "HOST", "SUBMITTED", "ped_drag_armed");
        } else {
            s->pedDragHostPhase = 2;
            LogWorldAct(s->generation, tick, "PED_CONCURRENT_DRAG_HOST", "HOST", "FAILED", "setup_drag_failed");
        }
        return;
    }
    if (s->pedDragHostPhase == 1 && tick >= hostVerifyTick) {
        SmokePedDragCheck chk = {};
        const bool okCall = RoadSync_VerifyAndCancelSmokePedestrianDrag(&s->pedDragSnap, &chk);
        const bool ok = okCall && chk.valid &&
                        chk.endNode != 0 && !chk.endNodeInNetNodes &&
                        chk.nodesPreserved &&
                        chk.dragActiveBeforeCancel == 1u &&
                        chk.dragActiveAfterCancel == 0u &&
                        fabsf(chk.maxCommittedNodeDelta) <= 1e-4f;
        s->pedDragHostPhase = 2;
        char det[128] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE,
                    "endInNet=%d,preserved=%d,maxDelta=%.2f,pedNodes=%d->%d,cancelled=%d",
                    chk.endNodeInNetNodes ? 1 : 0, chk.nodesPreserved ? 1 : 0,
                    static_cast<double>(chk.maxCommittedNodeDelta),
                    chk.committedCountBefore, chk.committedCountAfter,
                    (chk.dragActiveAfterCancel == 0u) ? 1 : 0);
        LogWorldAct(s->generation, tick, "PED_CONCURRENT_DRAG_HOST", "HOST",
                    ok ? "VERIFIED" : "FAILED", det);
    }
}

void SmokeWorld_TickPedConcurrentDrag(SmokeWorldScenarios* s, bool isHost, bool twoStates,
                                      unsigned long long cliPathTick, unsigned long long hostSetupTick,
                                      unsigned long long cliPlaceTick, unsigned long long hostVerifyTick,
                                      unsigned long long tick)
{
    if (!s) return;
    if (isHost) {
        TickPedDragHost(s, hostSetupTick, hostVerifyTick, tick);
    } else {
        TickPedDragClient(s, twoStates, cliPathTick, cliPlaceTick, tick);
    }
}

alignas(16) static char kMeasToolBuf[0x1000] = "measurement";

void SmokeWorld_PrepareMeasurementBeforeLate(void)
{
    if (!s_worldExeBase) return;
    unsigned char* const exe = const_cast<unsigned char*>(s_worldExeBase);
    unsigned char* const mouse = exe + HUD_MOUSE_STATE_RVA;
    unsigned char* const w = exe + WORLD_RVA;
    // Clear LMB/RMB (+0x300..+0x303) and Esc (+0x101) so o_late neither places markers nor cancels the tool.
    (void)SafeWritePod(mouse + INPUT_KEY_ARRAY_BYTES, static_cast<uint32_t>(0));
    (void)SafeWritePod(mouse + 0x101u, static_cast<unsigned char>(0));
    (void)SafeWritePod(w + WORLD_SELECTED_TOOL_PTR_OFF, reinterpret_cast<uintptr_t>(kMeasToolBuf));
}

void SmokeWorld_TickMeasurementToolIsolation(SmokeWorldScenarios* s, bool isHost,
                                             unsigned long long armTick, unsigned long long restoreTick,
                                             unsigned long long tick)
{
    if (!s || !isHost || !s_worldExeBase || armTick == 0ULL || restoreTick == 0ULL || s->measToolPhase >= 2) {
        return;
    }
    unsigned char* const w = const_cast<unsigned char*>(s_worldExeBase) + WORLD_RVA;

    if (s->measToolPhase == 0 && tick >= armTick) {
        uintptr_t measMgr = 0;
        uintptr_t savedTool = 0;
        if (!SafeReadPod(w + 0xD4F0u, &measMgr) || !IsPointerLikeX64(measMgr) ||
            !SafeReadPod(w + WORLD_SELECTED_TOOL_PTR_OFF, &savedTool)) {
            s->measToolPhase = 2;
            LogWorldAct(s->generation, tick, "MEASUREMENT_TOOL_ISOLATION", "HOST", "FAILED", "invalid_meas_mgr");
            return;
        }
        s->measSavedToolPtr = static_cast<unsigned long long>(savedTool);
        s->measCallsBefore = SimPatches_GetMeasurementToolCalls();
        SmokeWorld_PrepareMeasurementBeforeLate();
        s->measToolArmed = true;
        s->measToolPhase = 1;
        LogWorldAct(s->generation, tick, "MEASUREMENT_TOOL_ISOLATION", "HOST", "SUBMITTED", "armed_837_846");
        return;
    }
    if (s->measToolPhase == 1) {
        if (tick >= restoreTick) {
            (void)SafeWritePod(w + WORLD_SELECTED_TOOL_PTR_OFF, static_cast<uintptr_t>(s->measSavedToolPtr));
            s->measToolArmed = false;
            s->measToolPhase = 2;
            const unsigned long long callsAfter = SimPatches_GetMeasurementToolCalls();
            const unsigned long long delta = (callsAfter >= s->measCallsBefore)
                ? (callsAfter - s->measCallsBefore) : 0ULL;
            const bool ok = (delta >= 5ULL);
            char det[64] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "toolCalls=+%llu", delta);
            LogWorldAct(s->generation, tick, "MEASUREMENT_TOOL_ISOLATION", "HOST",
                        ok ? "VERIFIED" : "FAILED", det);
            return;
        }
        SmokeWorld_PrepareMeasurementBeforeLate();
    }
}

bool SmokeWorld_IsF1WireframeArmed()
{
    return s_wave2.f1Armed;
}

struct LiveDriftProbeCtx {
    void* terrain;
    float* (*getPos)(void*, float[3]);
    void (*setPos)(void*, const float[3]);
};

static void LiveWireframeDriftRenderBody(void* raw)
{
    const auto* ctx = static_cast<const LiveDriftProbeCtx*>(raw);
    if (!ctx || !ctx->terrain || !ctx->getPos || !ctx->setPos) return;
    float pos[3] = {};
    float* res = ctx->getPos(ctx->terrain, pos);
    if (res && res != pos) memcpy(pos, res, sizeof(pos));
    volatile float y = pos[1];
    y += 0.3f;
    pos[1] = y;
    ctx->setPos(ctx->terrain, pos);
    res = ctx->getPos(ctx->terrain, pos);
    if (res && res != pos) memcpy(pos, res, sizeof(pos));
    y = pos[1];
    y -= 0.3f;
    pos[1] = y;
    ctx->setPos(ctx->terrain, pos);
}

static bool RunLiveTerrainProbeSeh(void* terrain,
                                   float* (*getPos)(void*, float[3]),
                                   void (*setPos)(void*, const float[3]),
                                   bool* outOrigRestored)
{
    if (outOrigRestored) *outOrigRestored = false;
    if (!terrain || !getPos || !setPos) return false;
    bool restored = false;
    bool origRestored = false;
    DiagLog_BeginSafeSeh();
    __try {
        float origPos[3] = {};
        float* resOrig = getPos(terrain, origPos);
        if (resOrig && resOrig != origPos) memcpy(origPos, resOrig, sizeof(origPos));
        float probePos[3] = { origPos[0], 0.1f, origPos[2] };
        setPos(terrain, probePos);
        LiveDriftProbeCtx ctx = { terrain, getPos, setPos };
        restored = SimPatches_TestRenderWorldTerrainPosRestore(
            terrain, getPos, setPos, LiveWireframeDriftRenderBody, &ctx);
        setPos(terrain, origPos);
        float verifyPos[3] = {};
        float* resVer = getPos(terrain, verifyPos);
        if (resVer && resVer != verifyPos) memcpy(verifyPos, resVer, sizeof(verifyPos));
        origRestored = (memcmp(verifyPos, origPos, sizeof(verifyPos)) == 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        restored = false;
        origRestored = false;
    }
    DiagLog_EndSafeSeh();
    if (outOrigRestored) *outOrigRestored = origRestored;
    return restored;
}

static void RunLiveTerrainPosDriftProbe(const unsigned char* exe, uintptr_t engine,
                                        unsigned long long* outFixesDelta, bool* outOrigRestored)
{
    if (outFixesDelta) *outFixesDelta = 0ULL;
    if (outOrigRestored) *outOrigRestored = false;
    if (!exe || !IsPointerLikeX64(engine)) return;

    void* terrain = nullptr;
    float* (*getPos)(void*, float[3]) = nullptr;
    void (*setPos)(void*, const float[3]) = nullptr;
    if (!SafeReadPod(reinterpret_cast<const void* const*>(engine + ENGINE_TERRAIN_OFFSET), &terrain) ||
        !IsPointerLikeX64(reinterpret_cast<uintptr_t>(terrain)) ||
        !SafeReadPod(exe + IMPORT_TERRAIN_GET_POS_RVA, &getPos) ||
        !SafeReadPod(exe + IMPORT_TERRAIN_SET_POS_RVA, &setPos) ||
        !IsPointerLikeX64(reinterpret_cast<uintptr_t>(getPos)) ||
        !IsPointerLikeX64(reinterpret_cast<uintptr_t>(setPos))) {
        return;
    }
    const unsigned long long before = SimPatches_GetTerrainPosDriftFixes();
    (void)RunLiveTerrainProbeSeh(terrain, getPos, setPos, outOrigRestored);
    const unsigned long long after = SimPatches_GetTerrainPosDriftFixes();
    if (outFixesDelta && after >= before) {
        *outFixesDelta = after - before;
    }
}

void SmokeWorld_TickF1WireframeGridSnap(int gen, bool isHost,
                                        unsigned long long armTick, unsigned long long restoreTick,
                                        unsigned long long tick)
{
    if (!isHost || !s_worldExeBase || armTick == 0ULL || restoreTick == 0ULL || s_wave2.f1Phase >= 2) {
        return;
    }
    unsigned char* const exe = const_cast<unsigned char*>(s_worldExeBase);
    uintptr_t engine = 0;
    if (!SafeReadPod(exe + ENGINE_RVA, &engine) || !IsPointerLikeX64(engine)) {
        if (tick >= armTick) {
            RestoreF1WireframeIfArmed();
            s_wave2.f1Phase = 2;
            LogWorldAct(gen, tick, "F1_WIREFRAME_GRID_SNAP_HOST", "HOST", "FAILED", "invalid_engine_ptr");
        }
        return;
    }

    unsigned char* const wirePtr = reinterpret_cast<unsigned char*>(engine + 0x1Cu);
    unsigned char* const gridSnapPtr = exe + WORLD_RVA + WORLD_PICK_MODE_B_OFFSET;
    unsigned char* const nearSnapPtr = exe + WORLD_RVA + WORLD_PICK_MODE_A_OFFSET;
    if (s_wave2.f1Phase == 0 && tick >= armTick) {
        if (!SafeReadPod(wirePtr, &s_wave2.f1OrigWireframe) ||
            !SafeReadPod(gridSnapPtr, &s_wave2.f1OrigGridSnap) ||
            !SafeReadPod(nearSnapPtr, &s_wave2.f1OrigNearSnap)) {
            s_wave2.f1Phase = 2;
            LogWorldAct(gen, tick, "F1_WIREFRAME_GRID_SNAP_HOST", "HOST", "FAILED", "read_f1_flags_failed");
            return;
        }
        s_wave2.f1DriftFixesBefore = SimPatches_GetTerrainPosDriftFixes();
        (void)SafeWritePod(wirePtr, static_cast<unsigned char>(1u));
        (void)SafeWritePod(gridSnapPtr, static_cast<unsigned char>(1u));
        (void)SafeWritePod(nearSnapPtr, static_cast<unsigned char>(1u));
        s_wave2.f1Armed = true;
        s_wave2.f1Phase = 1;
        LogWorldAct(gen, tick, "F1_WIREFRAME_GRID_SNAP_HOST", "HOST", "SUBMITTED", "host_wireframe_grid_and_near_snap_on");
        return;
    }
    if (s_wave2.f1Phase == 1 && tick >= restoreTick) {
        unsigned char curWire = 0u;
        unsigned char curGrid = 0u;
        unsigned char curNear = 0u;
        (void)SafeReadPod(wirePtr, &curWire);
        (void)SafeReadPod(gridSnapPtr, &curGrid);
        (void)SafeReadPod(nearSnapPtr, &curNear);
        RestoreF1WireframeIfArmed();
        s_wave2.f1Phase = 2;
        unsigned long long probeFixes = 0ULL;
        bool origRestored = false;
        RunLiveTerrainPosDriftProbe(exe, engine, &probeFixes, &origRestored);
        const unsigned long long fixesAfter = SimPatches_GetTerrainPosDriftFixes();
        const unsigned long long totalDelta = (fixesAfter >= s_wave2.f1DriftFixesBefore)
            ? (fixesAfter - s_wave2.f1DriftFixesBefore) : probeFixes;
        const unsigned long long driftDelta = (totalDelta >= probeFixes) ? totalDelta : probeFixes;
        DiagLog_Printf("SMOKE",
                       "[SMOKE_F1] driftFixes=+%llu gridSnapAfterRoad=%u nearSnapAfterRoad=%u wireframe=%u origRestored=%u",
                       driftDelta, static_cast<unsigned>(curGrid), static_cast<unsigned>(curNear),
                       static_cast<unsigned>(curWire), origRestored ? 1u : 0u);
        const bool ok = (curGrid == 1u && curNear == 1u && curWire == 1u && driftDelta >= 1ULL && origRestored);
        char det[128] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE,
                    "gridSnap=%u,nearSnap=%u,wire=%u,driftFixes=+%llu,origRestored=%u",
                    static_cast<unsigned>(curGrid), static_cast<unsigned>(curNear),
                    static_cast<unsigned>(curWire), driftDelta, origRestored ? 1u : 0u);
        LogWorldAct(gen, tick, "F1_WIREFRAME_GRID_SNAP_HOST", "HOST", ok ? "VERIFIED" : "FAILED", det);
    }
}

static void SubmitCoResidentialWithB00(const char* typeName, const float pos[3], int b00Value)
{
    if (!typeName || !typeName[0] || !pos || !s_worldExeBase || !Commands_Capturing()) return;
    unsigned char* const w = const_cast<unsigned char*>(s_worldExeBase) + WORLD_RVA;
    int origB00 = 0;
    const bool hadB00 = SafeReadPod(reinterpret_cast<const int*>(w + BUILD_MODE_B00_OFFSET), &origB00);
    if (hadB00) {
        (void)SafeWritePod(reinterpret_cast<int*>(w + BUILD_MODE_B00_OFFSET), b00Value);
    }
    BuildMode mode = BuildMode_Read();
    if (hadB00) {
        (void)SafeWritePod(reinterpret_cast<int*>(w + BUILD_MODE_B00_OFFSET), origB00);
    }
    mode.rub = 0;
    mode.usd = 0;
    mode.b00 = b00Value;
    mode.b04 = 0;
    mode.autoSearch = 0u;
    mode.hasAutoSearch = 1u;

    BuildSyncMsg m = {};
    m.kind = BUILD_SYNC_KIND_PLACE;
    m.mode = mode;
    strncpy_s(m.typeName, typeName, _TRUNCATE);
    m.x = m.cursorX = pos[0];
    m.y = m.cursorY = pos[1];
    m.z = m.cursorZ = pos[2];
    m.cursorRot = 0.0f;
    m.pickModes = 0;
    Commands_Submit(LS_CMD_PLACE, &m, sizeof(m));
}

static bool ReadBuildingB00AndProg(const float pos[3], int cat, int32_t* outB00, float* outProg)
{
    if (outB00) *outB00 = 0;
    if (outProg) *outProg = 1.0f;
    unsigned long long rawB00 = 0;
    unsigned long long rawProg = 0;
    const bool okB = SmokeProbe_ReadBuildingFieldAtPos(pos, cat, BLD_GET_CITIZENS_OFFSET, 4u, &rawB00);
    const bool okP = SmokeProbe_ReadBuildingFieldAtPos(pos, cat, BLD_PROGRESS_OFFSET, 4u, &rawProg);
    if (okB && outB00) {
        const uint32_t u32 = static_cast<uint32_t>(rawB00);
        memcpy(outB00, &u32, sizeof(*outB00));
    }
    if (okP && outProg) {
        const uint32_t u32 = static_cast<uint32_t>(rawProg);
        memcpy(outProg, &u32, sizeof(*outProg));
    }
    return okB && okP;
}

void SmokeWorld_TickCoResidentialGetCitizens(int gen, bool isHost,
                                             unsigned long long startTick, unsigned long long tick)
{
    static constexpr int kTargetB00 = 270;
    if (!isHost || !s_worldExeBase || startTick == 0ULL || s_wave2.coResPhase == SW_DONE) return;
    if (s_wave2.coResPhase == SW_PENDING && tick >= startTick) {
        if (!SmokeProbe_FindResidentialTypeInMenu(s_wave2.coResType, sizeof(s_wave2.coResType))) {
            s_wave2.coResPhase = SW_DONE;
            LogWorldAct(gen, tick, "CO_RESIDENTIAL_GET_CITIZENS_B00", "HOST", "FAILED", "no_res_type_in_menu");
            return;
        }
        s_wave2.coResCandCount = SmokeProbe_FindClearBuildSites(1, false, 45.0f, s_wave2.coResCands, nullptr, 4);
        if (s_wave2.coResCandCount <= 0) {
            s_wave2.coResPhase = SW_DONE;
            LogWorldAct(gen, tick, "CO_RESIDENTIAL_GET_CITIZENS_B00", "HOST", "FAILED", "no_clear_site");
            return;
        }
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        s_wave2.coResBldBefore = sum.buildings;
        s_wave2.coResTryIdx = 0;
        s_wave2.coResSubmitTick = tick;
        const int slot = s_wave2.coResCandCount - 1;
        SubmitCoResidentialWithB00(s_wave2.coResType, s_wave2.coResCands[slot], kTargetB00);
        s_wave2.coResPhase = SW_SUBMITTED;
        char det[128] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "type=%s,b00=%d,at=(%.1f,%.1f)",
                    s_wave2.coResType, kTargetB00, s_wave2.coResCands[slot][0], s_wave2.coResCands[slot][2]);
        LogWorldAct(gen, tick, "CO_RESIDENTIAL_GET_CITIZENS_B00", "HOST", "SUBMITTED", det);
        return;
    }
    if (s_wave2.coResPhase == SW_SUBMITTED) {
        const int slot = s_wave2.coResCandCount - 1 - s_wave2.coResTryIdx;
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        float outPos[3] = {};
        int outCat = -1;
        if (sum.buildings > s_wave2.coResBldBefore &&
            SmokeProbe_FindNewestBuildingNear(s_wave2.coResCands[slot], 28.0f, outPos, &outCat)) {
            int32_t b00Val = 0;
            float prog = 1.0f;
            const bool readOk = ReadBuildingB00AndProg(outPos, outCat, &b00Val, &prog);
            const bool ok = readOk && outCat == BLD_CAT_RESIDENTIAL && b00Val == kTargetB00 && prog < 1.0f;
            if (ok) {
                s_wave2.hasCoResBlueprint = true;
                s_wave2.coResVerifiedTick = tick;
                memcpy(s_wave2.coResPos, outPos, sizeof(outPos));
                s_wave2.coResCat = outCat;
                // Keep blueprint at progress=0 until CONSTR_GUARDS and PAUSED_BLUEPRINT_DEMOLISH_DRAIN run.
                SmokeWorld_SubmitSetting(outPos, outCat, SETTINGS_FIELD_STOP, 1ull);
            }
            s_wave2.coResPhase = SW_DONE;
            char det[128] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "type=%s,cat=%d,b00=%d,prog=%.2f,pos=(%.1f,%.1f)",
                        s_wave2.coResType, outCat, b00Val, static_cast<double>(prog), outPos[0], outPos[2]);
            LogWorldAct(gen, tick, "CO_RESIDENTIAL_GET_CITIZENS_B00", "HOST", ok ? "VERIFIED" : "FAILED", det);
            return;
        }
        if (tick >= s_wave2.coResSubmitTick + 12ULL * static_cast<unsigned long long>(s_wave2.coResTryIdx + 1)) {
            if (s_wave2.coResTryIdx + 1 < s_wave2.coResCandCount) {
                ++s_wave2.coResTryIdx;
                const int nextSlot = s_wave2.coResCandCount - 1 - s_wave2.coResTryIdx;
                SubmitCoResidentialWithB00(s_wave2.coResType, s_wave2.coResCands[nextSlot], kTargetB00);
                return;
            }
            s_wave2.coResPhase = SW_DONE;
            char det[96] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "type=%s,bld=%d->%d",
                        s_wave2.coResType, s_wave2.coResBldBefore, sum.buildings);
            LogWorldAct(gen, tick, "CO_RESIDENTIAL_GET_CITIZENS_B00", "HOST", "FAILED", det);
        }
    }
}

void SmokeWorld_TickCoResidentialAutoMoveInComplete(int gen, bool isHost,
                                                   unsigned long long startTick, unsigned long long tick)
{
    static constexpr int kSettingFieldAutoPurchase = 6;
    static constexpr int kSettingFieldMoveRestrict = 12;
    if (!isHost || !s_worldExeBase || startTick == 0ULL || s_wave2.coMovePhase >= 4) return;

    if (s_wave2.coMovePhase == 0 && tick >= startTick) {
        if (!SmokeProbe_FindSmallestResidentialTypeInMenu(s_wave2.coMoveType, sizeof(s_wave2.coMoveType))) {
            s_wave2.coMovePhase = 4;
            LogWorldAct(gen, tick, "CO_RESIDENTIAL_AUTO_MOVEIN_COMPLETE", "HOST", "FAILED", "no_small_res_type");
            return;
        }
        s_wave2.coMoveCandCount = SmokeProbe_FindClearBuildSites(1, false, 45.0f, s_wave2.coMoveCands, nullptr, 4);
        if (s_wave2.coMoveCandCount <= 0) {
            s_wave2.coMovePhase = 4;
            LogWorldAct(gen, tick, "CO_RESIDENTIAL_AUTO_MOVEIN_COMPLETE", "HOST", "FAILED", "no_clear_site");
            return;
        }
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        s_wave2.coMoveBldBefore = sum.buildings;
        s_wave2.coMoveTryIdx = 0;
        s_wave2.coMoveStartTick = startTick;
        s_wave2.coMoveStageTick = tick;
        SubmitCoResidentialWithB00(s_wave2.coMoveType, s_wave2.coMoveCands[0], 270);
        s_wave2.coMovePhase = 1;
        char det[128] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "type=%s,at=(%.1f,%.1f)",
                    s_wave2.coMoveType, s_wave2.coMoveCands[0][0], s_wave2.coMoveCands[0][2]);
        LogWorldAct(gen, tick, "CO_RESIDENTIAL_AUTO_MOVEIN_COMPLETE", "HOST", "SUBMITTED", det);
        return;
    }

    if (s_wave2.coMovePhase == 1) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        float outPos[3] = {};
        int outCat = -1;
        if (sum.buildings > s_wave2.coMoveBldBefore &&
            SmokeProbe_FindNewestBuildingNear(s_wave2.coMoveCands[s_wave2.coMoveTryIdx], 28.0f, outPos, &outCat)) {
            int32_t b00Val = 0;
            float prog = 1.0f;
            if (!ReadBuildingB00AndProg(outPos, outCat, &b00Val, &prog) ||
                outCat != BLD_CAT_RESIDENTIAL || b00Val != 270 || prog >= 1.0f) {
                s_wave2.coMovePhase = 4;
                LogWorldAct(gen, tick, "CO_RESIDENTIAL_AUTO_MOVEIN_COMPLETE", "HOST", "FAILED", "bad_initial_co_res");
                return;
            }
            memcpy(s_wave2.coMovePos, outPos, sizeof(outPos));
            s_wave2.coMoveCat = outCat;
            SmokeWorld_SubmitSetting(outPos, outCat, kSettingFieldAutoPurchase, 65ULL);
            SmokeWorld_SubmitSetting(outPos, outCat, kSettingFieldMoveRestrict, 1ULL);
            s_wave2.coMoveStageTick = tick;
            s_wave2.coMovePhase = 2;
            return;
        }
        if (tick >= s_wave2.coMoveStageTick + 12ULL * static_cast<unsigned long long>(s_wave2.coMoveTryIdx + 1)) {
            if (s_wave2.coMoveTryIdx + 1 < s_wave2.coMoveCandCount) {
                ++s_wave2.coMoveTryIdx;
                SubmitCoResidentialWithB00(s_wave2.coMoveType, s_wave2.coMoveCands[s_wave2.coMoveTryIdx], 270);
                return;
            }
            s_wave2.coMovePhase = 4;
            LogWorldAct(gen, tick, "CO_RESIDENTIAL_AUTO_MOVEIN_COMPLETE", "HOST", "FAILED", "place_timeout");
        }
        return;
    }

    if (s_wave2.coMovePhase == 2 && tick >= s_wave2.coMoveStageTick + 15ULL) {
        int32_t b00Val = 0;
        float prog = 1.0f;
        unsigned long long restrictVal = 0ULL;
        const bool okRead = ReadBuildingB00AndProg(s_wave2.coMovePos, s_wave2.coMoveCat, &b00Val, &prog) &&
            SmokeProbe_ReadBuildingFieldAtPos(s_wave2.coMovePos, s_wave2.coMoveCat,
                                              BLD_MOVEIN_RESTRICTIONS_OFFSET, 8u, &restrictVal);
        if (!okRead || b00Val != 65 || restrictVal != 1ULL) {
            s_wave2.coMovePhase = 4;
            char det[96] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "setting_sync_mismatch,b00=%d,restrict=%llu",
                        b00Val, restrictVal);
            LogWorldAct(gen, tick, "CO_RESIDENTIAL_AUTO_MOVEIN_COMPLETE", "HOST", "FAILED", det);
            return;
        }
        unsigned char hasSoviet = 0u;
        (void)SafeReadPod(s_worldExeBase + WORLD_RVA + WORLD_HAS_SOVIET_BORDER_OFFSET, &hasSoviet);
        s_wave2.coMoveHasSoviet = hasSoviet;
        SmokeWorld_SubmitSetting(s_wave2.coMovePos, s_wave2.coMoveCat, kSettingFieldMoveRestrict, 0ULL);
        if (hasSoviet == 0u) {
            SmokeWorld_SubmitSetting(s_wave2.coMovePos, s_wave2.coMoveCat, kSettingFieldAutoPurchase, 265ULL);
        }
        SmokeWorld_SubmitSetting(s_wave2.coMovePos, s_wave2.coMoveCat, SETTINGS_FIELD_PAY, 1ULL);
        s_wave2.coMoveStageTick = tick;
        s_wave2.coMovePhase = 3;
        return;
    }

    if (s_wave2.coMovePhase == 3) {
        int32_t b00Val = 0;
        float prog = 0.0f;
        unsigned long long restrictVal = 99ULL;
        (void)ReadBuildingB00AndProg(s_wave2.coMovePos, s_wave2.coMoveCat, &b00Val, &prog);
        (void)SmokeProbe_ReadBuildingFieldAtPos(s_wave2.coMovePos, s_wave2.coMoveCat,
                                                BLD_MOVEIN_RESTRICTIONS_OFFSET, 8u, &restrictVal);
        const unsigned long long bldPtr = SmokeProbe_FindBuildingPtrAtPos(s_wave2.coMovePos, s_wave2.coMoveCat);
        int citCount = 0;
        (void)SmokeProbe_ReadBuildingCitizenCount(bldPtr, &citCount);
        if (prog >= 1.0f && s_wave2.coMoveDoneProgTick == 0ULL) {
            s_wave2.coMoveDoneProgTick = tick;
        }
        const bool complete = (prog >= 1.0f && citCount > 0 && restrictVal == 0ULL);
        const bool timedOut = (tick >= s_wave2.coMoveStartTick + 240ULL) ||
            (s_wave2.coMoveDoneProgTick > 0ULL && tick >= s_wave2.coMoveDoneProgTick + 30ULL);
        if (complete || timedOut) {
            s_wave2.coMovePhase = 4;
            DiagLog_Printf("SMOKE",
                           "[SMOKE_CO_MOVEIN] type=%s b00=%d restrict=%llu progress=%.2f citizens=%d hasSoviet=%u",
                           s_wave2.coMoveType, b00Val, restrictVal, static_cast<double>(prog),
                           citCount, static_cast<unsigned>(s_wave2.coMoveHasSoviet));
            char det[128] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE,
                        "type=%s,b00=%d,restrict=%llu,prog=%.2f,cit=%d",
                        s_wave2.coMoveType, b00Val, restrictVal, static_cast<double>(prog), citCount);
            LogWorldAct(gen, tick, "CO_RESIDENTIAL_AUTO_MOVEIN_COMPLETE", "HOST",
                        complete ? "VERIFIED" : "FAILED", det);
        }
    }
}

static bool RunLivePassiveBorderClampCheck(const unsigned char* exe, unsigned long long blueprintPtr)
{
    if (!exe || !IsPointerLikeX64(static_cast<uintptr_t>(blueprintPtr))) return false;
    unsigned char* const w = const_cast<unsigned char*>(exe) + WORLD_RVA;
    unsigned char* const b = reinterpret_cast<unsigned char*>(static_cast<uintptr_t>(blueprintPtr));
    int32_t origB00 = 0;
    unsigned char origSov = 0u;
    unsigned char origNato = 0u;
    if (!SafeReadPod(reinterpret_cast<const int32_t*>(b + BLD_GET_CITIZENS_OFFSET), &origB00) ||
        !SafeReadPod(w + WORLD_HAS_SOVIET_BORDER_OFFSET, &origSov) ||
        !SafeReadPod(w + WORLD_HAS_NATO_BORDER_OFFSET, &origNato)) {
        return false;
    }
    (void)SafeWritePod(reinterpret_cast<int32_t*>(b + BLD_GET_CITIZENS_OFFSET), static_cast<int32_t>(-80));
    SettingsSync_LockstepBaseline();
    (void)SafeWritePod(reinterpret_cast<int32_t*>(b + BLD_GET_CITIZENS_OFFSET), static_cast<int32_t>(120));
    (void)SafeWritePod(w + WORLD_HAS_SOVIET_BORDER_OFFSET, static_cast<unsigned char>(0u));
    (void)SafeWritePod(w + WORLD_HAS_NATO_BORDER_OFFSET, static_cast<unsigned char>(0u));
    SettingsSync_LockstepDetect();
    int32_t afterDetect = 0;
    const bool okRead = SafeReadPod(reinterpret_cast<const int32_t*>(b + BLD_GET_CITIZENS_OFFSET), &afterDetect);
    (void)SafeWritePod(w + WORLD_HAS_SOVIET_BORDER_OFFSET, origSov);
    (void)SafeWritePod(w + WORLD_HAS_NATO_BORDER_OFFSET, origNato);
    (void)SafeWritePod(reinterpret_cast<int32_t*>(b + BLD_GET_CITIZENS_OFFSET), origB00);
    SettingsSync_LockstepBaseline();
    return okRead && (afterDetect == -80);
}

void SmokeWorld_TickConstrGuards(int gen, bool isHost, bool hasSrcBld,
                                 const float srcBldPos[3], int srcBldCat,
                                 unsigned long long tick)
{
    if (!isHost || !s_worldExeBase || s_wave2.constrGuardPhase >= 2) return;
    if (s_wave2.constrGuardPhase == 0) {
        if (!s_wave2.hasCoResBlueprint || tick < s_wave2.coResVerifiedTick + 5ULL) return;
        const unsigned long long bpPtr = SmokeProbe_FindBuildingPtrAtPos(s_wave2.coResPos, s_wave2.coResCat);
        int citBefore = -1;
        if (!bpPtr || !SmokeProbe_ReadBuildingCitizenCount(bpPtr, &citBefore) || citBefore != 0) {
            s_wave2.constrGuardPhase = 2;
            LogWorldAct(gen, tick, "CONSTR_GUARDS_CLAMP_INVITE_RELOCATE", "HOST", "FAILED", "blueprint_invalid");
            return;
        }
        unsigned long long srcPtr = hasSrcBld ? SmokeProbe_FindBuildingPtrAtPos(srcBldPos, srcBldCat) : 0ULL;
        if (!srcPtr || srcPtr == bpPtr) {
            srcPtr = SmokeProbe_FindOwnedBuildingPtrEx(1, bpPtr);
        }
        s_wave2.constrGuardClampOk = RunLivePassiveBorderClampCheck(s_worldExeBase, bpPtr);
        s_wave2.constrGuardInviteSub = GameCalls_SubmitSmokeInviteCitizensToBuilding(bpPtr, 2u);
        s_wave2.constrGuardRelocSub = srcPtr ? RouteTools_SubmitSmokeWorkerRelocate(srcPtr, bpPtr, 0) : false;
        s_wave2.constrGuardSubmitTick = tick;
        s_wave2.constrGuardPhase = 1;
        char det[96] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "clamp=%u,inviteSub=%u,relocSub=%u",
                    s_wave2.constrGuardClampOk ? 1u : 0u,
                    s_wave2.constrGuardInviteSub ? 1u : 0u,
                    s_wave2.constrGuardRelocSub ? 1u : 0u);
        LogWorldAct(gen, tick, "CONSTR_GUARDS_CLAMP_INVITE_RELOCATE", "HOST", "SUBMITTED", det);
        return;
    }
    if (s_wave2.constrGuardPhase == 1 && tick >= s_wave2.constrGuardSubmitTick + 20ULL) {
        const unsigned long long bpPtr = SmokeProbe_FindBuildingPtrAtPos(s_wave2.coResPos, s_wave2.coResCat);
        int citAfter = -1;
        (void)SmokeProbe_ReadBuildingCitizenCount(bpPtr, &citAfter);
        int32_t b00After = 0;
        float progAfter = 1.0f;
        const bool okFields = ReadBuildingB00AndProg(s_wave2.coResPos, s_wave2.coResCat, &b00After, &progAfter);
        s_wave2.constrGuardPhase = 2;
        DiagLog_Printf("SMOKE",
                       "[SMOKE_CONSTR] passiveBorderClamp=%u b00After=%d blueprintCitizens=%d inviteSubmitted=%u relocateSubmitted=%u",
                       s_wave2.constrGuardClampOk ? 1u : 0u, b00After, citAfter,
                       s_wave2.constrGuardInviteSub ? 1u : 0u, s_wave2.constrGuardRelocSub ? 1u : 0u);
        const bool ok = okFields && s_wave2.constrGuardClampOk && s_wave2.constrGuardInviteSub &&
                        s_wave2.constrGuardRelocSub && b00After == 270 && citAfter == 0 && progAfter < 1.0f;
        char det[128] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE,
                    "clamp=%u,b00=%d,cit=%d,prog=%.2f",
                    s_wave2.constrGuardClampOk ? 1u : 0u, b00After, citAfter, static_cast<double>(progAfter));
        LogWorldAct(gen, tick, "CONSTR_GUARDS_CLAMP_INVITE_RELOCATE", "HOST", ok ? "VERIFIED" : "FAILED", det);
    }
}

void SmokeWorld_TickRealisticDemolRulePrep(int gen, bool isHost,
                                           unsigned long long prepTick, unsigned long long tick)
{
    (void)gen;
    if (!isHost || !s_worldExeBase || prepTick == 0ULL) return;
    if (!s_wave2.demolRuleChecked && tick >= prepTick) {
        s_wave2.demolRuleChecked = true;
        int curRule = 0;
        if (SafeReadPod(reinterpret_cast<const int*>(s_worldExeBase + WORLD_RVA + 0x5E0u), &curRule) &&
            curRule <= 1 && Commands_SubmitSmokeDemolitionModeRule(2, &s_wave2.demolOrigRule)) {
            s_wave2.demolRuleModified = true;
        }
        return;
    }
    if (s_wave2.demolRuleModified && SmokeWorld_IsPausedCancelDemolishDone() &&
        tick > s_wave2.pausedCancelTick + 1ULL) {
        s_wave2.demolRuleModified = false;
        (void)Commands_SubmitSmokeDemolitionModeRule(s_wave2.demolOrigRule, nullptr);
    }
}

bool SmokeWorld_IsPausedBlueprintDemolishDone()
{
    return s_wave2.pausedDemoPhase == SW_DONE;
}

void SmokeWorld_TickPausedBlueprintDemolish(int gen, bool isHost, unsigned long long tick)
{
    if (!isHost || !s_worldExeBase || s_wave2.pausedDemoPhase == SW_DONE) return;
    if (s_wave2.pausedDemoPhase == SW_PENDING) {
        if (!s_wave2.hasCoResBlueprint) {
            s_wave2.pausedDemoPhase = SW_DONE;
            LogWorldAct(gen, tick, "PAUSED_BLUEPRINT_DEMOLISH_DRAIN", "HOST", "FAILED", "no_co_res_blueprint");
            return;
        }
        unsigned long long ea8 = 0;
        if (!SmokeProbe_ReadBuildingFieldAtPos(s_wave2.coResPos, s_wave2.coResCat,
                                               BLD_IS_DEMOLITION_SITE_OFFSET, 1u, &ea8)) {
            s_wave2.pausedDemoPhase = SW_DONE;
            LogWorldAct(gen, tick, "PAUSED_BLUEPRINT_DEMOLISH_DRAIN", "HOST", "FAILED", "blueprint_missing_before_pause");
            return;
        }
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        s_wave2.pausedDemoBldBefore = sum.buildings;
        s_wave2.pausedDemoTick = tick;
        s_wave2.pausedDemoSubmitMs = GetTickCount64();

        SubmitDemolishBuilding(s_wave2.coResPos, s_wave2.coResCat, false);
        s_wave2.pausedDemoPhase = SW_SUBMITTED;
        char det[96] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "pausedTick=%llu,bldBefore=%d", tick, sum.buildings);
        LogWorldAct(gen, tick, "PAUSED_BLUEPRINT_DEMOLISH_DRAIN", "HOST", "SUBMITTED", det);
        return;
    }
    if (s_wave2.pausedDemoPhase == SW_SUBMITTED) {
        unsigned long long ea8 = 0;
        const bool stillPresent = SmokeProbe_ReadBuildingFieldAtPos(s_wave2.coResPos, s_wave2.coResCat,
                                                                    BLD_IS_DEMOLITION_SITE_OFFSET, 1u, &ea8);
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        if (!stillPresent && sum.buildings < s_wave2.pausedDemoBldBefore) {
            s_wave2.pausedDemoPhase = SW_DONE;
            s_wave2.hasCoResBlueprint = false;
            const unsigned long long tickDelta = (tick >= s_wave2.pausedDemoTick)
                ? (tick - s_wave2.pausedDemoTick) : 0ULL;
            const bool ok = (tickDelta == 0ULL);
            char det[96] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "bld=%d->%d,tickDelta=%llu,goneWhilePaused=1",
                        s_wave2.pausedDemoBldBefore, sum.buildings, tickDelta);
            LogWorldAct(gen, tick, "PAUSED_BLUEPRINT_DEMOLISH_DRAIN", "HOST", ok ? "VERIFIED" : "FAILED", det);
            return;
        }
        if (GetTickCount64() - s_wave2.pausedDemoSubmitMs >= 2200ULL) {
            s_wave2.pausedDemoPhase = SW_DONE;
            char det[96] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "timeout_present=%d,ea8=%llu,bld=%d->%d",
                        stillPresent ? 1 : 0, ea8, s_wave2.pausedDemoBldBefore, sum.buildings);
            LogWorldAct(gen, tick, "PAUSED_BLUEPRINT_DEMOLISH_DRAIN", "HOST", "FAILED", det);
        }
    }
}

bool SmokeWorld_IsPausedCancelDemolishDone()
{
    return s_wave2.pausedCancelPhase >= 4;
}

static bool RunLiveBuildingSwitchCancelProbe(const unsigned char* exe, unsigned long long depotPtr,
                                             bool* outEb1Masked, bool* outEb0Cap)
{
    *outEb1Masked = false;
    *outEb0Cap = false;
    if (!exe || !IsPointerLikeX64(static_cast<uintptr_t>(depotPtr)) || !Commands_Capturing()) return false;
    uint32_t origWord = 0u;
    unsigned char prevPress = 0u;
    if (!SafeReadPod(reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(depotPtr) + BLD_CANCEL_DEMOLISH_OFFSET), &origWord) ||
        !SafeReadPod(exe + SWITCH_PRESS_RVA, &prevPress)) {
        return false;
    }
    if (!SafeWritePod(const_cast<unsigned char*>(exe) + SWITCH_PRESS_RVA, static_cast<unsigned char>(1u))) {
        return false;
    }
    void* const cancelAddr = reinterpret_cast<void*>(static_cast<uintptr_t>(depotPtr) + BLD_CANCEL_DEMOLISH_OFFSET);
    // 1) Mutate only byte +0xEB1 (DemolishHook byte): BuildingSwitches MUST mask it out (no revert, no cmd).
    BuildingSwitches_Before(false);
    (void)SafeWritePod(cancelAddr, origWord ^ 0x00000100u);
    BuildingSwitches_After(false);
    uint32_t afterNoise = 0u;
    if (SafeReadPod(cancelAddr, &afterNoise) && afterNoise == (origWord ^ 0x00000100u)) {
        *outEb1Masked = true;
    }
    (void)SafeWritePod(cancelAddr, origWord);

    // 2) Set byte +0xEB0 = 1 (Cancel Demolition): BuildingSwitches captures it and reverts low byte locally.
    BuildingSwitches_Before(false);
    (void)SafeWritePod(cancelAddr, origWord | 0x00000001u);
    BuildingSwitches_After(false);
    uint32_t afterCap = 0u;
    if (SafeReadPod(cancelAddr, &afterCap) && ((afterCap & 0xFFu) == (origWord & 0xFFu))) {
        *outEb0Cap = true;
    }
    (void)SafeWritePod(const_cast<unsigned char*>(exe) + SWITCH_PRESS_RVA, prevPress);
    return *outEb1Masked && *outEb0Cap;
}

void SmokeWorld_TickPausedCancelDemolish(int gen, bool isHost, bool hasDepot,
                                         const float depotPos[3], int depotCat,
                                         unsigned long long tick)
{
    if (!isHost || !s_worldExeBase || s_wave2.pausedCancelPhase >= 4) return;
    if (s_wave2.pausedCancelPhase == 0) {
        if (!hasDepot || !depotPos) {
            s_wave2.pausedCancelPhase = 4;
            LogWorldAct(gen, tick, "PAUSED_CANCEL_DEMOLISH_AND_HOOK_DEDUP", "HOST", "FAILED", "no_host_depot");
            return;
        }
        const unsigned long long depotPtr = SmokeProbe_FindBuildingPtrAtPos(depotPos, depotCat);
        int32_t demolModeRule = 0;
        unsigned long long ea8 = 1ULL;
        int bldId = 0;
        (void)SafeReadPod(reinterpret_cast<const int32_t*>(s_worldExeBase + WORLD_RVA + 0x5E0u), &demolModeRule);
        if (!depotPtr ||
            !SmokeProbe_ReadBuildingFieldAtPos(depotPos, depotCat, BLD_IS_DEMOLITION_SITE_OFFSET, 1u, &ea8) ||
            ea8 != 0ULL || demolModeRule <= 1 ||
            !SafeReadPod(reinterpret_cast<const int*>(static_cast<uintptr_t>(depotPtr)), &bldId)) {
            s_wave2.pausedCancelPhase = 4;
            LogWorldAct(gen, tick, "PAUSED_CANCEL_DEMOLISH_AND_HOOK_DEDUP", "HOST", "FAILED", "depot_or_rule_not_ready");
            return;
        }
        s_wave2.pausedCancelHookUiOk = DemolishHook_CanTakeCallerForTest(0x83DA62ULL);
        DemolishHook_Reset();
        const bool d0 = !DemolishHook_CheckAndRecordPendingForTest(bldId, 1000ULL);
        const bool d1 = DemolishHook_CheckAndRecordPendingForTest(bldId, 1100ULL);
        const bool d2 = !DemolishHook_CheckAndRecordPendingForTest(bldId, 1400ULL);
        DemolishHook_Reset();
        s_wave2.pausedCancelDedupOk = (d0 && d1 && d2);
        s_wave2.pausedCancelTick = tick;
        s_wave2.pausedCancelStageMs = GetTickCount64();
        SubmitDemolishBuilding(depotPos, depotCat, false);
        s_wave2.pausedCancelPhase = 1;
        LogWorldAct(gen, tick, "PAUSED_CANCEL_DEMOLISH_AND_HOOK_DEDUP", "HOST", "SUBMITTED", "realistic_demolish_on_pause");
        return;
    }

    if (s_wave2.pausedCancelPhase == 1) {
        unsigned long long ea8 = 0ULL;
        unsigned long long timerBits = 0ULL;
        if (SmokeProbe_ReadBuildingFieldAtPos(depotPos, depotCat, BLD_IS_DEMOLITION_SITE_OFFSET, 1u, &ea8) &&
            ea8 != 0ULL &&
            SmokeProbe_ReadBuildingFieldAtPos(depotPos, depotCat, BLD_DEMOLISH_TIMER_OFFSET, 4u, &timerBits)) {
            uint32_t u32 = static_cast<uint32_t>(timerBits);
            float t = 0.0f;
            memcpy(&t, &u32, sizeof(t));
            s_wave2.pausedCancelTimer = t;
            SubmitDemolishBuilding(depotPos, depotCat, false); // duplicate LS_CMD_DEMOLISH -> idempotent_skip
            s_wave2.pausedCancelStageMs = GetTickCount64();
            s_wave2.pausedCancelPhase = 2;
            return;
        }
        if (GetTickCount64() - s_wave2.pausedCancelStageMs >= 2000ULL) {
            const unsigned long long depotPtr = SmokeProbe_FindBuildingPtrAtPos(depotPos, depotCat);
            unsigned long long col = 0ULL, site5D0 = 0ULL, progBits = 0ULL;
            float prog = 0.0f;
            int curRule = -1;
            if (depotPtr) {
                (void)SmokeProbe_ReadBuildingFieldAtPos(depotPos, depotCat, 0x761u, 1u, &col);
                (void)SmokeProbe_ReadBuildingFieldAtPos(depotPos, depotCat, BLD_PROGRESS_OFFSET, 4u, &progBits);
                (void)SmokeProbe_ReadBuildingFieldAtPos(depotPos, depotCat, BLD_CONSTR_SITE_PTR_OFFSET, 8u, &site5D0);
                uint32_t u32 = static_cast<uint32_t>(progBits);
                memcpy(&prog, &u32, sizeof(prog));
            }
            (void)SafeReadPod(s_worldExeBase + WORLD_RVA + 0x5E0u, &curRule);
            DiagLog_Printf("SMOKE",
                           "[SMOKE_CANCEL_DEMOL_TIMEOUT] ptr=0x%llX ea8=%llu col=%u prog=%.2f site5D0=0x%llX rule=%d",
                           depotPtr, ea8, static_cast<unsigned>(col), prog, site5D0, curRule);
            s_wave2.pausedCancelPhase = 4;
            LogWorldAct(gen, tick, "PAUSED_CANCEL_DEMOLISH_AND_HOOK_DEDUP", "HOST", "FAILED", "demol_site_timeout");
        }
        return;
    }

    if (s_wave2.pausedCancelPhase == 2) {
        if (GetTickCount64() - s_wave2.pausedCancelStageMs < 350ULL) return;
        const unsigned long long depotPtr = SmokeProbe_FindBuildingPtrAtPos(depotPos, depotCat);
        (void)RunLiveBuildingSwitchCancelProbe(s_worldExeBase, depotPtr,
                                               &s_wave2.pausedCancelEb1Masked,
                                               &s_wave2.pausedCancelEb0Cap);
        s_wave2.pausedCancelStageMs = GetTickCount64();
        s_wave2.pausedCancelPhase = 3;
        return;
    }

    if (s_wave2.pausedCancelPhase == 3) {
        unsigned long long ea8 = 1ULL;
        unsigned long long progBits = 0ULL;
        float prog = 0.0f;
        const bool present = SmokeProbe_ReadBuildingFieldAtPos(depotPos, depotCat, BLD_IS_DEMOLITION_SITE_OFFSET, 1u, &ea8) &&
            SmokeProbe_ReadBuildingFieldAtPos(depotPos, depotCat, BLD_PROGRESS_OFFSET, 4u, &progBits);
        if (present) {
            uint32_t u32 = static_cast<uint32_t>(progBits);
            memcpy(&prog, &u32, sizeof(prog));
        }
        if (present && ea8 == 0ULL && prog >= 1.0f) {
            s_wave2.pausedCancelPhase = 4;
            const unsigned long long tickDelta = (tick >= s_wave2.pausedCancelTick)
                ? (tick - s_wave2.pausedCancelTick) : 0ULL;
            const bool timerOk = (s_wave2.pausedCancelTimer > 0.0f && s_wave2.pausedCancelTimer < 12.0f);
            const bool ok = s_wave2.pausedCancelHookUiOk && s_wave2.pausedCancelDedupOk &&
                            s_wave2.pausedCancelEb1Masked && s_wave2.pausedCancelEb0Cap &&
                            timerOk && (tickDelta == 0ULL);
            DiagLog_Printf("SMOKE",
                           "[SMOKE_CANCEL_DEMOL] hookUi=%u dedup=%u eb1Masked=%u eb0Cap=%u timer=%.2f tickDelta=%llu restored=1",
                           s_wave2.pausedCancelHookUiOk ? 1u : 0u, s_wave2.pausedCancelDedupOk ? 1u : 0u,
                           s_wave2.pausedCancelEb1Masked ? 1u : 0u, s_wave2.pausedCancelEb0Cap ? 1u : 0u,
                           static_cast<double>(s_wave2.pausedCancelTimer), tickDelta);
            char det[128] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE,
                        "ui=%u,dedup=%u,eb1Mask=%u,eb0Cap=%u,timer=%.2f,tickDelta=%llu",
                        s_wave2.pausedCancelHookUiOk ? 1u : 0u, s_wave2.pausedCancelDedupOk ? 1u : 0u,
                        s_wave2.pausedCancelEb1Masked ? 1u : 0u, s_wave2.pausedCancelEb0Cap ? 1u : 0u,
                        static_cast<double>(s_wave2.pausedCancelTimer), tickDelta);
            LogWorldAct(gen, tick, "PAUSED_CANCEL_DEMOLISH_AND_HOOK_DEDUP", "HOST",
                        ok ? "VERIFIED" : "FAILED", det);
            return;
        }
        if (GetTickCount64() - s_wave2.pausedCancelStageMs >= 2500ULL) {
            s_wave2.pausedCancelPhase = 4;
            LogWorldAct(gen, tick, "PAUSED_CANCEL_DEMOLISH_AND_HOOK_DEDUP", "HOST", "FAILED", "cancel_drain_timeout");
        }
    }
}

static bool FindHostHeldFrameTargetVehicle(int excludeVehIdx, unsigned long long* outPtr,
                                           int* outId, int* outCat, float outPos[3], unsigned* outStops)
{
    if (outPtr) *outPtr = 0ULL;
    if (outId) *outId = 0;
    if (outCat) *outCat = -1;
    if (outStops) *outStops = 0u;
    if (!s_worldExeBase) return false;

    uintptr_t vecRange[2] = {};
    if (!SafeMemcpyPod(vecRange, s_worldExeBase + VEC_VEHICLES_BEGIN_RVA, sizeof(vecRange)) ||
        !IsPointerLikeX64(vecRange[0]) || vecRange[1] <= vecRange[0] ||
        ((vecRange[1] - vecRange[0]) % sizeof(uintptr_t)) != 0u) {
        return false;
    }
    const size_t total = static_cast<size_t>((vecRange[1] - vecRange[0]) / sizeof(uintptr_t));
    if (total > 65536u) return false;

    const bool twoStates = TwoStates_IsActive();
    int bestTier = 0;
    unsigned long long bestPtr = 0ULL;
    int bestId = 0;
    int bestCat = -1;
    unsigned bestStops = 0u;
    float bestPos[3] = {};

    const int maxPasses = (excludeVehIdx >= 0) ? 2 : 1;
    for (int pass = 0; pass < maxPasses && !bestPtr; ++pass) {
        for (size_t i = total; i > 0u; --i) {
            if (pass == 0 && static_cast<int>(i - 1u) == excludeVehIdx) continue;
            uintptr_t veh = 0;
            int vehId = 0;
            uintptr_t vtype = 0;
            int cat = -1;
            float pos[3] = {};
            if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(vecRange[0] + (i - 1u) * sizeof(uintptr_t)), &veh) ||
                !IsPointerLikeX64(veh) ||
                !SafeReadPod(reinterpret_cast<const int*>(veh + VEH_ID_OFFSET), &vehId) ||
                !SafeMemcpyPod(pos, reinterpret_cast<const void*>(veh + VEH_POS_OFFSET), sizeof(pos)) ||
                !isfinite(pos[0]) || !isfinite(pos[1]) || !isfinite(pos[2])) {
                continue;
            }
            if (twoStates && TwoStates_GetVehicleOwner(vehId, reinterpret_cast<const BYTE*>(veh)) != 1) {
                continue;
            }
            if (SafeReadPod(reinterpret_cast<const uintptr_t*>(veh + VEH_TYPE_PTR_OFFSET), &vtype) &&
                IsPointerLikeX64(vtype)) {
                (void)SafeReadPod(reinterpret_cast<const int*>(vtype + VEH_TYPE_CATEGORY_OFFSET), &cat);
            }
            unsigned stops = 0u;
            (void)SmokeProbe_ReadVehicleStopCount(static_cast<unsigned long long>(veh), &stops);
            uintptr_t curBld = 0;
            (void)SafeReadPod(reinterpret_cast<const uintptr_t*>(veh + VEH_CUR_BLD_OFFSET), &curBld);
            const int parkClass = SmokeProbe_ClassifyVehicleParkingForStops(static_cast<unsigned long long>(veh));

            int tier = 1;
            if (cat == 10 && stops > 0u) tier = 5;
            else if ((cat == 1 || cat == 2) && parkClass == 2) tier = 4;
            else if ((cat == 1 || cat == 2) && parkClass == 1 && IsPointerLikeX64(curBld)) tier = 3;
            else if ((cat == 1 || cat == 2) && parkClass == 1) tier = 2;

            if (tier > bestTier) {
                bestTier = tier;
                bestPtr = static_cast<unsigned long long>(veh);
                bestId = vehId;
                bestCat = cat;
                bestStops = stops;
                memcpy(bestPos, pos, sizeof(pos));
                if (tier == 5) break;
            }
        }
    }
    if (!bestPtr) return false;
    if (outPtr) *outPtr = bestPtr;
    if (outId) *outId = bestId;
    if (outCat) *outCat = bestCat;
    if (outPos) memcpy(outPos, bestPos, sizeof(bestPos));
    if (outStops) *outStops = bestStops;
    return true;
}

static bool FinishOrDeleteHeldFrameStop(SmokeWorldScenarios* s, unsigned long long tick,
                                         unsigned stopIdx, const char* failReason)
{
    bool deleted = !s || !s->hfAddedTempStop;
    if (s && s->hfAddedTempStop && s->hfVehPtr && Commands_Capturing()) {
        const unsigned long long args[7] = {
            s->hfVehPtr, static_cast<unsigned long long>(stopIdx),
            0ULL, 0ULL, 0ULL, 0ULL, 0ULL
        };
        unsigned char msgBuf[256] = {};
        size_t msgSize = 0;
        if (GameCalls_CaptureMsgForTest(0x818D5Du, args, msgBuf, sizeof(msgBuf), &msgSize) &&
            msgSize > 0 && msgSize <= sizeof(msgBuf)) {
            Commands_Submit(LS_CMD_GAME_CALL, msgBuf, msgSize);
            deleted = true;
        }
    }
    if (failReason && s) {
        s->hfVehPhase = 5;
        LogWorldAct(s->generation, tick, "HELDFRAME_VEH_CARGO_STOP_HOST", "HOST", "FAILED", failReason);
    }
    return deleted;
}

static bool SubmitPersistentTempVehicleStop(unsigned long long vehPtr, const float pos[3])
{
    if (s_worldExeBase && Commands_Capturing()) {
        static const struct { unsigned enableOff; unsigned worldOff; unsigned siteRva; } kBorderSites[2] = {
            { WORLD_HAS_SOVIET_BORDER_OFFSET, WORLD_SOVIET_BORDER_BLD_OFF,  0x81873Au },
            { WORLD_HAS_NATO_BORDER_OFFSET,   WORLD_WESTERN_BORDER_BLD_OFF, 0x818A2Cu },
        };
        for (int pass = 0; pass < 2; ++pass) {
            for (const auto& bs : kBorderSites) {
                if (pass == 0) {
                    unsigned char enabled = 0u;
                    if (!SafeReadPod(s_worldExeBase + WORLD_RVA + bs.enableOff, &enabled) || enabled == 0u) {
                        continue;
                    }
                }
                uintptr_t borderPtr = 0;
                if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(s_worldExeBase + WORLD_RVA + bs.worldOff), &borderPtr) ||
                    !IsPointerLikeX64(borderPtr)) {
                    continue;
                }
                const unsigned long long addArgs[7] = {
                    vehPtr, static_cast<unsigned long long>(borderPtr),
                    static_cast<unsigned long long>(static_cast<unsigned>(-1)),
                    0ULL, 0ULL, 0ULL, 0ULL
                };
                unsigned char msgBuf[256] = {};
                size_t msgSize = 0;
                if (GameCalls_CaptureMsgForTest(bs.siteRva, addArgs, msgBuf, sizeof(msgBuf), &msgSize) &&
                    msgSize > 0 && msgSize <= sizeof(msgBuf)) {
                    Commands_Submit(LS_CMD_GAME_CALL, msgBuf, msgSize);
                    return true;
                }
            }
        }
    }
    float target[3] = {
        pos[0] + ((pos[0] >= 0.0f) ? 60.0f : -60.0f),
        pos[1],
        pos[2] + ((pos[2] >= 0.0f) ? 60.0f : -60.0f),
    };
    if (target[0] > 8000.0f) target[0] = pos[0] - 60.0f;
    if (target[0] < -8000.0f) target[0] = pos[0] + 60.0f;
    if (target[2] > 8000.0f) target[2] = pos[2] - 60.0f;
    if (target[2] < -8000.0f) target[2] = pos[2] + 60.0f;
    return RouteTools_SubmitSmokeGoThere(vehPtr, target);
}

static void InitHeldFrameVehCargoStop(SmokeWorldScenarios* s, int excludeVehIdx, unsigned long long tick)
{
    float pos[3] = {};
    unsigned stops = 0u;
    if (!FindHostHeldFrameTargetVehicle(excludeVehIdx, &s->hfVehPtr, &s->hfVehId, &s->hfVehCat, pos, &stops)) {
        FinishOrDeleteHeldFrameStop(s, tick, 0u, "no_owned_vehicle");
        return;
    }
    HeldFrameDiagStats hfBefore = {};
    HeldFrame_GetDiagStats(&hfBefore);
    s->hfDrawnBefore = hfBefore.heldFramesDrawn;
    s->hfClearParkBefore = hfBefore.clearParkSkipped;
    HeldFrame_TestClearParkBypass(true);

    if (s->hfVehCat == 10 && stops > 0u) {
        s->hfAddedTempStop = false;
        s->hfStopIdx = stops - 1u;
        s->hfSeededStops = stops;
        s->hfWaitTick = tick;
    } else {
        if (!SubmitPersistentTempVehicleStop(s->hfVehPtr, pos)) {
            FinishOrDeleteHeldFrameStop(s, tick, 0u, "temp_stop_submit_failed");
            return;
        }
        s->hfAddedTempStop = true;
        s->hfWaitTick = tick + 25ULL;
    }
    s->hfVehPhase = 1;
    char det[64] = {};
    _snprintf_s(det, sizeof(det), _TRUNCATE, "vehId=%d,cat=%d,tempStop=%d",
                s->hfVehId, s->hfVehCat, s->hfAddedTempStop ? 1 : 0);
    LogWorldAct(s->generation, tick, "HELDFRAME_VEH_CARGO_STOP_HOST", "HOST", "SUBMITTED", det);
}

void SmokeWorld_TickHeldFrameVehCargoStop(SmokeWorldScenarios* s, bool isHost, int excludeVehIdx,
                                          unsigned long long startTick, unsigned long long tick)
{
    if (!s || !isHost || !s_worldExeBase || startTick == 0ULL || s->hfVehPhase >= 5) return;

    if (s->hfVehPhase == 0) {
        if (tick >= startTick) {
            InitHeldFrameVehCargoStop(s, excludeVehIdx, tick);
        }
        return;
    }

    if (!SmokeProbe_IsObjectPtrLiveWithId(s_worldExeBase, VEC_VEHICLES_BEGIN_RVA,
                                          VEH_ID_OFFSET, s->hfVehPtr, s->hfVehId)) {
        FinishOrDeleteHeldFrameStop(s, tick, s->hfStopIdx, "vehicle_not_live");
        return;
    }

    if (s->hfVehPhase == 1) {
        unsigned recCount = 0u;
        const bool haveCnt = SmokeProbe_ReadVehicleStopCount(s->hfVehPtr, &recCount) && recCount > 0u;
        const unsigned idx = haveCnt ? (recCount - 1u) : 0u;
        unsigned char preFlag = 0u;
        unsigned preVec0 = 0u;
        const bool ready = haveCnt && CargoSettings_ReadSmokeHalfState(0, s->hfVehPtr, 0ULL, idx, &preFlag, &preVec0);
        if (!ready && tick < s->hfWaitTick) return;
        if (!ready) {
            FinishOrDeleteHeldFrameStop(s, tick, idx, "stop_not_ready");
            return;
        }
        s->hfStopIdx = idx;
        s->hfSeededStops = recCount;
        if (!CargoSettings_SubmitSmokeVehicleStop(s->hfVehPtr, idx, true, true)) {
            FinishOrDeleteHeldFrameStop(s, tick, idx, "submit_enable_failed");
            return;
        }
        s->hfWaitTick = tick + 25ULL;
        s->hfVehPhase = 2;
        return;
    }

    if (s->hfVehPhase == 2) {
        unsigned char flag = 0u;
        unsigned vec0 = 0u;
        const bool haveState = CargoSettings_ReadSmokeHalfState(0, s->hfVehPtr, 0ULL, s->hfStopIdx, &flag, &vec0);
        const bool applied = haveState && flag == 1u && vec0 > 0u;
        if (!applied && tick < s->hfWaitTick) return;
        if (!applied) {
            unsigned curStops = 0u;
            (void)SmokeProbe_ReadVehicleStopCount(s->hfVehPtr, &curStops);
            char det[64] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "stop_enable_timeout(stops=%u,ok=%d,flag=%u,vec0=%u)",
                        curStops, haveState ? 1 : 0, static_cast<unsigned>(flag), vec0);
            FinishOrDeleteHeldFrameStop(s, tick, s->hfStopIdx, det);
            return;
        }
        if (!CargoSettings_SubmitSmokeVehicleStop(s->hfVehPtr, s->hfStopIdx, false, false)) {
            FinishOrDeleteHeldFrameStop(s, tick, s->hfStopIdx, "submit_clear_failed");
            return;
        }
        s->hfWaitTick = tick + 25ULL;
        s->hfVehPhase = 3;
        return;
    }

    if (s->hfVehPhase == 3) {
        unsigned char flag = 255u;
        unsigned vec0 = 99u;
        const bool haveState = CargoSettings_ReadSmokeHalfState(0, s->hfVehPtr, 0ULL, s->hfStopIdx, &flag, &vec0);
        const bool cleared = haveState && flag == 0u && vec0 == 0u;
        if (!cleared && tick < s->hfWaitTick) return;
        if (!cleared) {
            unsigned curStops = 0u;
            (void)SmokeProbe_ReadVehicleStopCount(s->hfVehPtr, &curStops);
            char det[64] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "stop_clear_timeout(stops=%u,ok=%d,flag=%u,vec0=%u)",
                        curStops, haveState ? 1 : 0, static_cast<unsigned>(flag), vec0);
            FinishOrDeleteHeldFrameStop(s, tick, s->hfStopIdx, det);
            return;
        }
        if (s->hfAddedTempStop) {
            if (!FinishOrDeleteHeldFrameStop(s, tick, s->hfStopIdx, nullptr)) {
                s->hfVehPhase = 5;
                LogWorldAct(s->generation, tick, "HELDFRAME_VEH_CARGO_STOP_HOST", "HOST", "FAILED", "delete_stop_failed");
                return;
            }
            s->hfWaitTick = tick + 25ULL;
        } else {
            s->hfWaitTick = tick;
        }
        s->hfVehPhase = 4;
        return;
    }

    if (s->hfVehPhase == 4) {
        unsigned curStops = 0u;
        (void)SmokeProbe_ReadVehicleStopCount(s->hfVehPtr, &curStops);
        const bool stopDone = !s->hfAddedTempStop || (curStops < s->hfSeededStops);
        if (!stopDone && tick < s->hfWaitTick) return;

        HeldFrameDiagStats hfAfter = {};
        HeldFrame_GetDiagStats(&hfAfter);
        const unsigned long long dDrawn = (hfAfter.heldFramesDrawn >= s->hfDrawnBefore)
            ? (hfAfter.heldFramesDrawn - s->hfDrawnBefore) : 0ULL;
        const unsigned long long dClearPark = (hfAfter.clearParkSkipped >= s->hfClearParkBefore)
            ? (hfAfter.clearParkSkipped - s->hfClearParkBefore) : 0ULL;
        const bool ok = stopDone && (hfAfter.restoreRefusals == 0ULL) &&
                        (hfAfter.guardFallbacks == 0ULL) && (dClearPark >= 1ULL);
        s->hfVehPhase = 5;
        DiagLog_Printf("SMOKE",
                       "[SMOKE_HELDFRAME] vehId=%d cat=%d stops=%u->%u drawn=+%llu clearPark=+%llu refusals=%llu fallbacks=%llu",
                       s->hfVehId, s->hfVehCat, s->hfSeededStops, curStops,
                       dDrawn, dClearPark, hfAfter.restoreRefusals, hfAfter.guardFallbacks);
        char det[128] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE,
                    "vehId=%d,cat=%d,drawn=+%llu,clearPark=+%llu,refusals=%llu,fallbacks=%llu",
                    s->hfVehId, s->hfVehCat, dDrawn, dClearPark,
                    hfAfter.restoreRefusals, hfAfter.guardFallbacks);
        LogWorldAct(s->generation, tick, "HELDFRAME_VEH_CARGO_STOP_HOST", "HOST", ok ? "VERIFIED" : "FAILED", det);
    }
}

static void CleanupActiveBldScrubPair(SmokeWorldScenarios* s, bool demolishRes, bool demolishUnfin)
{
    if (!s) return;
    if (demolishRes) SubmitDemolishBuilding(s->bldScrubResPos, s->bldScrubResCat, true);
    if (demolishUnfin) SubmitDemolishBuilding(s->bldScrubUnfinPos, s->bldScrubUnfinCat, true);
    if (s->bldScrubRuleMod) {
        s->bldScrubRuleMod = false;
        (void)Commands_SubmitSmokeDemolitionModeRule(s->bldScrubOrigRule, nullptr);
    }
}

static void ReadActiveBldResCollapseState(unsigned long long resPtr, int* outRule,
                                          unsigned char* outCol, int* outEa8,
                                          float* outTimer, int* outCitNow)
{
    if (outRule) {
        *outRule = -1;
        (void)SafeReadPod(reinterpret_cast<const int*>(s_worldExeBase + WORLD_RVA + 0x5E0u), outRule);
    }
    if (outCol) *outCol = 0u;
    if (outEa8) *outEa8 = 0;
    if (outTimer) *outTimer = 0.0f;
    if (outCitNow) *outCitNow = 0;
    if (!resPtr) return;
    if (outCol) (void)SafeReadPod(reinterpret_cast<const unsigned char*>(resPtr + 0x761u), outCol);
    if (outEa8) {
        uint8_t ea8Byte = 0u;
        (void)SafeReadPod(reinterpret_cast<const uint8_t*>(resPtr + BLD_IS_DEMOLITION_SITE_OFFSET), &ea8Byte);
        *outEa8 = static_cast<int>(ea8Byte);
    }
    if (outTimer) (void)SafeReadPod(reinterpret_cast<const float*>(resPtr + 0xEACu), outTimer);
    if (outCitNow) (void)SmokeProbe_ReadBuildingCitizenCount(resPtr, outCitNow);
}

void SmokeWorld_TickActiveBldDemolishScrub(SmokeWorldScenarios* s, bool isHost,
                                          unsigned long long startTick, unsigned long long tick)
{
    if (!s || !isHost || !s_worldExeBase || startTick == 0ULL || s->bldScrubPhase >= 4) return;

    if (s->bldScrubPhase == 0) {
        if (tick < startTick) return;
        char resType[64] = {};
        if (!SmokeProbe_FindSmallestResidentialTypeInMenu(resType, sizeof(resType)) &&
            !SmokeProbe_FindResidentialTypeInMenu(resType, sizeof(resType))) {
            s->bldScrubPhase = 4;
            LogWorldAct(s->generation, tick, "ACTIVE_BLD_DEMOLISH_SCRUB_HOST", "HOST", "FAILED", "no_res_type");
            return;
        }
        float cands[4][3] = {};
        const int nCand = SmokeProbe_FindClearBuildSites(1, false, 40.0f, cands, nullptr, 4);
        if (nCand < 2) {
            s->bldScrubPhase = 4;
            LogWorldAct(s->generation, tick, "ACTIVE_BLD_DEMOLISH_SCRUB_HOST", "HOST", "FAILED", "need_two_clear_sites");
            return;
        }
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        s->bldScrubBefore = sum.buildings;
        memcpy(s->bldScrubResCand, cands[nCand - 1], sizeof(s->bldScrubResCand));
        memcpy(s->bldScrubUnfinCand, cands[nCand - 2], sizeof(s->bldScrubUnfinCand));
        SubmitPlaceBuilding(resType, s->bldScrubResCand, true, 0);
        SubmitPlaceBuilding(resType, s->bldScrubUnfinCand, false, 0);
        s->bldScrubWaitTick = tick + 25ULL;
        s->bldScrubPhase = 1;
        LogWorldAct(s->generation, tick, "ACTIVE_BLD_DEMOLISH_SCRUB_HOST", "HOST", "SUBMITTED", resType);
        return;
    }

    if (s->bldScrubPhase == 1) {
        const bool gotRes = SmokeProbe_FindNewestBuildingNear(s->bldScrubResCand, 24.0f,
                                                              s->bldScrubResPos, &s->bldScrubResCat);
        const bool gotUnfin = SmokeProbe_FindNewestBuildingNear(s->bldScrubUnfinCand, 24.0f,
                                                                s->bldScrubUnfinPos, &s->bldScrubUnfinCat);
        float resProg = 0.0f;
        const bool resBuilt = gotRes &&
            ReadBuildingB00AndProg(s->bldScrubResPos, s->bldScrubResCat, nullptr, &resProg) &&
            resProg >= 1.0f;
        if ((!gotRes || !gotUnfin || !resBuilt) && tick < s->bldScrubWaitTick) return;
        if (!gotRes || !gotUnfin || !resBuilt) {
            CleanupActiveBldScrubPair(s, gotRes, gotUnfin);
            s->bldScrubPhase = 4;
            LogWorldAct(s->generation, tick, "ACTIVE_BLD_DEMOLISH_SCRUB_HOST", "HOST", "FAILED",
                        (!gotRes || !gotUnfin) ? "place_timeout" : "res_progress_timeout");
            return;
        }
        (void)ReadBuildingB00AndProg(s->bldScrubUnfinPos, s->bldScrubUnfinCat, nullptr, &s->bldScrubUnfinProg);
        SmokeWorld_SubmitSetting(s->bldScrubUnfinPos, s->bldScrubUnfinCat, SETTINGS_FIELD_STOP, 1ULL);
        const unsigned long long resPtr = SmokeProbe_FindBuildingPtrAtPos(s->bldScrubResPos, s->bldScrubResCat);
        if (!resPtr || !GameCalls_SubmitSmokeInviteCitizensToBuilding(resPtr, 2u)) {
            CleanupActiveBldScrubPair(s, true, true);
            s->bldScrubPhase = 4;
            LogWorldAct(s->generation, tick, "ACTIVE_BLD_DEMOLISH_SCRUB_HOST", "HOST", "FAILED", "invite_submit_failed");
            return;
        }
        // Switch non-instant demolition rule (!=0) to instant (0) at least 1 tick before demolish executes.
        int curRule = 0;
        if (SafeReadPod(reinterpret_cast<const int*>(s_worldExeBase + WORLD_RVA + 0x5E0u), &curRule) &&
            curRule != 0 && Commands_SubmitSmokeDemolitionModeRule(0, &s->bldScrubOrigRule)) {
            s->bldScrubRuleMod = true;
        }
        s->bldScrubWaitTick = tick + 22ULL;
        s->bldScrubPhase = 2;
        return;
    }

    if (s->bldScrubPhase == 2) {
        const unsigned long long resPtr = SmokeProbe_FindBuildingPtrAtPos(s->bldScrubResPos, s->bldScrubResCat);
        int citCount = 0;
        const bool gotCits = resPtr && SmokeProbe_ReadBuildingCitizenCount(resPtr, &citCount) && citCount > 0;
        if (!gotCits && tick < s->bldScrubWaitTick) return;
        if (!gotCits) {
            CleanupActiveBldScrubPair(s, true, true);
            s->bldScrubPhase = 4;
            LogWorldAct(s->generation, tick, "ACTIVE_BLD_DEMOLISH_SCRUB_HOST", "HOST", "FAILED", "no_citizens_moved_in");
            return;
        }
        s->bldScrubResCitBefore = citCount;
        SubmitDemolishBuilding(s->bldScrubResPos, s->bldScrubResCat, true);
        SubmitDemolishBuilding(s->bldScrubUnfinPos, s->bldScrubUnfinCat, true);
        s->bldScrubWaitTick = tick + 75ULL;
        s->bldScrubPhase = 3;
        return;
    }

    if (s->bldScrubPhase == 3) {
        const unsigned long long resPtr = SmokeProbe_FindBuildingPtrAtPos(s->bldScrubResPos, s->bldScrubResCat);
        const bool resGone = (resPtr == 0ULL);
        const bool unfinGone = (SmokeProbe_FindBuildingPtrAtPos(s->bldScrubUnfinPos, s->bldScrubUnfinCat) == 0ULL);
        int curRuleNow = -1;
        unsigned char col761 = 0u;
        int ea8 = 0;
        float timerEac = 0.0f;
        int resCitNow = 0;
        ReadActiveBldResCollapseState(resPtr, &curRuleNow, &col761, &ea8, &timerEac, &resCitNow);
        const bool resCleared = resGone || (curRuleNow >= 0 && curRuleNow <= 1 &&
                                            col761 != 0u && ea8 != 0 && resCitNow == 0);
        if ((!resCleared || !unfinGone) && tick < s->bldScrubWaitTick) return;
        if (s->bldScrubRuleMod) {
            s->bldScrubRuleMod = false;
            (void)Commands_SubmitSmokeDemolitionModeRule(s->bldScrubOrigRule, nullptr);
        }
        const bool ok = resCleared && unfinGone && (s->bldScrubResCitBefore > 0) && (s->bldScrubUnfinProg < 1.0f);
        const unsigned long long scrubbedTotal = DemolishHook_GetScrubbedCitsCount();
        s->bldScrubPhase = 4;
        DiagLog_Printf("SMOKE",
                       "[SMOKE_BLD_SCRUB] resCitBefore=%d unfinProg=%.2f bothGone=%d scrubbedTotal=%llu resGone=%d resCitNow=%d rule=%d col=%u",
                       s->bldScrubResCitBefore, static_cast<double>(s->bldScrubUnfinProg),
                       (resCleared && unfinGone) ? 1 : 0, scrubbedTotal, resGone ? 1 : 0, resCitNow,
                       curRuleNow, static_cast<unsigned>(col761));
        char det[192] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE,
                    "resCit=%d->%d,unfinProg=%.2f,resGone=%d,resCleared=%d,unfinGone=%d,scrubbed=%llu,rule=%d,col=%u,ea8=%d,t=%.1f",
                    s->bldScrubResCitBefore, resCitNow, static_cast<double>(s->bldScrubUnfinProg),
                    resGone ? 1 : 0, resCleared ? 1 : 0, unfinGone ? 1 : 0, scrubbedTotal, curRuleNow,
                    static_cast<unsigned>(col761), ea8, static_cast<double>(timerEac));
        LogWorldAct(s->generation, tick, "ACTIVE_BLD_DEMOLISH_SCRUB_HOST", "HOST", ok ? "VERIFIED" : "FAILED", det);
    }
}

void SmokeWorld_TickDlcPowerHighAndBlock(SmokeWorldScenarios* s, bool isHost,
                                         unsigned long long startTick, unsigned long long tick)
{
    if (!s || !s_worldExeBase || startTick == 0ULL) return;
    if (s->dlcPwrArmed && tick >= startTick + 50ULL) {
        RestoreDlcMasks(s->dlcOrigHostMask, s->dlcOrigCliMask);
        s->dlcPwrArmed = false;
    }
    if (!s->dlcPwrArmed && s->dlcPwrPhase == 0 && tick >= startTick && tick < startTick + 50ULL) {
        unsigned int commonMask = 0u;
        SaveSync_GetDlcMasks(&s->dlcOrigHostMask, &s->dlcOrigCliMask, &commonMask);
        SaveSync_SetTestDlcLists("dlc2", "");
        s->dlcPwrArmed = true;
    }
    if (!isHost || s->dlcPwrPhase >= 4) return;

    if (s->dlcPwrPhase == 0 && tick >= startTick) {
        const bool allowBase = SaveSync_CheckRoadDlcAllowed(ROAD_SYNC_CATEGORY_POWER_HIGH, 20, "eletric_uhigh0");
        const bool blockDlc2 = !SaveSync_CheckRoadDlcAllowed(ROAD_SYNC_CATEGORY_POWER_HIGH, 200, "eletric_uhigh_dlc2");
        float cands[4][3] = {};
        const int nCand = SmokeProbe_FindClearBuildSites(1, false, 38.0f, cands, nullptr, 4);
        if (!allowBase || !blockDlc2 || nCand <= 0) {
            s->dlcPwrPhase = 4;
            LogWorldAct(s->generation, tick, "DLC_POWER_HIGH_AND_BLOCK_HOST", "HOST", "FAILED",
                        !allowBase ? "base_type20_blocked" : (!blockDlc2 ? "dlc2_type200_not_blocked" : "no_clear_site"));
            return;
        }
        const float* base = cands[nCand > 1 ? 1 : 0];
        const float p0[3] = { base[0] - 11.0f, base[1], base[2] + 10.0f };
        const float p1[3] = { base[0] + 11.0f, base[1], base[2] + 10.0f };
        s->dlcPwrMid[0] = base[0];
        s->dlcPwrMid[1] = base[1];
        s->dlcPwrMid[2] = base[2] + 10.0f;
        s->dlcPwrBefore = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_POWER_HIGH);
        RoadSyncRoadLink preLink = {};
        s->dlcPwrHadPreSeg = RoadSync_FindSmokeSegmentNearPos(
            ROAD_SYNC_CATEGORY_POWER_HIGH, s->dlcPwrMid, 45.0f, &preLink, nullptr, nullptr);

        SubmitStraightSegment(ROAD_SYNC_CATEGORY_POWER_HIGH, p0, p1, 200, 0, nullptr);
        s->dlcPwrWaitTick = tick + 10ULL;
        s->dlcPwrPhase = 1;
        LogWorldAct(s->generation, tick, "DLC_POWER_HIGH_AND_BLOCK_HOST", "HOST", "SUBMITTED", "blocked_200_then_base_20");
        return;
    }

    if (s->dlcPwrPhase == 1 && tick >= s->dlcPwrWaitTick) {
        const int nowCount = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_POWER_HIGH);
        RoadSyncRoadLink leakedLink = {};
        const bool hasSegNear = RoadSync_FindSmokeSegmentNearPos(
            ROAD_SYNC_CATEGORY_POWER_HIGH, s->dlcPwrMid, 45.0f, &leakedLink, nullptr, nullptr);
        if (nowCount != s->dlcPwrBefore || (!s->dlcPwrHadPreSeg && hasSegNear)) {
            s->dlcPwrPhase = 4;
            LogWorldAct(s->generation, tick, "DLC_POWER_HIGH_AND_BLOCK_HOST", "HOST", "FAILED", "dlc2_type200_mutated_net");
            return;
        }
        const float p0[3] = { s->dlcPwrMid[0] - 11.0f, s->dlcPwrMid[1], s->dlcPwrMid[2] };
        const float p1[3] = { s->dlcPwrMid[0] + 11.0f, s->dlcPwrMid[1], s->dlcPwrMid[2] };
        SubmitStraightSegment(ROAD_SYNC_CATEGORY_POWER_HIGH, p0, p1, 20, 0, nullptr);
        s->dlcPwrWaitTick = tick + 18ULL;
        s->dlcPwrPhase = 2;
        return;
    }

    if (s->dlcPwrPhase == 2) {
        const int nowCount = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_POWER_HIGH);
        if (nowCount <= s->dlcPwrBefore && tick < s->dlcPwrWaitTick) return;
        if (nowCount <= s->dlcPwrBefore) {
            s->dlcPwrPhase = 4;
            LogWorldAct(s->generation, tick, "DLC_POWER_HIGH_AND_BLOCK_HOST", "HOST", "FAILED", "base_type20_not_built");
            return;
        }
        s->dlcPwrBuilt = nowCount;
        RoadSyncRoadLink link = {};
        if (!RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_POWER_HIGH, s->dlcPwrMid, 45.0f, &link, nullptr, nullptr) ||
            !SubmitDemolishSegment(ROAD_SYNC_CATEGORY_POWER_HIGH, link, false)) {
            s->dlcPwrPhase = 4;
            LogWorldAct(s->generation, tick, "DLC_POWER_HIGH_AND_BLOCK_HOST", "HOST", "FAILED", "demol_base_missing");
            return;
        }
        s->dlcPwrWaitTick = tick + 18ULL;
        s->dlcPwrPhase = 3;
        return;
    }

    if (s->dlcPwrPhase == 3) {
        const int afterCount = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_POWER_HIGH);
        if (afterCount >= s->dlcPwrBuilt && tick < s->dlcPwrWaitTick) return;
        const bool ok = (afterCount < s->dlcPwrBuilt);
        s->dlcPwrPhase = 4;
        DiagLog_Printf("SMOKE",
                       "[SMOKE_DLC_PWR] baseType20=1 blockedType200=1 segs=%d->%d->%d netHashInv=1",
                       s->dlcPwrBefore, s->dlcPwrBuilt, afterCount);
        char det[96] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "baseType20=1,blockedType200=1,segs=%d->%d->%d",
                    s->dlcPwrBefore, s->dlcPwrBuilt, afterCount);
        LogWorldAct(s->generation, tick, "DLC_POWER_HIGH_AND_BLOCK_HOST", "HOST", ok ? "VERIFIED" : "FAILED", det);
    }
}

static int CountCat6BuildingsInWorld(const unsigned char* exe)
{
    if (!exe) return 0;
    static const unsigned kVecs[2] = { VEC_BUILDINGS_BEGIN_RVA, VEC_CONSTRUCTIONS_BEGIN_RVA };
    int total = 0;
    for (unsigned rva : kVecs) {
        uintptr_t range[2] = {};
        if (!SafeMemcpyPod(range, exe + rva, sizeof(range)) ||
            !IsPointerLikeX64(range[0]) || range[1] <= range[0] ||
            ((range[1] - range[0]) % sizeof(uintptr_t)) != 0u) {
            continue;
        }
        const size_t cnt = static_cast<size_t>((range[1] - range[0]) / sizeof(uintptr_t));
        if (cnt > 65536u) continue;
        for (size_t i = 0; i < cnt; ++i) {
            uintptr_t bld = 0;
            uintptr_t btype = 0;
            int cat = -1;
            if (SafeReadPod(reinterpret_cast<const uintptr_t*>(range[0] + i * sizeof(uintptr_t)), &bld) &&
                IsPointerLikeX64(bld) &&
                SafeReadPod(reinterpret_cast<const uintptr_t*>(bld + BLD_TYPE_OFFSET), &btype) &&
                IsPointerLikeX64(btype) &&
                SafeReadPod(reinterpret_cast<const int*>(btype + BLD_TYPE_CAT_OFF), &cat) &&
                cat == 6) {
                ++total;
            }
        }
    }
    return total;
}

bool SmokeWorld_IsCat6LshiftArmed(void)
{
    return s_cat6LshiftArmed;
}

void SmokeWorld_TickCat6LshiftProbe(SmokeWorldScenarios* s, bool isHost,
                                    unsigned long long startTick, unsigned long long tick)
{
    if (!s || !s_worldExeBase || startTick == 0ULL || s->cat6Phase >= 3) return;
    unsigned char* const lshiftPtr = const_cast<unsigned char*>(s_worldExeBase) + HUD_MOUSE_STATE_RVA + 0x2Au;

    if (s->cat6Phase == 0) {
        if (tick < startTick) return;
        s->cat6Count = CountCat6BuildingsInWorld(s_worldExeBase);
        if (s->cat6Count == 0) {
            if (isHost) {
                static const char* const kUtilNames[] = { "substation", "power_transformer_small", "transformer" };
                char utilType[64] = {};
                float cands[4][3] = {};
                if (SmokeProbe_FindBuildingTypeInMenu(kUtilNames, 3, 6u, utilType, sizeof(utilType)) &&
                    SmokeProbe_FindClearBuildSites(1, false, 30.0f, cands, nullptr, 4) > 0) {
                    memcpy(s->cat6TempCand, cands[0], sizeof(s->cat6TempCand));
                    SubmitPlaceBuilding(utilType, s->cat6TempCand, true, 0);
                    s->cat6WaitTick = tick + 12ULL;
                    s->cat6Phase = 1;
                    LogWorldAct(s->generation, tick, "CAT6_LSHIFT_DETERMINISM_PROBE", "HOST", "SUBMITTED", utilType);
                    return;
                }
            } else {
                s->cat6WaitTick = tick + 12ULL;
                s->cat6Phase = 1;
                return;
            }
        }
        s->cat6Armed = true;
        s_cat6LshiftArmed = true;
        s->cat6StartTick = tick;
        s->cat6Phase = 2;
        (void)SafeWritePod(lshiftPtr, static_cast<unsigned char>(isHost ? 0x80u : 0x00u));
        if (isHost) {
            LogWorldAct(s->generation, tick, "CAT6_LSHIFT_DETERMINISM_PROBE", "HOST", "SUBMITTED", "lshift_host_poison");
        }
        return;
    }

    if (s->cat6Phase == 1) {
        const int nowCat6 = CountCat6BuildingsInWorld(s_worldExeBase);
        if (nowCat6 == 0 && tick < s->cat6WaitTick) return;
        if (isHost && nowCat6 > 0 &&
            SmokeProbe_FindNewestBuildingNear(s->cat6TempCand, 24.0f, s->cat6TempPos, &s->cat6TempCat)) {
            s->cat6TempPlaced = true;
        }
        s->cat6Count = nowCat6;
        s->cat6Armed = true;
        s_cat6LshiftArmed = true;
        s->cat6StartTick = tick;
        s->cat6Phase = 2;
        (void)SafeWritePod(lshiftPtr, static_cast<unsigned char>(isHost ? 0x80u : 0x00u));
        return;
    }

    if (s->cat6Phase == 2) {
        if (tick < s->cat6StartTick + 10ULL) {
            (void)SafeWritePod(lshiftPtr, static_cast<unsigned char>(isHost ? 0x80u : 0x00u));
            return;
        }
        (void)SafeWritePod(lshiftPtr, static_cast<unsigned char>(0x00u));
        s->cat6Armed = false;
        s_cat6LshiftArmed = false;
        s->cat6Phase = 3;
        if (isHost) {
            if (s->cat6TempPlaced) {
                SubmitDemolishBuilding(s->cat6TempPos, s->cat6TempCat, false);
                s->cat6TempPlaced = false;
            }
            static const unsigned char kCat6Patch[2] = { 0xEB, 0x13 };
            const bool patchApplied = SafeBytesMatch(s_worldExeBase + 0x1EC822u, kCat6Patch, sizeof(kCat6Patch));
            const bool ok = patchApplied && (s->cat6Count > 0);
            DiagLog_Printf("SMOKE",
                           "[SMOKE_CAT6_LSHIFT] role=HOST cat6Blds=%d patchApplied=%u lshift=0x80 ticks=%llu->%llu restored=1",
                           s->cat6Count, patchApplied ? 1u : 0u, s->cat6StartTick, tick);
            char det[96] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "cat6Blds=%d,patch=%u,ticks=%llu->%llu",
                        s->cat6Count, patchApplied ? 1u : 0u, s->cat6StartTick, tick);
            LogWorldAct(s->generation, tick, "CAT6_LSHIFT_DETERMINISM_PROBE", "HOST", ok ? "VERIFIED" : "FAILED", det);
        }
    }
}

static bool FindActiveStorageOrProdBuilding(int* outIdx, int* outBldId,
                                            float* outProd, float* outUtil, float* outTimer)
{
    if (!s_worldExeBase) return false;
    uintptr_t beg = 0;
    uintptr_t end = 0;
    if (!SafeReadPod(s_worldExeBase + VEC_BUILDINGS_BEGIN_RVA, &beg) ||
        !SafeReadPod(s_worldExeBase + VEC_BUILDINGS_END_RVA, &end) ||
        !IsPointerLikeX64(beg) || end <= beg || ((end - beg) % sizeof(uintptr_t)) != 0u) {
        return false;
    }
    const size_t count = static_cast<size_t>((end - beg) / sizeof(uintptr_t));
    if (count > 65536u) return false;
    for (size_t i = 0; i < count; ++i) {
        uintptr_t bld = 0;
        int bldId = -1;
        float prog = 0.0f;
        float prod = 0.0f;
        float util = 0.0f;
        float timer = 0.0f;
        uintptr_t sBeg = 0;
        uintptr_t sEnd = 0;
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + i * sizeof(uintptr_t)), &bld) ||
            !IsPointerLikeX64(bld) ||
            !SafeReadPod(reinterpret_cast<const int*>(bld), &bldId) || bldId < 0 ||
            !SafeReadPod(reinterpret_cast<const float*>(bld + BLD_PROGRESS_OFFSET), &prog) || prog < 0.9999f ||
            !SafeReadPod(reinterpret_cast<const float*>(bld + BLD_UTILIZATION_RATIO_OFFSET), &util) ||
            !SafeReadPod(reinterpret_cast<const float*>(bld + BLD_PRODUCED_OFFSET), &prod) ||
            !SafeReadPod(reinterpret_cast<const float*>(bld + BLD_PRODUCED_OFFSET + 4u), &timer) ||
            !SafeReadPod(reinterpret_cast<const uintptr_t*>(bld + BLD_STORAGE_OFFSET), &sBeg) ||
            !SafeReadPod(reinterpret_cast<const uintptr_t*>(bld + BLD_STORAGE_OFFSET + 8u), &sEnd)) {
            continue;
        }
        const bool hasSlots = (sBeg != 0u && sEnd > sBeg && ((sEnd - sBeg) % BLD_STORAGE_SLOT_SIZE) == 0u);
        if (!hasSlots && fabsf(prod) <= 0.01f) continue;
        if (!isfinite(prod) || !isfinite(util) || !isfinite(timer)) continue;
        if (outIdx) *outIdx = static_cast<int>(i);
        if (outBldId) *outBldId = bldId;
        if (outProd) *outProd = prod;
        if (outUtil) *outUtil = util;
        if (outTimer) *outTimer = timer;
        return true;
    }
    return false;
}

static uintptr_t FindBuildingPtrById(int targetId)
{
    if (!s_worldExeBase || targetId < 0) return 0u;
    uintptr_t beg = 0;
    uintptr_t end = 0;
    if (!SafeReadPod(s_worldExeBase + VEC_BUILDINGS_BEGIN_RVA, &beg) ||
        !SafeReadPod(s_worldExeBase + VEC_BUILDINGS_END_RVA, &end) ||
        !IsPointerLikeX64(beg) || end <= beg || ((end - beg) % sizeof(uintptr_t)) != 0u) {
        return 0u;
    }
    const size_t count = static_cast<size_t>((end - beg) / sizeof(uintptr_t));
    if (count > 65536u) return 0u;
    for (size_t i = 0; i < count; ++i) {
        uintptr_t bld = 0;
        int id = -1;
        if (SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + i * sizeof(uintptr_t)), &bld) &&
            IsPointerLikeX64(bld) &&
            SafeReadPod(reinterpret_cast<const int*>(bld), &id) && id == targetId) {
            return bld;
        }
    }
    return 0u;
}

static void FinishNetVehRailScenario(SmokeWorldScenarios* s, unsigned long long tick,
                                     bool ok, int afterCount, int afterType,
                                     const RoadSyncRailBlockStats& stats, const char* extra)
{
    s->netVehRailPhase = 5;
    DiagLog_Printf("SMOKE",
                   "[SMOKE_NET_RAIL_VEH] railSegs=%d->%d->%d upg=%d->%d dtorScrubs=%ld unregAll=%ld invalidSkips=%ld movVeh=%d ok=%d",
                   s->netVehRailBefore, s->netVehRailBuilt, afterCount,
                   s->netVehRailOrigType, afterType,
                   stats.dtorScrubs, stats.unregisterAllCalls, stats.invalidBlockSkips,
                   s->netVehRailMovVeh, ok ? 1 : 0);
    char det[192] = {};
    _snprintf_s(det, sizeof(det), _TRUNCATE,
                "segs=%d->%d->%d,upg=%d->%d,dtor=%ld,unreg=%ld,inv=%ld,mov=%d%s%s",
                s->netVehRailBefore, s->netVehRailBuilt, afterCount,
                s->netVehRailOrigType, afterType,
                stats.dtorScrubs, stats.unregisterAllCalls, stats.invalidBlockSkips,
                s->netVehRailMovVeh, (extra && extra[0]) ? "," : "", extra ? extra : "");
    LogWorldAct(s->generation, tick, "NET_VEH_DEMOL_AND_RAIL_UPG_HOST", "HOST", ok ? "VERIFIED" : "FAILED", det);
}

void SmokeWorld_TickNetVehDemolAndRailUpg(SmokeWorldScenarios* s, bool isHost,
                                          unsigned long long startTick, unsigned long long tick)
{
    if (!s || !isHost || !s_worldExeBase || startTick == 0ULL || s->netVehRailPhase >= 5) return;

    if (s->netVehRailPhase == 0) {
        if (tick < startTick) return;
        float cands[4][3] = {};
        const int nCand = SmokeProbe_FindClearBuildSites(1, false, 44.0f, cands, nullptr, 4);
        if (nCand <= 0) {
            s->netVehRailPhase = 5;
            LogWorldAct(s->generation, tick, "NET_VEH_DEMOL_AND_RAIL_UPG_HOST", "HOST", "FAILED", "no_clear_site");
            return;
        }
        const float* base = cands[(nCand > 3) ? 3 : (nCand - 1)];
        const float zOff = -14.0f;
        const float p0[3] = { base[0] - 18.0f, base[1], base[2] + zOff };
        const float p1[3] = { base[0] + 18.0f, base[1], base[2] + zOff };
        s->netVehRailMid[0] = base[0];
        s->netVehRailMid[1] = base[1];
        s->netVehRailMid[2] = base[2] + zOff;

        // Start with base wooden rail (typeId=0, variant=0) so upgrading 0 -> 1 (concrete) always applies cleanly.
        const int typeId = 0;
        const int varId = 0;
        s->netVehRailBefore = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_RAIL);

        unsigned long long movPtr = 0ULL;
        unsigned movId = 0u;
        s->netVehRailMovVeh = SmokeProbe_FindMovingActivePathVehicle(0.0f, &movPtr, &movId, nullptr, nullptr, nullptr) ? 1 : 0;
        const RoadSyncRailBlockStats rbBefore = RoadSync_GetRailBlockStatsForTest();
        s->netVehRailDtorBefore = rbBefore.dtorScrubs;
        s->netVehRailUnregBefore = rbBefore.unregisterAllCalls;

        SubmitStraightSegment(ROAD_SYNC_CATEGORY_RAIL, p0, p1, typeId, varId, nullptr, nullptr, 8);
        s->netVehRailWaitTick = tick + 22ULL;
        s->netVehRailPhase = 1;
        LogWorldAct(s->generation, tick, "NET_VEH_DEMOL_AND_RAIL_UPG_HOST", "HOST", "SUBMITTED", "rail_build_upg_hover_demol");
        return;
    }

    if (s->netVehRailPhase == 1) {
        const int nowCount = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_RAIL);
        RoadSyncRoadLink link = {};
        int curType = 0;
        int curVar = 0;
        const bool ready = (nowCount > s->netVehRailBefore) &&
                           RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_RAIL, s->netVehRailMid,
                                                            45.0f, &link, &curType, &curVar);
        if (!ready) {
            if (tick >= s->netVehRailWaitTick) {
                const RoadSyncRailBlockStats rbNow = RoadSync_GetRailBlockStatsForTest();
                FinishNetVehRailScenario(s, tick, false, nowCount, curType, rbNow, "rail_build_timeout");
            }
            return;
        }
        if (s->netVehRailMovVeh == 0 &&
            SmokeProbe_FindMovingActivePathVehicle(0.0f, nullptr, nullptr, nullptr, nullptr, nullptr)) {
            s->netVehRailMovVeh = 1;
        }
        s->netVehRailBuilt = nowCount;
        s->netVehRailOrigType = curType;
        s->netVehRailOrigVar = curVar;
        s->netVehRailTargetType = (curType == 0) ? 1 : 0;
        // Pass oldType = -1 so ResolveUpgradeTarget applies netVehRailTargetType rather than curType.
        (void)SubmitSmokeNetUpgradePiece(ROAD_SYNC_CATEGORY_RAIL, link, s->netVehRailTargetType);
        s->netVehRailWaitTick = tick + 14ULL;
        s->netVehRailPhase = 2;
        return;
    }

    if (s->netVehRailPhase == 2 && tick >= s->netVehRailWaitTick) {
        RoadSyncRoadLink link = {};
        int afterUpgType = -1;
        if (!RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_RAIL, s->netVehRailMid,
                                              45.0f, &link, &afterUpgType, nullptr)) {
            const int nowCount = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_RAIL);
            const RoadSyncRailBlockStats rbNow = RoadSync_GetRailBlockStatsForTest();
            FinishNetVehRailScenario(s, tick, false, nowCount, afterUpgType, rbNow, "rail_lost_on_upgrade");
            return;
        }
        if (s->netVehRailMovVeh == 0 &&
            SmokeProbe_FindMovingActivePathVehicle(0.0f, nullptr, nullptr, nullptr, nullptr, nullptr)) {
            s->netVehRailMovVeh = 1;
        }
        s->netVehRailOrigVar = afterUpgType;
        (void)SubmitHoverDemolishAtPos(ROAD_SYNC_CATEGORY_RAIL, link.edgeB);
        s->netVehRailWaitTick = tick + 16ULL;
        s->netVehRailPhase = 3;
        return;
    }

    if (s->netVehRailPhase == 3 && tick >= s->netVehRailWaitTick) {
        const int afterCount = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_RAIL);
        if (s->netVehRailMovVeh == 0 &&
            SmokeProbe_FindMovingActivePathVehicle(0.0f, nullptr, nullptr, nullptr, nullptr, nullptr)) {
            s->netVehRailMovVeh = 1;
        }
        RoadSyncRoadLink remLink = {};
        if (afterCount >= s->netVehRailBuilt &&
            RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_RAIL, s->netVehRailMid, 45.0f, &remLink, nullptr, nullptr)) {
            (void)SubmitDemolishSegment(ROAD_SYNC_CATEGORY_RAIL, remLink, false);
            s->netVehRailWaitTick = tick + 16ULL;
            s->netVehRailPhase = 4;
            return;
        }
        const RoadSyncRailBlockStats rbNow = RoadSync_GetRailBlockStatsForTest();
        const bool upgOk = (s->netVehRailOrigVar == s->netVehRailTargetType);
        const bool demolOk = (afterCount < s->netVehRailBuilt);
        const bool noInvalid = (rbNow.invalidBlockSkips == 0L);
        FinishNetVehRailScenario(s, tick, upgOk && demolOk && noInvalid, afterCount, s->netVehRailOrigVar, rbNow, "hover_cut");
        return;
    }

    if (s->netVehRailPhase == 4 && tick >= s->netVehRailWaitTick) {
        const int afterCount = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_RAIL);
        const RoadSyncRailBlockStats rbNow = RoadSync_GetRailBlockStatsForTest();
        const bool upgOk = (s->netVehRailOrigVar == s->netVehRailTargetType);
        const bool demolOk = (afterCount < s->netVehRailBuilt);
        const bool noInvalid = (rbNow.invalidBlockSkips == 0L);
        FinishNetVehRailScenario(s, tick, upgOk && demolOk && noInvalid, afterCount, s->netVehRailOrigVar, rbNow, "seg_cut");
    }
}

void SmokeWorld_TickSoftSyncBldProdConverge(SmokeWorldScenarios* s, bool isHost,
                                            unsigned long long startTick, unsigned long long tick)
{
    if (!s || !s_worldExeBase || startTick == 0ULL || s->softBldPhase >= 2) return;
    if (isHost) {
        // Group B2 intentionally excludes +0xDE4 from consensus hashBuildings, so trigger one
        // authoritative SoftSync sweep right after Client perturbs +0xDE4/+0xDE0/+0xDE8.
        if (s->softBldPhase == 0 && tick >= startTick + 2ULL) {
            s->softBldPhase = 2;
            VehicleSoftSync_RequestImmediate();
        }
        return;
    }

    if (s->softBldPhase == 0 && tick >= startTick) {
        int bIdx = -1;
        int bId = -1;
        float origProd = 0.0f;
        float origUtil = 0.0f;
        float origTimer = 0.0f;
        if (!FindActiveStorageOrProdBuilding(&bIdx, &bId, &origProd, &origUtil, &origTimer)) {
            s->softBldPhase = 2;
            LogWorldAct(s->generation, tick, "SOFTSYNC_BLD_PROD_CONVERGE_CLIENT", "CLIENT", "FAILED", "no_active_storage_bld");
            return;
        }
        const uintptr_t bldPtr = FindBuildingPtrById(bId);
        if (!bldPtr) {
            s->softBldPhase = 2;
            LogWorldAct(s->generation, tick, "SOFTSYNC_BLD_PROD_CONVERGE_CLIENT", "CLIENT", "FAILED", "bld_ptr_missing");
            return;
        }
        VehicleSoftSyncDiagStats statsBefore = {};
        VehicleSoftSync_GetDiagStats(&statsBefore);
        s->softBldId = bId;
        s->softBldIdx = bIdx;
        s->softBldOrigProd = origProd;
        s->softBldPerturbedProd = origProd + 2.50f;
        s->softBldOrigUtil = origUtil;
        s->softBldOrigTimer = origTimer;
        s->softBldUpdatedBefore = statsBefore.bldUpdated;

        (void)SafeWritePod(reinterpret_cast<float*>(bldPtr + BLD_PRODUCED_OFFSET), s->softBldPerturbedProd);
        (void)SafeWritePod(reinterpret_cast<float*>(bldPtr + BLD_UTILIZATION_RATIO_OFFSET), origUtil + 0.25f);
        (void)SafeWritePod(reinterpret_cast<float*>(bldPtr + BLD_PRODUCED_OFFSET + 4u), origTimer + 0.35f);

        s->softBldWaitTick = tick + 55ULL;
        s->softBldPhase = 1;
        char det[96] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "bldId=%d,idx=%d,prod=%.2f->%.2f",
                    bId, bIdx, static_cast<double>(origProd), static_cast<double>(s->softBldPerturbedProd));
        LogWorldAct(s->generation, tick, "SOFTSYNC_BLD_PROD_CONVERGE_CLIENT", "CLIENT", "SUBMITTED", det);
        return;
    }

    if (s->softBldPhase == 1 && tick >= s->softBldWaitTick) {
        s->softBldPhase = 2;
        const uintptr_t bldPtr = FindBuildingPtrById(s->softBldId);
        float curProd = s->softBldPerturbedProd;
        float curUtil = -1.0f;
        float curTimer = -1.0f;
        const bool readOk = bldPtr &&
                            SafeReadPod(reinterpret_cast<const float*>(bldPtr + BLD_PRODUCED_OFFSET), &curProd) &&
                            SafeReadPod(reinterpret_cast<const float*>(bldPtr + BLD_UTILIZATION_RATIO_OFFSET), &curUtil) &&
                            SafeReadPod(reinterpret_cast<const float*>(bldPtr + BLD_PRODUCED_OFFSET + 4u), &curTimer);
        VehicleSoftSyncDiagStats statsAfter = {};
        VehicleSoftSync_GetDiagStats(&statsAfter);
        const unsigned long long dBldUpdated = (statsAfter.bldUpdated >= s->softBldUpdatedBefore)
            ? (statsAfter.bldUpdated - s->softBldUpdatedBefore) : 0ULL;
        const bool prodHealed = readOk && (fabsf(curProd - s->softBldPerturbedProd) >= 1.50f);
        const bool rollValid = readOk && isfinite(curUtil) && curUtil >= 0.0f &&
                               isfinite(curTimer) && curTimer >= 0.0f && curTimer <= 1.05f;
        const bool ok = (dBldUpdated >= 1ULL) && prodHealed && rollValid;
        DiagLog_Printf("SMOKE",
                       "[SMOKE_SOFTSYNC_BLD_PROD] bldId=%d origProd=%.2f perturbed=%.2f healed=%.2f origUtil=%.2f healedUtil=%.2f timer=%.2f bldUpdated=+%llu",
                       s->softBldId, static_cast<double>(s->softBldOrigProd),
                       static_cast<double>(s->softBldPerturbedProd), static_cast<double>(curProd),
                       static_cast<double>(s->softBldOrigUtil), static_cast<double>(curUtil),
                       static_cast<double>(curTimer), dBldUpdated);
        char det[128] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "bldId=%d,healed=%.2f,util=%.2f,bldUpdated=+%llu",
                    s->softBldId, static_cast<double>(curProd), static_cast<double>(curUtil), dBldUpdated);
        LogWorldAct(s->generation, tick, "SOFTSYNC_BLD_PROD_CONVERGE_CLIENT", "CLIENT", ok ? "VERIFIED" : "FAILED", det);
    }
}

void SmokeWorld_TickPostLoadTransitionParity(SmokeWorldScenarios* s, bool isHost,
                                             unsigned long long startTick, unsigned long long tick)
{
    if (!s || startTick == 0ULL || s->postLoadDone || tick < startTick) return;
    s->postLoadDone = true;
    const bool worldLoading = Determinism_WorldLoading();
    const bool loadScreen = Determinism_IsLoadingScreenActiveForTest();
    const bool inLoad = SaveSync_IsWorldLoadInProgress();
    const bool sessionRun = Determinism_SessionRunning();
    const uint64_t loadDone = Determinism_GetLoadCompletedCount();
    const bool ok = !worldLoading && !loadScreen && !inLoad && sessionRun && (loadDone >= 1ULL);
    const char* role = isHost ? "HOST" : "CLIENT";
    DiagLog_Printf("SMOKE",
                   "[SMOKE_POST_LOAD] role=%s worldLoading=%d loadScreen=%d inLoad=%d session=%d loadCompleted=%llu",
                   role, worldLoading ? 1 : 0, loadScreen ? 1 : 0, inLoad ? 1 : 0,
                   sessionRun ? 1 : 0, static_cast<unsigned long long>(loadDone));
    char det[96] = {};
    _snprintf_s(det, sizeof(det), _TRUNCATE, "loading=%d,screen=%d,inLoad=%d,sess=%d,done=%llu",
                worldLoading ? 1 : 0, loadScreen ? 1 : 0, inLoad ? 1 : 0,
                sessionRun ? 1 : 0, static_cast<unsigned long long>(loadDone));
    LogWorldAct(s->generation, tick, "POST_LOAD_TRANSITION_PARITY", role, ok ? "VERIFIED" : "FAILED", det);
}

static bool CoFail(int gen, unsigned long long tick, const char* detail)
{
    s_adv.coPhase = 5;
    LogWorldAct(gen, tick, "CO_SOURCE_REORDER_AND_OFFICE_DEMOLISH_SCRUB", "HOST", "FAILED", detail);
    return false;
}

static bool PickUnusedCoCandidate(const float usedA[3], const float usedB[3],
                                  const float usedC[3], float outPos[3])
{
    auto tooClose = [](const float a[3], const float b[3]) {
        const float dx = a[0] - b[0];
        const float dz = a[2] - b[2];
        return (dx * dx + dz * dz) < (25.0f * 25.0f);
    };
    float fresh[4][3] = {};
    const int nFresh = SmokeProbe_FindClearBuildSites(1, false, 44.0f, fresh, nullptr, 4);
    for (int i = 0; i < nFresh; ++i) {
        if ((usedA && tooClose(fresh[i], usedA)) ||
            (usedB && tooClose(fresh[i], usedB)) ||
            (usedC && tooClose(fresh[i], usedC))) {
            continue;
        }
        memcpy(outPos, fresh[i], 12);
        return true;
    }
    for (int i = 0; i < s_adv.coCandCount && i < 4; ++i) {
        if ((usedA && tooClose(s_adv.coCands[i], usedA)) ||
            (usedB && tooClose(s_adv.coCands[i], usedB)) ||
            (usedC && tooClose(s_adv.coCands[i], usedC))) {
            continue;
        }
        memcpy(outPos, s_adv.coCands[i], 12);
        return true;
    }
    return false;
}

static void CoPhase0Start(int gen, unsigned long long tick)
{
    s_adv.coCandCount = SmokeProbe_FindClearBuildSites(1, false, 44.0f, s_adv.coCands, nullptr, 4);
    if (s_adv.coCandCount < 3) {
        CoFail(gen, tick, "no_clear_sites");
        return;
    }
    if (!SmokeProbe_FindSmallestResidentialTypeInMenu(s_adv.coResType, sizeof(s_adv.coResType)) &&
        !SmokeProbe_FindResidentialTypeInMenu(s_adv.coResType, sizeof(s_adv.coResType))) {
        CoFail(gen, tick, "no_res_type");
        return;
    }
    s_adv.coPtr = SmokeProbe_FindOwnedConstructionOfficePtr(1, s_adv.coOfficePos, &s_adv.coOfficeCat);
    if (!s_adv.coPtr) {
        static const char* const kCoNames[] = {
            "muddy_construction", "construction_office", "construction_office4"
        };
        if (!SmokeProbe_FindBuildingTypeInMenu(kCoNames, 3, 0x0Cu, s_adv.coType, sizeof(s_adv.coType))) {
            CoFail(gen, tick, "no_co_type");
            return;
        }
        s_adv.coPlacedOffice = true;
        memcpy(s_adv.coOfficePos, s_adv.coCands[0], 12);
        s_adv.coOfficeCat = 0x0C;
        SubmitPlaceBuilding(s_adv.coType, s_adv.coCands[0], true, 0, 0);
    }
    memcpy(s_adv.coSitePosA, s_adv.coCands[1], 12);
    memcpy(s_adv.coSitePosB, s_adv.coCands[2], 12);
    s_adv.coSiteCatA = BLD_CAT_RESIDENTIAL;
    s_adv.coSiteCatB = BLD_CAT_RESIDENTIAL;
    SubmitPlaceBuilding(s_adv.coResType, s_adv.coCands[1], false, 0, 0);
    SubmitPlaceBuilding(s_adv.coResType, s_adv.coCands[2], false, 0, 0);
    s_adv.coWaitTick = tick + 24ULL;
    s_adv.coPhase = 1;
    LogWorldAct(gen, tick, "CO_SOURCE_REORDER_AND_OFFICE_DEMOLISH_SCRUB", "HOST", "SUBMITTED", "co_and_sites");
}

static void CoPhase1Assign(int gen, unsigned long long tick)
{
    if (!s_adv.coPtr) {
        s_adv.coPtr = SmokeProbe_FindOwnedConstructionOfficePtr(1, s_adv.coOfficePos, &s_adv.coOfficeCat);
    }
    if (!s_adv.coPtr) {
        s_adv.coPtr = SmokeProbe_FindBuildingPtrAtPos(s_adv.coOfficePos, s_adv.coOfficeCat);
    }
    s_adv.coSiteA = SmokeProbe_FindBuildingPtrAtPos(s_adv.coSitePosA, s_adv.coSiteCatA);
    s_adv.coSiteB = SmokeProbe_FindBuildingPtrAtPos(s_adv.coSitePosB, s_adv.coSiteCatB);
    if ((!s_adv.coPtr || !s_adv.coSiteA || !s_adv.coSiteB) && s_adv.coRetryCount == 0) {
        s_adv.coRetryCount = 1;
        bool retried = false;
        float cand[3] = {};
        if (!s_adv.coPtr && s_adv.coPlacedOffice && s_adv.coType[0] &&
            PickUnusedCoCandidate(s_adv.coOfficePos, s_adv.coSitePosA, s_adv.coSitePosB, cand)) {
            memcpy(s_adv.coOfficePos, cand, 12);
            SubmitPlaceBuilding(s_adv.coType, cand, true, 0, 0);
            retried = true;
        }
        if (!s_adv.coSiteA && s_adv.coResType[0] &&
            PickUnusedCoCandidate(s_adv.coOfficePos, s_adv.coSitePosA, s_adv.coSitePosB, cand)) {
            memcpy(s_adv.coSitePosA, cand, 12);
            SubmitPlaceBuilding(s_adv.coResType, cand, false, 0, 0);
            retried = true;
        }
        if (!s_adv.coSiteB && s_adv.coResType[0] &&
            PickUnusedCoCandidate(s_adv.coOfficePos, s_adv.coSitePosA, s_adv.coSitePosB, cand)) {
            memcpy(s_adv.coSitePosB, cand, 12);
            SubmitPlaceBuilding(s_adv.coResType, cand, false, 0, 0);
            retried = true;
        }
        if (retried) {
            s_adv.coWaitTick = tick + 24ULL;
            return;
        }
    }
    if (!s_adv.coPtr || !s_adv.coSiteA || !s_adv.coSiteB) {
        CoFail(gen, tick, "missing_co_or_sites");
        return;
    }
    s_adv.coSlotSub = SourceSlots_SubmitSmokeAssignFirstSlot(1, &s_adv.coSlotBld, &s_adv.coSlotOrig, &s_adv.coSlotNew);
    if (!GameCalls_SubmitSmokeAssignCo(s_adv.coPtr, s_adv.coSiteA, false) ||
        !GameCalls_SubmitSmokeAssignCo(s_adv.coPtr, s_adv.coSiteB, false)) {
        CoFail(gen, tick, "assign_co_submit_fail");
        return;
    }
    s_adv.coWaitTick = tick + 16ULL;
    s_adv.coPhase = 2;
}

static void CoPhase2Reorder(int gen, unsigned long long tick)
{
    unsigned long long sites[16] = {};
    size_t count = 0;
    if (!GameCalls_ReadOfficeSites(s_adv.coPtr, sites, 16, &count) || count < 2u) {
        CoFail(gen, tick, "co_queue_lt2");
        return;
    }
    s_adv.coBeforeFirst = sites[0];
    if (!GameCalls_SubmitSmokeOfficeReorder(s_adv.coPtr)) {
        CoFail(gen, tick, "office_reorder_fail");
        return;
    }
    if (s_adv.coSlotSub) {
        (void)SourceSlots_SubmitSmokeRestoreFirstSlot(s_adv.coSlotBld, s_adv.coSlotOrig);
    }
    s_adv.coWaitTick = tick + 16ULL;
    s_adv.coPhase = 3;
}

static void CoPhase3Demolish(int gen, unsigned long long tick)
{
    unsigned long long sites[16] = {};
    size_t count = 0;
    if (!GameCalls_ReadOfficeSites(s_adv.coPtr, sites, 16, &count) || count < 2u ||
        sites[0] == s_adv.coBeforeFirst) {
        CoFail(gen, tick, "reorder_not_applied");
        return;
    }
    s_adv.coScrubBefore = DemolishHook_GetScrubbedSiteLinksCount();
    SubmitDemolishBuilding(s_adv.coSitePosA, s_adv.coSiteCatA, false);
    s_adv.coWaitTick = tick + 22ULL;
    s_adv.coPhase = 4;
}

static void CoPhase4Verify(int gen, unsigned long long tick)
{
    unsigned long long sites[16] = {};
    size_t count = 0;
    const bool hasAfter = GameCalls_ReadOfficeSites(s_adv.coPtr, sites, 16, &count);
    bool siteAStillInCo = false;
    if (hasAfter) {
        for (size_t i = 0; i < count && i < 16u; ++i) {
            if (sites[i] == s_adv.coSiteA) siteAStillInCo = true;
        }
    }
    const unsigned long long scrubAfter = DemolishHook_GetScrubbedSiteLinksCount();
    bool foreignBlocked = true;
    if (TwoStates_IsActive()) {
        alignas(16) BYTE fakeEastOffice[OBJ_POS_OFFSET + 16u] = {};
        const int bldId = TwoStates_BuildingPosKey(1500.0f, 1500.0f);
        memcpy(fakeEastOffice, &bldId, sizeof(bldId));
        const float ep[3] = { 1500.0f, 15.0f, 1500.0f };
        memcpy(fakeEastOffice + OBJ_POS_OFFSET, ep, sizeof(ep));
        foreignBlocked = !GameCalls_CheckOfficeCallAllowedForTest(
            RVA_ASSIGN_CONSTRUCTION_OFFICE,
            fakeEastOffice, reinterpret_cast<const BYTE*>(s_adv.coSiteB), 0);
    }
    SubmitDemolishBuilding(s_adv.coSitePosB, s_adv.coSiteCatB, false);
    if (s_adv.coPlacedOffice) {
        SubmitDemolishBuilding(s_adv.coOfficePos, s_adv.coOfficeCat, true);
    }
    s_adv.coPhase = 5;
    const bool ok = s_adv.coSlotSub && !siteAStillInCo && (scrubAfter >= s_adv.coScrubBefore) && foreignBlocked;
    char det[128] = {};
    _snprintf_s(det, sizeof(det), _TRUNCATE, "slotSub=%u,scrub=%llu->%llu,still=%u,foreignBlk=%u",
                s_adv.coSlotSub ? 1u : 0u, s_adv.coScrubBefore, scrubAfter,
                siteAStillInCo ? 1u : 0u, foreignBlocked ? 1u : 0u);
    LogWorldAct(gen, tick, "CO_SOURCE_REORDER_AND_OFFICE_DEMOLISH_SCRUB", "HOST", ok ? "VERIFIED" : "FAILED", det);
}

void SmokeWorld_TickCoSourceReorderScrub(int gen, bool isHost,
                                        unsigned long long startTick, unsigned long long tick)
{
    if (!isHost || !s_worldExeBase || startTick == 0ULL || s_adv.coPhase >= 5) return;
    if (s_adv.coPhase == 0) {
        if (tick >= startTick) CoPhase0Start(gen, tick);
    } else if (s_adv.coPhase == 1 && tick >= s_adv.coWaitTick) {
        CoPhase1Assign(gen, tick);
    } else if (s_adv.coPhase == 2 && tick >= s_adv.coWaitTick) {
        CoPhase2Reorder(gen, tick);
    } else if (s_adv.coPhase == 3 && tick >= s_adv.coWaitTick) {
        CoPhase3Demolish(gen, tick);
    } else if (s_adv.coPhase == 4 && tick >= s_adv.coWaitTick) {
        CoPhase4Verify(gen, tick);
    }
}

static void FinishLineAcceptScenario(unsigned long long tick)
{
    if (s_adv.lineBoughtVehB) {
        s_adv.lineCleanupTick = tick + 6ULL;
        s_adv.linePhase = 5;
    } else {
        s_adv.linePhase = 6;
    }
}

void SmokeWorld_TickLineAcceptAndVehCopy(int gen, bool isHost, bool hasHostDepot,
                                         const float hostDepotPos[3],
                                         unsigned long long startTick, unsigned long long tick)
{
    if (!isHost || !s_worldExeBase || startTick == 0ULL || s_adv.linePhase >= 6) return;

    if (s_adv.linePhase == 5) {
        if (tick >= s_adv.lineCleanupTick) {
            s_adv.linePhase = 6;
            s_adv.lineBoughtVehB = false;
            (void)GameCalls_SubmitSmokeVehicleAction(1, -1, SMOKE_VEH_SELL, nullptr);
        }
        return;
    }

    if (s_adv.linePhase == 0 && tick >= startTick) {
        s_adv.vehA = SmokeProbe_FindNewestOwnedRoadVehiclePtr(1, 0ULL);
        s_adv.vehB = 0ULL;
        if (hasHostDepot) {
            double price = 0.0;
            s_adv.lineBoughtVehB =
                Purchase_SubmitSmokeVehicleForOwner(1, nullptr, nullptr, 0, &price, nullptr, 0, hostDepotPos);
        } else {
            s_adv.vehB = SmokeProbe_FindNewestOwnedRoadVehiclePtr(1, s_adv.vehA);
        }
        (void)GameCalls_ReadLineManagerCounts(&s_adv.lineK0Before, &s_adv.lineK1Before);
        if (!GameCalls_SubmitSmokeLineOp(false, &s_adv.lineBeforeCount)) {
            FinishLineAcceptScenario(tick);
            LogWorldAct(gen, tick, "LINE_ACCEPT_AND_VEH_COPY_REPLACE", "HOST", "FAILED", "line_create_fail");
            return;
        }
        s_adv.lineWaitTick = tick + 8ULL;
        s_adv.lineDeadlineTick = tick + 16ULL;
        s_adv.linePhase = 1;
        LogWorldAct(gen, tick, "LINE_ACCEPT_AND_VEH_COPY_REPLACE", "HOST", "SUBMITTED", "line_and_veh_prep");
        return;
    }

    if (s_adv.linePhase == 1 && tick >= s_adv.lineWaitTick) {
        if (!s_adv.vehA) s_adv.vehA = SmokeProbe_FindNewestOwnedRoadVehiclePtr(1, 0ULL);
        if (!s_adv.vehB) s_adv.vehB = SmokeProbe_FindNewestOwnedRoadVehiclePtr(1, s_adv.vehA);
        int totalLines = 0;
        if (!GameCalls_ReadNewestLinePtrEx(s_adv.lineK0Before, s_adv.lineK1Before, &s_adv.linePtr, &totalLines) ||
            !s_adv.vehA || !s_adv.vehB) {
            if (tick < s_adv.lineDeadlineTick) {
                s_adv.lineWaitTick = tick + 1ULL;
                return;
            }
            if (s_adv.linePtr) (void)GameCalls_SubmitSmokeDeleteLinePtr(s_adv.linePtr);
            FinishLineAcceptScenario(tick);
            LogWorldAct(gen, tick, "LINE_ACCEPT_AND_VEH_COPY_REPLACE", "HOST", "FAILED", "missing_line_or_2veh");
            return;
        }
        if (!GameCalls_SubmitSmokeAssignVehicleToLine(s_adv.linePtr, s_adv.vehA)) {
            (void)GameCalls_SubmitSmokeDeleteLinePtr(s_adv.linePtr);
            FinishLineAcceptScenario(tick);
            LogWorldAct(gen, tick, "LINE_ACCEPT_AND_VEH_COPY_REPLACE", "HOST", "FAILED", "assign_fail");
            return;
        }
        s_adv.lineWaitTick = tick + 6ULL;
        s_adv.linePhase = 2;
        return;
    }

    if (s_adv.linePhase == 2 && tick >= s_adv.lineWaitTick) {
        if (!RouteTools_SubmitSmokeVehicleCopy(s_adv.vehA, s_adv.vehB)) {
            (void)GameCalls_SubmitSmokeDeleteLinePtr(s_adv.linePtr);
            FinishLineAcceptScenario(tick);
            LogWorldAct(gen, tick, "LINE_ACCEPT_AND_VEH_COPY_REPLACE", "HOST", "FAILED", "copy_fail");
            return;
        }
        s_adv.lineWaitTick = tick + 6ULL;
        s_adv.linePhase = 3;
        return;
    }

    if (s_adv.linePhase == 3 && tick >= s_adv.lineWaitTick) {
        unsigned long long lineA = 0ULL, lineB = 0ULL;
        (void)SafeReadPod(reinterpret_cast<const unsigned long long*>(s_adv.vehA + 0x650u), &lineA);
        (void)SafeReadPod(reinterpret_cast<const unsigned long long*>(s_adv.vehB + 0x650u), &lineB);
        s_adv.lineVehCopied = (lineA == s_adv.linePtr && lineB == s_adv.linePtr);
        if (!LineAccept_SubmitSmokeTogglePublic(s_adv.linePtr, 1, &s_adv.lineOldPub, &s_adv.lineNewPub,
                                                &s_adv.lineOldMeasure, &s_adv.lineNewMeasure)) {
            if (GameCalls_IsLinePtrInManager(s_adv.linePtr)) {
                (void)GameCalls_SubmitSmokeDeleteLinePtr(s_adv.linePtr);
            }
            FinishLineAcceptScenario(tick);
            LogWorldAct(gen, tick, "LINE_ACCEPT_AND_VEH_COPY_REPLACE", "HOST", "FAILED", "accept_submit_fail");
            return;
        }
        s_adv.lineWaitTick = tick + 6ULL;
        s_adv.linePhase = 4;
        return;
    }

    if (s_adv.linePhase == 4 && tick >= s_adv.lineWaitTick) {
        const bool lineLive = GameCalls_IsLinePtrInManager(s_adv.linePtr);
        unsigned char curPub = s_adv.lineOldPub;
        int curMeasure = s_adv.lineOldMeasure;
        if (lineLive) {
            (void)SafeReadPod(reinterpret_cast<const unsigned char*>(s_adv.linePtr + 1u), &curPub);
            (void)SafeReadPod(reinterpret_cast<const int*>(s_adv.linePtr + 0x25Cu), &curMeasure);
        }
        const bool pubOk = lineLive && (curPub == s_adv.lineNewPub) && (curMeasure == s_adv.lineNewMeasure);
        const bool replSub = RouteTools_SubmitSmokeVehicleReplace(s_adv.vehA, s_adv.vehB, false);
        const bool foreignBlocked = TwoStates_IsActive()
            ? (lineLive && !LineAccept_CheckOwnershipForTest(s_adv.linePtr, 2))
            : lineLive;
        if (lineLive) {
            (void)GameCalls_SubmitSmokeDeleteLinePtr(s_adv.linePtr);
        }
        FinishLineAcceptScenario(tick);
        const bool ok = s_adv.lineVehCopied && pubOk && replSub && foreignBlocked;
        char det[160] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE,
                    "lineCopy=%u,live=%u,pub=%u->%u,m=%d->%d,replSub=%u,foreignBlk=%u",
                    s_adv.lineVehCopied ? 1u : 0u, lineLive ? 1u : 0u,
                    static_cast<unsigned>(s_adv.lineOldPub), static_cast<unsigned>(curPub),
                    s_adv.lineOldMeasure, curMeasure, replSub ? 1u : 0u, foreignBlocked ? 1u : 0u);
        LogWorldAct(gen, tick, "LINE_ACCEPT_AND_VEH_COPY_REPLACE", "HOST", ok ? "VERIFIED" : "FAILED", det);
    }
}

void SmokeWorld_TickRailSignalPlaceRemove(int gen, bool isHost,
                                          unsigned long long startTick, unsigned long long tick)
{
    if (!isHost || !s_worldExeBase || startTick == 0ULL || s_adv.railSigPhase >= 4) return;

    if (s_adv.railSigPhase == 0 && tick >= startTick) {
        float cands[4][3] = {};
        if (SmokeProbe_FindClearBuildSites(1, false, 44.0f, cands, nullptr, 4) <= 0) {
            s_adv.railSigPhase = 4;
            LogWorldAct(gen, tick, "RAIL_SIGNAL_PLACE_AND_REMOVE", "HOST", "FAILED", "no_clear_site");
            return;
        }
        const float* base = cands[0];
        const float p0[3] = { base[0] - 18.0f, base[1], base[2] + 12.0f };
        const float p1[3] = { base[0] + 18.0f, base[1], base[2] + 12.0f };
        s_adv.railMidPos[0] = base[0];
        s_adv.railMidPos[1] = base[1];
        s_adv.railMidPos[2] = base[2] + 12.0f;
        SubmitStraightSegment(ROAD_SYNC_CATEGORY_RAIL, p0, p1, 0, 0, nullptr, nullptr, 8);
        s_adv.railSigWaitTick = tick + 22ULL;
        s_adv.railSigPhase = 1;
        LogWorldAct(gen, tick, "RAIL_SIGNAL_PLACE_AND_REMOVE", "HOST", "SUBMITTED", "build_rail_for_signal");
        return;
    }

    if (s_adv.railSigPhase == 1 && tick >= s_adv.railSigWaitTick) {
        RoadSyncRoadLink link = {};
        if (!RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_RAIL, s_adv.railMidPos, 45.0f, &link, nullptr, nullptr)) {
            s_adv.railSigPhase = 4;
            LogWorldAct(gen, tick, "RAIL_SIGNAL_PLACE_AND_REMOVE", "HOST", "FAILED", "rail_seg_missing");
            return;
        }
        const float sideOff[3] = { 0.0f, 0.0f, 3.0f };
        if (!HoverTools_SubmitSmokeRailSignal(true, false, s_adv.railMidPos, sideOff, s_adv.sigPos)) {
            (void)SubmitHoverDemolishAtPos(ROAD_SYNC_CATEGORY_RAIL, link.edgeB);
            s_adv.railSigPhase = 4;
            LogWorldAct(gen, tick, "RAIL_SIGNAL_PLACE_AND_REMOVE", "HOST", "FAILED", "submit_rail_sig_place_fail");
            return;
        }
        s_adv.railSigWaitTick = tick + 16ULL;
        s_adv.railSigPhase = 2;
        return;
    }

    if (s_adv.railSigPhase == 2 && tick >= s_adv.railSigWaitTick) {
        s_adv.railSigPlaced = HoverTools_HasRailSignalNearPos(s_adv.sigPos, 12.0f);
        const float zeroOff[3] = { 0.0f, 0.0f, 0.0f };
        if (!s_adv.railSigPlaced ||
            !HoverTools_SubmitSmokeRailSignal(false, false, s_adv.sigPos, zeroOff, nullptr)) {
            RoadSyncRoadLink link = {};
            if (RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_RAIL, s_adv.railMidPos, 45.0f, &link, nullptr, nullptr)) {
                (void)SubmitHoverDemolishAtPos(ROAD_SYNC_CATEGORY_RAIL, link.edgeB);
            }
            s_adv.railSigPhase = 4;
            LogWorldAct(gen, tick, "RAIL_SIGNAL_PLACE_AND_REMOVE", "HOST", "FAILED",
                        s_adv.railSigPlaced ? "remove_submit_fail" : "signal_not_placed");
            return;
        }
        s_adv.railSigWaitTick = tick + 16ULL;
        s_adv.railSigPhase = 3;
        return;
    }

    if (s_adv.railSigPhase == 3 && tick >= s_adv.railSigWaitTick) {
        const bool stillHas = HoverTools_HasRailSignalNearPos(s_adv.sigPos, 12.0f);
        RoadSyncRoadLink link = {};
        if (RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_RAIL, s_adv.railMidPos, 45.0f, &link, nullptr, nullptr)) {
            (void)SubmitHoverDemolishAtPos(ROAD_SYNC_CATEGORY_RAIL, link.edgeB);
        }
        s_adv.railSigPhase = 4;
        const bool ok = s_adv.railSigPlaced && !stillHas;
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "placed=%u,removed=%u",
                    s_adv.railSigPlaced ? 1u : 0u, stillHas ? 0u : 1u);
        LogWorldAct(gen, tick, "RAIL_SIGNAL_PLACE_AND_REMOVE", "HOST", ok ? "VERIFIED" : "FAILED", det);
    }
}

void SmokeWorld_TickOpenWindowDemolishSafety(int gen, bool isHost,
                                             unsigned long long startTick, unsigned long long tick)
{
    if (!s_worldExeBase || startTick == 0ULL) return;
    if (isHost) {
        if (s_adv.openWinHostPhase == 0 && tick >= startTick) {
            static const char* const kResNames[] = { "panelak3", "brick_house1", "DLC2_arabbuilding10" };
            (void)SmokeProbe_ReadLastUnfinishedBuilding(&s_adv.openWinBeforeBldPtr, nullptr, nullptr);
            s_adv.openWinCandCount = SmokeProbe_FindClearBuildSites(1, false, 36.0f, s_adv.openWinCands, nullptr, 4);
            if (s_adv.openWinCandCount <= 0 ||
                !SmokeProbe_FindBuildingTypeInMenu(kResNames, 3, BLD_CAT_RESIDENTIAL, s_adv.openWinSmallType,
                                                   sizeof(s_adv.openWinSmallType))) {
                s_adv.openWinHostPhase = 3;
                return;
            }
            s_adv.openWinCandIdx = 0;
            s_adv.openWinStartTick = tick;
            s_adv.openWinHostPhase = 1;
            SubmitPlaceBuilding(s_adv.openWinSmallType, s_adv.openWinCands[0], false, 0, 0);
        } else if (s_adv.openWinHostPhase == 1 && tick >= s_adv.openWinStartTick + 8ULL) {
            unsigned long long bldPtr = 0ULL;
            float pos[3] = {};
            int cat = 0;
            if (SmokeProbe_ReadLastUnfinishedBuilding(&bldPtr, pos, &cat) &&
                bldPtr != s_adv.openWinBeforeBldPtr) {
                s_adv.openWinPlacedOk = true;
                memcpy(s_adv.openWinPos, pos, 12);
                s_adv.openWinCat = cat;
                SmokeWorld_SubmitSetting(pos, cat, SETTINGS_FIELD_STOP, 1ULL);
                s_adv.openWinHostPhase = 2;
            } else if (s_adv.openWinCandIdx + 1 < s_adv.openWinCandCount) {
                ++s_adv.openWinCandIdx;
                s_adv.openWinStartTick = tick;
                SubmitPlaceBuilding(s_adv.openWinSmallType, s_adv.openWinCands[s_adv.openWinCandIdx], false, 0, 0);
            } else {
                s_adv.openWinHostPhase = 3;
            }
        } else if (s_adv.openWinHostPhase == 2 && tick >= startTick + 30ULL) {
            s_adv.openWinHostPhase = 3;
            if (s_adv.openWinPlacedOk) {
                SubmitDemolishBuilding(s_adv.openWinPos, s_adv.openWinCat, false);
            }
        }
        return;
    }

    if (s_adv.openWinCliPhase == 0 && tick >= startTick + 22ULL) {
        unsigned long long bldPtr = 0ULL;
        float pos[3] = {};
        int cat = 0;
        unsigned long long vehPtr = SmokeProbe_FindOwnedVehiclePtr(1);
        if (!vehPtr) vehPtr = SmokeProbe_FindOwnedVehiclePtr(0);
        if (!SmokeProbe_ReadLastUnfinishedBuilding(&bldPtr, pos, &cat)) {
            s_adv.openWinCliPhase = 2;
            LogWorldAct(gen, tick, "OPEN_WINDOW_REMOTE_DEMOLISH_SAFETY", "CLIENT", "FAILED", "no_target_bld");
            return;
        }
        s_adv.openWinArmTick = tick;
        Commands_ArmRemoteWindowSafetyProbe(static_cast<uintptr_t>(bldPtr), static_cast<uintptr_t>(vehPtr));
        s_adv.openWinCliPhase = 1;
        LogWorldAct(gen, tick, "OPEN_WINDOW_REMOTE_DEMOLISH_SAFETY", "CLIENT", "SUBMITTED", "armed_remote_wnd_probe");
        return;
    }

    if (s_adv.openWinCliPhase == 1) {
        int triggered = 0, bldClosed = 0, vehCleared = 0, lineErased = 0, restored = 0;
        const bool ready = Commands_ReadRemoteWindowSafetyResult(&triggered, &bldClosed, &vehCleared, &lineErased, &restored);
        if (!ready && tick < s_adv.openWinArmTick + 32ULL) return;
        s_adv.openWinCliPhase = 2;
        const bool ok = ready && triggered && bldClosed && vehCleared && lineErased && restored;
        char det[96] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "trig=%d,bld=%d,veh=%d,line=%d,rest=%d",
                    triggered, bldClosed, vehCleared, lineErased, restored);
        LogWorldAct(gen, tick, "OPEN_WINDOW_REMOTE_DEMOLISH_SAFETY", "CLIENT", ok ? "VERIFIED" : "FAILED", det);
    }
}

void SmokeWorld_TickFactoryDirAndGroupPlan(int gen, bool isHost,
                                           unsigned long long startTick, unsigned long long tick)
{
    if (!isHost || !s_worldExeBase || startTick == 0ULL || s_adv.facPhase >= 3) return;

    if (s_adv.facPhase == 0 && tick >= startTick) {
        float cands[4][3] = {};
        if (SmokeProbe_FindClearBuildSites(1, false, 44.0f, cands, nullptr, 4) < 2) {
            s_adv.facPhase = 3;
            LogWorldAct(gen, tick, "FACTORY_DIR_AND_GROUP_PLAN_START", "HOST", "FAILED", "no_clear_sites");
            return;
        }
        const float rp0[3] = { cands[0][0] - 12.0f, cands[0][1], cands[0][2] };
        const float rp1[3] = { cands[0][0] + 12.0f, cands[0][1], cands[0][2] };
        memcpy(s_adv.facRoadMid, cands[0], 12);
        SubmitStraightSegment(ROAD_SYNC_CATEGORY_ROAD, rp0, rp1, 0, 0, nullptr, nullptr, 6, false, -1);

        if (RoadSync_FindSmokeSampleSegment(ROAD_SYNC_CATEGORY_FACTORYCONN, 1, false,
                                            &s_adv.facFcLink, s_adv.facFcMid, nullptr, nullptr, nullptr)) {
            s_adv.facFcFound = true;
        } else {
            const float fp0[3] = { cands[1][0] - 8.0f, cands[1][1], cands[1][2] };
            const float fp1[3] = { cands[1][0] + 8.0f, cands[1][1], cands[1][2] };
            memcpy(s_adv.facFcMid, cands[1], 12);
            s_adv.facFcBuilt = true;
            SubmitStraightSegment(ROAD_SYNC_CATEGORY_FACTORYCONN, fp0, fp1, 0, 0, nullptr, nullptr, 4, true, -1);
        }
        s_adv.facWaitTick = tick + 22ULL;
        s_adv.facPhase = 1;
        LogWorldAct(gen, tick, "FACTORY_DIR_AND_GROUP_PLAN_START", "HOST", "SUBMITTED", "plan_and_fc_prep");
        return;
    }

    if (s_adv.facPhase == 1 && tick >= s_adv.facWaitTick) {
        if (!s_adv.facFcFound) {
            s_adv.facFcFound = RoadSync_FindSmokeSegmentNearPos(
                ROAD_SYNC_CATEGORY_FACTORYCONN, s_adv.facFcMid, 45.0f, &s_adv.facFcLink, nullptr, nullptr);
        }
        bool dirSub = false;
        if (s_adv.facFcFound &&
            RoadSync_ReadSmokeSegmentDirection(ROAD_SYNC_CATEGORY_FACTORYCONN, s_adv.facFcLink, &s_adv.facOrigDir)) {
            const int targetDir = (s_adv.facOrigDir == 1) ? 2 : 1;
            dirSub = RoadSync_SubmitSmokeFactoryDirection(s_adv.facFcLink, targetDir);
        }
        const float boxMin[3] = { s_adv.facRoadMid[0] - 20.0f, s_adv.facRoadMid[1], s_adv.facRoadMid[2] - 20.0f };
        const float boxMax[3] = { s_adv.facRoadMid[0] + 20.0f, s_adv.facRoadMid[1], s_adv.facRoadMid[2] + 20.0f };
        const bool grpSub = RoadSync_SubmitSmokeGroupTool(boxMin, boxMax, 0, MakeSmokeBuildMode(true, 1));
        const bool planSub = SubmitSmokeRoadPlanStartUnpaid();
        s_adv.facWaitTick = tick + 18ULL;
        s_adv.facPhase = 2;
        if (!grpSub || !planSub || (s_adv.facFcFound && !dirSub)) {
            s_adv.facPhase = 3;
            LogWorldAct(gen, tick, "FACTORY_DIR_AND_GROUP_PLAN_START", "HOST", "FAILED", "submit_group_or_dir_fail");
        }
        return;
    }

    if (s_adv.facPhase == 2 && tick >= s_adv.facWaitTick) {
        bool dirOk = !s_adv.facFcFound;
        if (s_adv.facFcFound) {
            int nowDir = -1;
            const int expDir = (s_adv.facOrigDir == 1) ? 2 : 1;
            dirOk = RoadSync_ReadSmokeSegmentDirection(ROAD_SYNC_CATEGORY_FACTORYCONN, s_adv.facFcLink, &nowDir) &&
                    (nowDir == expDir);
            (void)RoadSync_SubmitSmokeFactoryDirection(s_adv.facFcLink, s_adv.facOrigDir);
            if (s_adv.facFcBuilt) {
                (void)SubmitHoverDemolishAtPos(ROAD_SYNC_CATEGORY_FACTORYCONN, s_adv.facFcLink.edgeB);
            }
        }
        bool foreignDirBlocked = true;
        if (TwoStates_IsActive()) {
            RoadSyncDirectionMsg fDir = {};
            fDir.category = ROAD_SYNC_CATEGORY_FACTORYCONN;
            fDir.piece.segStart[0] = 1500.0f;
            fDir.piece.segStart[2] = 1500.0f;
            fDir.piece.segEnd[0] = 1516.0f;
            fDir.piece.segEnd[2] = 1500.0f;
            fDir.piece.segPointCount = 4;
            fDir.direction = 1;
            foreignDirBlocked = !RoadSync_IsCommandDirectionAllowedForOwner(fDir, 1);
        }
        RoadSyncRoadLink rLink = {};
        if (RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, s_adv.facRoadMid, 40.0f, &rLink, nullptr, nullptr)) {
            (void)SubmitHoverDemolishAtPos(ROAD_SYNC_CATEGORY_ROAD, rLink.edgeB);
        }
        s_adv.facPhase = 3;
        const bool ok = dirOk && foreignDirBlocked;
        char det[96] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "fcFound=%u,dirOk=%u,foreignBlk=%u",
                    s_adv.facFcFound ? 1u : 0u, dirOk ? 1u : 0u, foreignDirBlocked ? 1u : 0u);
        LogWorldAct(gen, tick, "FACTORY_DIR_AND_GROUP_PLAN_START", "HOST", ok ? "VERIFIED" : "FAILED", det);
    }
}

bool SmokeWorld_SubmitChaosHoverRailSignal(int stateOwner, unsigned long long* rng)
{
    if (!rng || !Commands_Capturing()) return false;
    RoadSyncRoadLink sample = {};
    float mid[3] = {};
    float perp[3] = {};
    if (!RoadSync_FindSmokeSampleSegment(ROAD_SYNC_CATEGORY_RAIL, stateOwner, false,
                                         &sample, mid, perp, nullptr, nullptr) &&
        !RoadSync_FindSmokeSampleSegment(ROAD_SYNC_CATEGORY_RAIL, 0, false,
                                         &sample, mid, perp, nullptr, nullptr)) {
        return false;
    }
    const bool chain = (SmokePoison_NextU64(rng) & 1ULL) != 0ULL;
    if ((SmokePoison_NextU64(rng) % 3ULL) == 0ULL && HoverTools_HasRailSignalNearPos(mid, 12.0f)) {
        const float zero[3] = { 0.0f, 0.0f, 0.0f };
        return HoverTools_SubmitSmokeRailSignal(false, false, mid, zero, nullptr);
    }
    return HoverTools_SubmitSmokeRailSignal(true, chain, mid, perp, nullptr);
}

bool SmokeWorld_SubmitChaosSourceOrOfficeOp(int stateOwner, unsigned long long* rng)
{
    if (!rng || !Commands_Capturing()) return false;
    if ((SmokePoison_NextU64(rng) & 1ULL) == 0ULL) {
        unsigned long long bld = 0ULL, origSrc = 0ULL, newSrc = 0ULL;
        return SourceSlots_SubmitSmokeAssignFirstSlot(stateOwner, &bld, &origSrc, &newSrc);
    }
    const unsigned long long coPtr = SmokeProbe_FindOwnedConstructionOfficePtr(stateOwner, nullptr, nullptr);
    return coPtr ? GameCalls_SubmitSmokeOfficeReorder(coPtr) : false;
}

static constexpr float kSmokeTreeProbeRadius = 12.5f;

static bool SubmitTreeCrossPlantBurst(const float center[3])
{
    if (!BrushTools_SubmitSmokeTreePlant(center, 1.0f)) return false;
    static const float kCross[4][2] = {
        { 5.5f, 0.0f }, { -5.5f, 0.0f }, { 0.0f, 5.5f }, { 0.0f, -5.5f }
    };
    int submitted = 1;
    for (int i = 0; i < 4; ++i) {
        float pt[3] = { center[0] + kCross[i][0], center[1], center[2] + kCross[i][1] };
        float h = 0.0f;
        if (TwoStates_SampleTerrainHeight(pt[0], pt[2], &h) && isfinite(h)) pt[1] = h;
        if (BrushTools_SubmitSmokeTreePlant(pt, 4.0f)) ++submitted;
    }
    return submitted >= 3;
}

static bool BeginTreePlantStage(int gen, const char* role, const char* stepName,
                                unsigned long long tick, SmokeTreeSeqState* seq)
{
    seq->beforeCount = SimPatches_CountForestTreesInRadius(
        seq->pos[0], seq->pos[2], kSmokeTreeProbeRadius, &seq->totalBefore, &seq->sapBefore);
    seq->submitMs = GetTickCount64();
    if (!SubmitTreeCrossPlantBurst(seq->pos)) {
        seq->stage = 5;
        LogWorldAct(gen, tick, stepName, role, "FAILED", "plant_submit_failed");
        return false;
    }
    seq->stageTick = tick;
    seq->stage = 2;
    return true;
}

static void FinishTreePlantClearSeq(int gen, const char* role, const char* stepName,
                                    bool isClientRole, unsigned long long tick,
                                    SmokeTreeSeqState* seq, int curTrees, int curTotal, int curSap)
{
    seq->afterClear = curTrees;
    seq->totalAfterClear = curTotal;
    seq->sapAfterClear = curSap;
    seq->stage = 5;

    const int planted = seq->afterPlant - seq->beforeCount;
    const int cleared = seq->afterPlant - seq->afterClear;
    const bool ok = (planted >= 1) && (cleared >= 1) &&
                    (seq->afterPlant > seq->beforeCount) &&
                    (seq->afterClear < seq->afterPlant) &&
                    (seq->afterClear == 0) &&
                    (seq->totalAfterPlant > 0) &&
                    (seq->totalAfterClear >= 0) &&
                    (seq->totalAfterPlant != seq->totalBefore || seq->totalAfterClear != seq->totalAfterPlant);
    if (ok && isClientRole) {
        SmokeProbe_EmitClientLatency(stepName, role, seq->submitMs);
    }
    DiagLog_Printf("SMOKE",
                   "[SMOKE_TREE] role=%s x=%.1f z=%.1f before=%d afterPlant=%d afterClear=%d "
                   "planted=+%d cleared=-%d totalAlive=%d->%d->%d saplings=%d->%d->%d",
                   role, static_cast<double>(seq->pos[0]), static_cast<double>(seq->pos[2]),
                   seq->beforeCount, seq->afterPlant, seq->afterClear,
                   planted, cleared,
                   seq->totalBefore, seq->totalAfterPlant, seq->totalAfterClear,
                   seq->sapBefore, seq->sapAfterPlant, seq->sapAfterClear);
    char det[128] = {};
    _snprintf_s(det, sizeof(det), _TRUNCATE,
                "trees=%d->%d->%d,planted=+%d,cleared=-%d",
                seq->beforeCount, seq->afterPlant, seq->afterClear, planted, cleared);
    LogWorldAct(gen, tick, stepName, role, ok ? "VERIFIED" : "FAILED", det);
}

static void AdvanceTreePlantClearSeq(int gen, const char* role, const char* stepName,
                                     bool isClientRole, const float cachedSite[3], int owner,
                                     unsigned long long clearStartTick, unsigned long long tick,
                                     SmokeTreeSeqState* seq)
{
    if (seq->stage >= 5) return;

    if (seq->stage == 0) {
        if (cachedSite[0] != 0.0f || cachedSite[2] != 0.0f) {
            memcpy(seq->pos, cachedSite, sizeof(seq->pos));
        } else {
            float cands[4][3] = {};
            if (SmokeProbe_FindClearBuildSites(owner, false, 30.0f, cands, nullptr, 4) <= 0) {
                seq->stage = 5;
                LogWorldAct(gen, tick, stepName, role, "FAILED", "no_clear_tree_site");
                return;
            }
            memcpy(seq->pos, cands[0], sizeof(seq->pos));
        }
        LogWorldAct(gen, tick, stepName, role, "SUBMITTED", "single_and_brush_plant_then_clear");
        const int wild = SimPatches_CountForestTreesInRadius(seq->pos[0], seq->pos[2], kSmokeTreeProbeRadius);
        if (wild > 0) {
            if (!BrushTools_SubmitSmokeTreeDemolish(seq->pos, 15.0f)) {
                seq->stage = 5;
                LogWorldAct(gen, tick, stepName, role, "FAILED", "preclear_submit_failed");
                return;
            }
            seq->stageTick = tick;
            seq->stage = 1;
            return;
        }
        (void)BeginTreePlantStage(gen, role, stepName, tick, seq);
        return;
    }

    if (seq->stage == 1) {
        const int rem = SimPatches_CountForestTreesInRadius(seq->pos[0], seq->pos[2], kSmokeTreeProbeRadius);
        if (rem > 0 && tick < seq->stageTick + 14ULL) return;
        (void)BeginTreePlantStage(gen, role, stepName, tick, seq);
        return;
    }

    if (seq->stage == 2) {
        int tot = 0, sap = 0;
        const int cur = SimPatches_CountForestTreesInRadius(
            seq->pos[0], seq->pos[2], kSmokeTreeProbeRadius, &tot, &sap);
        if (cur <= seq->beforeCount) {
            if (tick >= seq->stageTick + 20ULL) {
                seq->stage = 5;
                LogWorldAct(gen, tick, stepName, role, "FAILED", "plant_zero_delta_timeout");
            }
            return;
        }
        seq->afterPlant = cur;
        seq->totalAfterPlant = tot;
        seq->sapAfterPlant = sap;
        seq->stage = 3;
        return;
    }

    if (seq->stage == 3) {
        if (tick < clearStartTick) return;
        seq->submitMs = GetTickCount64();
        if (!BrushTools_SubmitSmokeTreeDemolish(seq->pos, 15.0f)) {
            seq->stage = 5;
            LogWorldAct(gen, tick, stepName, role, "FAILED", "clear_submit_failed");
            return;
        }
        seq->stageTick = tick;
        seq->stage = 4;
        return;
    }

    if (tick < seq->stageTick + 2ULL) return;
    int tot = 0, sap = 0;
    const int cur = SimPatches_CountForestTreesInRadius(
        seq->pos[0], seq->pos[2], kSmokeTreeProbeRadius, &tot, &sap);
    if (cur > 0 && tick < seq->stageTick + 20ULL) return;
    FinishTreePlantClearSeq(gen, role, stepName, isClientRole, tick, seq, cur, tot, sap);
}

void SmokeWorld_TickTreePlantAndClear(SmokeWorldScenarios* s, bool isHost,
                                      unsigned long long plantStartTick,
                                      unsigned long long clearStartTick,
                                      unsigned long long tick)
{
    if (!s || plantStartTick == 0ULL || tick < plantStartTick) return;
    const bool twoStates = TwoStates_IsActive();
    SmokeWorld_CacheTerrainSitesOnce(s, twoStates);
    if (isHost) {
        AdvanceTreePlantClearSeq(s->generation, "HOST", "TREE_PLANT_CLEAR_HOST", false,
                                 s->treeHostPos, 1, clearStartTick, tick, &s->hostTreeSeq);
    } else {
        AdvanceTreePlantClearSeq(s->generation, "CLIENT", "TREE_PLANT_CLEAR_CLIENT", true,
                                 s->treeClientPos, twoStates ? 2 : 1, clearStartTick, tick, &s->clientTreeSeq);
    }
}

void SmokeWorld_EmitTreeParityCheck(SmokeWorldScenarios* s, bool isHost, const char* tag,
                                    unsigned long long tick)
{
    if (!s || !tag || !s->terrainSitesCached) return;
    const bool isCleared = (strcmp(tag, "CLEARED") == 0);
    bool* logged = isCleared ? &s->treeParityClearedLogged : &s->treeParityPlantedLogged;
    if (*logged) return;

    int totalAlive = 0;
    int saplings = 0;
    const int hostTrees = SimPatches_CountForestTreesInRadius(
        s->treeHostPos[0], s->treeHostPos[2], kSmokeTreeProbeRadius, &totalAlive, &saplings);
    const int cliTrees = SimPatches_CountForestTreesInRadius(
        s->treeClientPos[0], s->treeClientPos[2], kSmokeTreeProbeRadius);
    if (hostTrees < 0 || cliTrees < 0) return;

    *logged = true;
    DiagLog_Printf("SMOKE",
                   "[SMOKE_TREE_PARITY] tag=%s role=%s tick=%llu hostTrees=%d cliTrees=%d "
                   "totalAlive=%d saplings=%d",
                   tag, isHost ? "HOST" : "CLIENT", tick,
                   hostTrees, cliTrees, totalAlive, saplings);
}

static bool RunClientProgressIdentWipeRestoreProbe(unsigned char* world, const AchievementEligibilityProbe& p0,
                                                   bool* outSpBlocked, bool* outWipeRestored, bool* outHashInv)
{
    *outSpBlocked = false;
    *outWipeRestored = false;
    *outHashInv = false;
    if (!world) return false;

    StateSummary sum0 = {};
    const bool h0Ok = SmokeProbe_ReadSummary(&sum0);
    char origIdent[WORLD_PROGRESS_IDENT_BYTES] = {};
    if (!SafeMemcpyPod(origIdent, world + WORLD_PROGRESS_IDENT_OFFSET, sizeof(origIdent))) return false;

    const unsigned char nulByte = 0u;
    if (!SafeWritePod(world + WORLD_PROGRESS_IDENT_OFFSET, nulByte)) return false;

    AchievementEligibilityProbe pWiped = {};
    const bool wipedOk = Achievements_ReadEligibilityProbe(world, &pWiped) &&
                         !pWiped.progressIdentSet && !pWiped.canUnlockGeneral;

    StatsIniProgressIdentInfo identInfo = {};
    identInfo.present = true;
    identInfo.cheatsUsed = p0.cheatsUsed ? 1u : 0u;
    identInfo.settingsChanged = p0.settingsChanged ? 1u : 0u;
    strncpy_s(identInfo.decodedSteamId, "76561198000000001", _TRUNCATE);

    AchievementEligibilityProbe pSp = {};
    const bool spRejected = !Achievements_ApplyWorldLoadEligibility(world, &identInfo, true, true, false) &&
                            Achievements_ReadEligibilityProbe(world, &pSp) && !pSp.canUnlockGeneral;
    *outSpBlocked = wipedOk && spRejected;

    AchievementEligibilityProbe pCoop = {};
    const bool coopApplied = Achievements_ApplyWorldLoadEligibility(world, &identInfo, true, true, true) &&
                             Achievements_ReadEligibilityProbe(world, &pCoop) &&
                             pCoop.progressIdentSet && pCoop.canUnlockGeneral;
    if (!coopApplied) {
        (void)SafeMemcpyPod(world + WORLD_PROGRESS_IDENT_OFFSET, origIdent, sizeof(origIdent));
    }
    *outWipeRestored = coopApplied;

    StateSummary sum1 = {};
    const bool h1Ok = SmokeProbe_ReadSummary(&sum1);
    *outHashInv = h0Ok && h1Ok && (StateHash_All(sum0) == StateHash_All(sum1));
    return *outSpBlocked && *outWipeRestored && *outHashInv;
}

void SmokeWorld_TickAchievementsEligibilityProbe(SmokeWorldScenarios* s, bool isHost,
                                                 unsigned long long startTick,
                                                 unsigned long long tick)
{
    if (!s || !s_worldExeBase || startTick == 0ULL || s->achProbeDone || tick < startTick) return;
    s->achProbeDone = true;

    const char* const role = isHost ? "HOST" : "CLIENT";
    const bool hookOk = Achievements_IsInstalled();
    AchievementEligibilityProbe p0 = {};
    const bool readOk = Achievements_ReadEligibilityProbe(nullptr, &p0);
    bool spBlocked = true;
    bool wipeRestored = true;
    bool hashInv = true;
    if (!isHost && readOk) {
        unsigned char* const world = const_cast<unsigned char*>(s_worldExeBase) + WORLD_RVA;
        (void)RunClientProgressIdentWipeRestoreProbe(world, p0, &spBlocked, &wipeRestored, &hashInv);
    }

    const bool ok = hookOk && readOk && p0.hasAchCtrl && p0.progressIdentSet &&
                    !p0.freeLandscapeMode && p0.canUnlockGeneral &&
                    spBlocked && wipeRestored && hashInv;
    DiagLog_Printf("SMOKE",
                   "[SMOKE_ACH] role=%s hook=%d hasCtrl=%d identSet=%d canUnlock=%d "
                   "wipeRestored=%d spBlocked=%d hashInv=%d mask=0x%X",
                   role, hookOk ? 1 : 0, p0.hasAchCtrl ? 1 : 0, p0.progressIdentSet ? 1 : 0,
                   p0.canUnlockGeneral ? 1 : 0, wipeRestored ? 1 : 0, spBlocked ? 1 : 0,
                   hashInv ? 1 : 0, p0.unlockedMask);
    char det[128] = {};
    _snprintf_s(det, sizeof(det), _TRUNCATE,
                "hook=%d,hasCtrl=%d,canUnlock=%d,wipeRestored=%d,spBlocked=%d,hashInv=%d",
                hookOk ? 1 : 0, p0.hasAchCtrl ? 1 : 0, p0.canUnlockGeneral ? 1 : 0,
                wipeRestored ? 1 : 0, spBlocked ? 1 : 0, hashInv ? 1 : 0);
    LogWorldAct(s->generation, tick, "ACHIEVEMENTS_ELIGIBILITY_PROBE", role,
                ok ? "VERIFIED" : "FAILED", det);
}

static bool ReadSoftSyncBldIdentityAndState(uintptr_t bld, int* outCat, float* outX, float* outZ,
                                            float* outProg, bool* outDemolishing)
{
    if (!IsPointerLikeX64(bld)) return false;
    uintptr_t typePtr = 0;
    int32_t cat = -1;
    float pos[3] = {};
    float prog = 0.0f;
    uint8_t ea8 = 0u;
    unsigned char col761 = 0u;
    if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(bld + BLD_TYPE_OFFSET), &typePtr) ||
        !IsPointerLikeX64(typePtr) ||
        !SafeReadPod(reinterpret_cast<const int32_t*>(typePtr + BLD_TYPE_CAT_OFF), &cat) ||
        cat < 0 ||
        !SafeMemcpyPod(pos, reinterpret_cast<const void*>(bld + OBJ_POS_OFFSET), sizeof(pos)) ||
        !isfinite(pos[0]) || !isfinite(pos[2]) ||
        !SafeReadPod(reinterpret_cast<const float*>(bld + BLD_PROGRESS_OFFSET), &prog) ||
        !isfinite(prog)) {
        return false;
    }
    (void)SafeReadPod(reinterpret_cast<const uint8_t*>(bld + BLD_IS_DEMOLITION_SITE_OFFSET), &ea8);
    (void)SafeReadPod(reinterpret_cast<const unsigned char*>(bld + BLD_COLLAPSE_ACTIVE_OFFSET), &col761);
    if (outCat) *outCat = static_cast<int>(cat);
    if (outX) *outX = pos[0];
    if (outZ) *outZ = pos[2];
    if (outProg) *outProg = prog;
    if (outDemolishing) *outDemolishing = (ea8 != 0u) || (col761 != 0u);
    return true;
}

static bool ReadWorldPtrRangeForSoftBldId(unsigned beginRva, uintptr_t* outBeg, size_t* outCount)
{
    if (outBeg) *outBeg = 0;
    if (outCount) *outCount = 0;
    if (!s_worldExeBase) return false;
    uintptr_t range[2] = {};
    if (!SafeMemcpyPod(range, s_worldExeBase + beginRva, sizeof(range)) ||
        !IsPointerLikeX64(range[0]) || range[1] <= range[0] ||
        ((range[1] - range[0]) % sizeof(uintptr_t)) != 0u) {
        return false;
    }
    const size_t cnt = static_cast<size_t>((range[1] - range[0]) / sizeof(uintptr_t));
    if (cnt > 65536u) return false;
    if (outBeg) *outBeg = range[0];
    if (outCount) *outCount = cnt;
    return true;
}

static int CaptureCompletedBldIdentitySnapshot(SmokeWorldScenarios* s)
{
    uintptr_t beg = 0;
    size_t count = 0;
    if (!s || !ReadWorldPtrRangeForSoftBldId(VEC_BUILDINGS_BEGIN_RVA, &beg, &count)) return 0;
    s->softBldIdInitialVecCount = static_cast<int>(count);
    s->softBldIdSnapCount = 0;
    s->softBldIdSurviveIdxBefore = -1;
    s->softBldIdSurviveIdxAfter = -1;
    const size_t stride = (count > 62u) ? (count / 62u) : 1u;
    for (size_t i = 0; i < count && s->softBldIdSnapCount < 62; i += stride) {
        uintptr_t bld = 0;
        int cat = -1;
        float x = 0.0f, z = 0.0f, prog = 0.0f;
        bool demol = false;
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + i * sizeof(uintptr_t)), &bld) ||
            !ReadSoftSyncBldIdentityAndState(bld, &cat, &x, &z, &prog, &demol) ||
            demol || prog < 0.9999f) {
            continue;
        }
        SmokeCompletedBldSnap& slot = s->softBldIdSnaps[s->softBldIdSnapCount++];
        slot.cat = cat;
        slot.x = x;
        slot.z = z;
    }
    return s->softBldIdSnapCount;
}

static bool TryLatchClientNewTailSurvivePair(SmokeWorldScenarios* s)
{
    uintptr_t beg = 0;
    size_t count = 0;
    if (!s || !ReadWorldPtrRangeForSoftBldId(VEC_BUILDINGS_BEGIN_RVA, &beg, &count)) return false;
    const size_t startIdx = (s->softBldIdInitialVecCount > 0)
        ? static_cast<size_t>(s->softBldIdInitialVecCount) : 0u;
    if (count <= startIdx + 1u) return false;

    int lastIdx = -1;
    int lastCat = -1;
    float lastX = 0.0f, lastZ = 0.0f;
    for (size_t i = startIdx; i < count; ++i) {
        uintptr_t bld = 0;
        int cat = -1;
        float x = 0.0f, z = 0.0f, prog = 0.0f;
        bool demol = false;
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + i * sizeof(uintptr_t)), &bld) ||
            !ReadSoftSyncBldIdentityAndState(bld, &cat, &x, &z, &prog, &demol)) {
            continue;
        }
        if (demol || prog < 0.9999f) {
            s->softBldIdSawCoexist = true;
            continue;
        }
        lastIdx = static_cast<int>(i);
        lastCat = cat;
        lastX = x;
        lastZ = z;
    }
    if (lastIdx <= static_cast<int>(startIdx)) return false;

    s->softBldIdSurviveCat = lastCat;
    s->softBldIdSurvivePos[0] = lastX;
    s->softBldIdSurvivePos[1] = 0.0f;
    s->softBldIdSurvivePos[2] = lastZ;
    s->softBldIdSurviveIdxBefore = lastIdx;
    s->softBldIdSurviveIdxAfter = lastIdx;
    if (s->softBldIdSnapCount < 64) {
        SmokeCompletedBldSnap& slot = s->softBldIdSnaps[s->softBldIdSnapCount++];
        slot.cat = lastCat;
        slot.x = lastX;
        slot.z = lastZ;
    }
    return true;
}

static int AuditCompletedBldIdentityProgress(SmokeWorldScenarios* s, unsigned long long curBatches)
{
    uintptr_t beg = 0;
    size_t count = 0;
    if (!s || !ReadWorldPtrRangeForSoftBldId(VEC_BUILDINGS_BEGIN_RVA, &beg, &count)) return 0;
    if (static_cast<int>(count) != s->softBldIdInitialVecCount) {
        s->softBldIdSawCoexist = true;
    }
    size_t conCount = 0;
    if (ReadWorldPtrRangeForSoftBldId(VEC_CONSTRUCTIONS_BEGIN_RVA, nullptr, &conCount) && conCount > 0u) {
        s->softBldIdSawCoexist = true;
    }

    int surviving = 0;
    for (size_t i = 0; i < count; ++i) {
        uintptr_t bld = 0;
        int cat = -1;
        float x = 0.0f, z = 0.0f, prog = 0.0f;
        bool demol = false;
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + i * sizeof(uintptr_t)), &bld) ||
            !ReadSoftSyncBldIdentityAndState(bld, &cat, &x, &z, &prog, &demol)) {
            continue;
        }
        if (demol || prog < 0.9999f) {
            s->softBldIdSawCoexist = true;
        }
        if (demol) continue;
        if (s->softBldIdSurviveIdxBefore >= 0 &&
            cat == s->softBldIdSurviveCat &&
            fabsf(s->softBldIdSurvivePos[0] - x) <= 0.5f &&
            fabsf(s->softBldIdSurvivePos[2] - z) <= 0.5f) {
            s->softBldIdSurviveIdxAfter = static_cast<int>(i);
            if (!s->softBldIdSawIndexShift && static_cast<int>(i) < s->softBldIdSurviveIdxBefore) {
                s->softBldIdSawIndexShift = true;
                s->softBldIdBatchesAtShift = curBatches;
            }
        }
        for (int k = 0; k < s->softBldIdSnapCount; ++k) {
            const SmokeCompletedBldSnap& snap = s->softBldIdSnaps[k];
            if (snap.cat == cat && fabsf(snap.x - x) <= 0.5f && fabsf(snap.z - z) <= 0.5f) {
                ++surviving;
                if (prog < s->softBldIdMinProg) s->softBldIdMinProg = prog;
                if (prog < 0.9999f) s->softBldIdDropped = true;
                break;
            }
        }
    }
    return surviving;
}

static void TickHostSoftSyncBldIdentity(SmokeWorldScenarios* s,
                                        unsigned long long startTick, unsigned long long tick)
{
    if (s->softBldIdHostPhase >= 4 || tick < startTick) return;
    if (s->softBldIdHostPhase == 0) {
        char resType[64] = {};
        if (!SmokeProbe_FindSmallestResidentialTypeInMenu(resType, sizeof(resType)) &&
            !SmokeProbe_FindResidentialTypeInMenu(resType, sizeof(resType))) {
            s->softBldIdHostPhase = 4;
            return;
        }
        float cands[6][3] = {};
        const int nCand = SmokeProbe_FindClearBuildSites(1, false, 36.0f, cands, nullptr, 6);
        if (nCand < 2) {
            s->softBldIdHostPhase = 4;
            return;
        }
        memcpy(s->softBldIdEarlyCand, cands[0], sizeof(s->softBldIdEarlyCand));
        // Place early as an unfinished blueprint (paid=false) so DrainCommandDemolishAndCancel erases it
        // immediately from VEC_BUILDINGS in 1 tick under all demolition modes (including WORLD+0x5E0 == 2).
        SubmitPlaceBuilding(resType, s->softBldIdEarlyCand, false, 0);
        s->softBldIdHasUnfin = (nCand >= 3);
        if (s->softBldIdHasUnfin) {
            memcpy(s->softBldIdUnfinCand, cands[1], sizeof(s->softBldIdUnfinCand));
            SubmitPlaceBuilding(resType, s->softBldIdUnfinCand, false, 0);
            memcpy(s->softBldIdSurviveCand, cands[2], sizeof(s->softBldIdSurviveCand));
        } else {
            memcpy(s->softBldIdSurviveCand, cands[1], sizeof(s->softBldIdSurviveCand));
        }
        SubmitPlaceBuilding(resType, s->softBldIdSurviveCand, true, 0);
        s->softBldIdHostWaitTick = tick + 5ULL;
        s->softBldIdHostPhase = 1;
        return;
    }

    if (s->softBldIdHostPhase == 1) {
        const bool gotEarly = SmokeProbe_FindNewestBuildingNear(
            s->softBldIdEarlyCand, 24.0f, s->softBldIdEarlyPos, &s->softBldIdEarlyCat);
        const bool gotSurvive = SmokeProbe_FindNewestBuildingNear(
            s->softBldIdSurviveCand, 24.0f, s->softBldIdSurvivePos, &s->softBldIdSurviveCat);
        if (s->softBldIdHasUnfin) {
            (void)SmokeProbe_FindNewestBuildingNear(
                s->softBldIdUnfinCand, 24.0f, s->softBldIdUnfinPos, &s->softBldIdUnfinCat);
        }
        if ((!gotEarly || !gotSurvive || tick < s->softBldIdHostWaitTick) &&
            tick < startTick + 20ULL) {
            return;
        }
        if (gotEarly) {
            // Demolish ONLY the earlier blueprint so the surviving completed building shifts index!
            SubmitDemolishBuilding(s->softBldIdEarlyPos, s->softBldIdEarlyCat, true);
        }
        s->softBldIdHostWaitTick = tick + 20ULL;
        s->softBldIdHostPhase = 2;
        return;
    }

    if (s->softBldIdHostPhase == 2) {
        const bool earlyGone =
            SmokeProbe_FindBuildingPtrAtPos(s->softBldIdEarlyPos, s->softBldIdEarlyCat) == 0ULL;
        if (!earlyGone && tick < s->softBldIdHostWaitTick) return;
        VehicleSoftSync_RequestImmediate();
        s->softBldIdHostWaitTick = tick + 24ULL;
        s->softBldIdHostPhase = 3;
        return;
    }

    if (s->softBldIdHostPhase == 3) {
        if (tick == s->softBldIdHostWaitTick - 11ULL) {
            VehicleSoftSync_RequestImmediate();
        }
        if (tick >= s->softBldIdHostWaitTick) {
            if (SmokeProbe_FindBuildingPtrAtPos(s->softBldIdSurvivePos, s->softBldIdSurviveCat) != 0ULL) {
                SubmitDemolishBuilding(s->softBldIdSurvivePos, s->softBldIdSurviveCat, true);
            }
            if (s->softBldIdHasUnfin &&
                SmokeProbe_FindBuildingPtrAtPos(s->softBldIdUnfinPos, s->softBldIdUnfinCat) != 0ULL) {
                SubmitDemolishBuilding(s->softBldIdUnfinPos, s->softBldIdUnfinCat, true);
            }
            s->softBldIdHostPhase = 4;
        }
    }
}

void SmokeWorld_TickSoftSyncBldIdentity(SmokeWorldScenarios* s, bool isHost,
                                        unsigned long long startTick, unsigned long long tick)
{
    if (!s || !s_worldExeBase || startTick == 0ULL) return;
    if (isHost) {
        TickHostSoftSyncBldIdentity(s, startTick, tick);
        return;
    }

    if (s->softBldIdPhase >= 3 || tick < startTick) return;
    if (s->softBldIdPhase == 0) {
        s->softBldIdMinProg = 1.0f;
        const int snapped = CaptureCompletedBldIdentitySnapshot(s);
        if (snapped <= 0) {
            s->softBldIdPhase = 3;
            LogWorldAct(s->generation, tick, "SOFT_SYNC_BLD_IDENTITY", "CLIENT", "FAILED", "no_completed_blds");
            return;
        }
        VehicleSoftSyncDiagStats stBefore = {};
        VehicleSoftSync_GetDiagStats(&stBefore);
        s->softBldIdBatchesBefore = stBefore.batchesApplied;
        s->softBldIdSubmitTick = tick;
        s->softBldIdPhase = 1;
        return;
    }

    if (s->softBldIdPhase == 1) {
        if (TryLatchClientNewTailSurvivePair(s)) {
            s->softBldIdPhase = 2;
            char det[112] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "snapped=%d,vecBlds=%d,surviveIdx=%d",
                        s->softBldIdSnapCount, s->softBldIdInitialVecCount, s->softBldIdSurviveIdxBefore);
            LogWorldAct(s->generation, tick, "SOFT_SYNC_BLD_IDENTITY", "CLIENT", "SUBMITTED", det);
            return;
        }
        if (tick >= s->softBldIdSubmitTick + 22ULL) {
            s->softBldIdPhase = 3;
            LogWorldAct(s->generation, tick, "SOFT_SYNC_BLD_IDENTITY", "CLIENT", "FAILED", "tail_pair_place_timeout");
        }
        return;
    }

    if (s->softBldIdPhase == 2) {
        VehicleSoftSyncDiagStats stNow = {};
        VehicleSoftSync_GetDiagStats(&stNow);
        const int surviving = AuditCompletedBldIdentityProgress(s, stNow.batchesApplied);
        const unsigned long long postShiftBatches =
            (s->softBldIdSawIndexShift && stNow.batchesApplied >= s->softBldIdBatchesAtShift)
                ? (stNow.batchesApplied - s->softBldIdBatchesAtShift) : 0ULL;
        const bool ready = s->softBldIdSawIndexShift && (postShiftBatches >= 1ULL) && s->softBldIdSawCoexist;
        if (!ready && tick < s->softBldIdSubmitTick + 36ULL) return;

        s->softBldIdPhase = 3;
        const bool ok = !s->softBldIdDropped && (surviving > 0) &&
                        s->softBldIdSawIndexShift && (postShiftBatches >= 1ULL) && s->softBldIdSawCoexist;
        DiagLog_Printf("SMOKE",
                       "[SMOKE_SOFTSYNC_BLD_ID] snapped=%d surviving=%d idx=%d->%d shifted=%d minProg=%.4f dropped=%d coexist=%d postShiftBatches=+%llu",
                       s->softBldIdSnapCount, surviving,
                       s->softBldIdSurviveIdxBefore, s->softBldIdSurviveIdxAfter,
                       s->softBldIdSawIndexShift ? 1 : 0, static_cast<double>(s->softBldIdMinProg),
                       s->softBldIdDropped ? 1 : 0, s->softBldIdSawCoexist ? 1 : 0, postShiftBatches);
        char det[160] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE,
                    "idx=%d->%d,snapped=%d,surviving=%d,minProg=%.4f,dropped=%d,coexist=%d,batches=+%llu",
                    s->softBldIdSurviveIdxBefore, s->softBldIdSurviveIdxAfter,
                    s->softBldIdSnapCount, surviving, static_cast<double>(s->softBldIdMinProg),
                    s->softBldIdDropped ? 1 : 0, s->softBldIdSawCoexist ? 1 : 0, postShiftBatches);
        LogWorldAct(s->generation, tick, "SOFT_SYNC_BLD_IDENTITY", "CLIENT", ok ? "VERIFIED" : "FAILED", det);
    }
}

struct SmokePortPairSpec {
    const char* menuName;
    int netCategory;
    float dxA;
    float dzA;
    float dxB;
    float dzB;
    float roadOffX;
    float roadOffZ0;
    float roadOffZ1;
};

static bool SelectSmokePortPairSpec(SmokePortPairSpec* outSpec, char outType[64])
{
    static const SmokePortPairSpec kSpecs[3] = {
        // pipe_pumping_station: +Z PIPE_OUTPUT (0.02, 1.26, +8.54) -> -Z PIPE_INPUT (-0.13, 1.26, -17.96), +X ROAD (+8.97, -9.84)
        { "pipe_pumping_station", ROAD_SYNC_CATEGORY_PIPE, 0.0f, -22.0f, 0.0f, 28.0f, 18.0f, 8.0f, 30.0f },
        // road_cargo_station_small: +X CONNECTION (+16.30, 0, 0) <-> -X CONNECTION (-19.81, 0, 0), +X ROAD (+16.30, -14.0)
        { "road_cargo_station_small", ROAD_SYNC_CATEGORY_FACTORYCONN, -28.0f, 0.0f, 30.0f, 0.0f, 56.0f, -24.0f, -2.0f },
        // conveyor_engine: +Z CONVEYOR_OUTPUT (0, 0.72, +4.49) -> -Z CONVEYOR_INPUT (0, 18.07, -14.23), +X ROAD (+4.84, -9.78)
        { "conveyor_engine", ROAD_SYNC_CATEGORY_CONVEYOR, 0.0f, -30.0f, 0.0f, 38.0f, 16.0f, 18.0f, 38.0f },
    };
    for (int i = 0; i < 3; ++i) {
        const char* names[1] = { kSpecs[i].menuName };
        if (SmokeProbe_FindBuildingTypeInMenu(names, 1, 0xFFFFFFFFu, outType, 64u) &&
            _stricmp(outType, kSpecs[i].menuName) == 0) {
            *outSpec = kSpecs[i];
            return true;
        }
    }
    return false;
}

struct SmokePortFlatnessLimits {
    float minY;
    float maxSpread;
    float maxDiff;
};

static bool MeasureOwnedFootprintSpread(int owner, float cx, float cz, float halfExtent, float minY,
                                        float* outCenterY, float* outSpread)
{
    const float offsets[3] = { -halfExtent, 0.0f, halfExtent };
    float loY = 1e9f;
    float hiY = -1e9f;
    float centerY = 0.0f;
    for (int iz = 0; iz < 3; ++iz) {
        for (int ix = 0; ix < 3; ++ix) {
            const float sx = cx + offsets[ix];
            const float sz = cz + offsets[iz];
            if (TwoStates_IsActive() && !TwoStates_CanBuildAt(sx, sz, owner)) return false;
            float y = 0.0f;
            if (!TwoStates_SampleTerrainHeight(sx, sz, &y) || !isfinite(y) || y < minY || y > 350.0f) {
                return false;
            }
            if (y < loY) loY = y;
            if (y > hiY) hiY = y;
            if (ix == 1 && iz == 1) centerY = y;
        }
    }
    if (outCenterY) *outCenterY = centerY;
    if (outSpread) *outSpread = hiY - loY;
    return true;
}

static bool IsSmokePortPointClear(const float pos[3], float bldClearRadius, float netClearRadius)
{
    if (SmokeProbe_FindNewestBuildingNear(pos, bldClearRadius, nullptr, nullptr)) return false;
    static const int kBlockedCats[9] = {
        ROAD_SYNC_CATEGORY_ROAD,
        ROAD_SYNC_CATEGORY_PEDESTRIAN,
        ROAD_SYNC_CATEGORY_RAIL,
        ROAD_SYNC_CATEGORY_SECOND_ROAD,
        ROAD_SYNC_CATEGORY_PIPE,
        ROAD_SYNC_CATEGORY_CONVEYOR,
        ROAD_SYNC_CATEGORY_FACTORYCONN,
        ROAD_SYNC_CATEGORY_POWER_HIGH,
        ROAD_SYNC_CATEGORY_WATERPIPE,
    };
    RoadSyncRoadLink dummy = {};
    for (int cat : kBlockedCats) {
        if (RoadSync_FindSmokeSegmentNearPos(cat, pos, netClearRadius, &dummy, nullptr, nullptr)) {
            return false;
        }
    }
    return true;
}

struct SmokePortPairResolvedSite {
    float posA[3];
    float posB[3];
    float roadA[3];
    float roadB[3];
    float roadMid[3];
    float worstSpread;
};

static bool EvaluatePortPairRoad(int owner, const SmokePortPairSpec& spec,
                                 const SmokePortFlatnessLimits& lim, float bx, float bz, float yB,
                                 SmokePortPairResolvedSite* out, float* outRoadSpread)
{
    const float rx = bx + spec.roadOffX;
    const float rz[3] = {
        bz + spec.roadOffZ0,
        bz + 0.5f * (spec.roadOffZ0 + spec.roadOffZ1),
        bz + spec.roadOffZ1,
    };
    float ry[3] = {};
    float worst = 0.0f;
    for (int k = 0; k < 3; ++k) {
        float spread = 0.0f;
        if (!MeasureOwnedFootprintSpread(owner, rx, rz[k], 8.0f, lim.minY, &ry[k], &spread)) return false;
        const float diff = fabsf(ry[k] - yB);
        if (spread > lim.maxSpread || diff > lim.maxDiff) return false;
        const float pt[3] = { rx, ry[k], rz[k] };
        if (!IsSmokePortPointClear(pt, 28.0f, 22.0f)) return false;
        if (spread > worst) worst = spread;
        const float dy = 0.5f * diff;
        if (dy > worst) worst = dy;
    }
    out->roadA[0] = rx;   out->roadA[1] = ry[0];   out->roadA[2] = rz[0];
    out->roadMid[0] = rx; out->roadMid[1] = ry[1]; out->roadMid[2] = rz[1];
    out->roadB[0] = rx;   out->roadB[1] = ry[2];   out->roadB[2] = rz[2];
    *outRoadSpread = worst;
    return true;
}

static bool EvaluatePortPairCandidate(int owner, const SmokePortPairSpec& spec, bool needAdjRoad,
                                      const SmokePortFlatnessLimits& lim,
                                      float bx, float bz, SmokePortPairResolvedSite* out)
{
    float yA = 0.0f, spreadA = 0.0f;
    float yB = 0.0f, spreadB = 0.0f;
    if (!MeasureOwnedFootprintSpread(owner, bx + spec.dxA, bz + spec.dzA, 18.0f, lim.minY, &yA, &spreadA) ||
        !MeasureOwnedFootprintSpread(owner, bx + spec.dxB, bz + spec.dzB, 18.0f, lim.minY, &yB, &spreadB)) {
        return false;
    }
    const float abDiff = fabsf(yA - yB);
    if (spreadA > lim.maxSpread || spreadB > lim.maxSpread || abDiff > lim.maxDiff) return false;

    out->posA[0] = bx + spec.dxA; out->posA[1] = yA; out->posA[2] = bz + spec.dzA;
    out->posB[0] = bx + spec.dxB; out->posB[1] = yB; out->posB[2] = bz + spec.dzB;
    if (!IsSmokePortPointClear(out->posA, 38.0f, 26.0f) ||
        !IsSmokePortPointClear(out->posB, 38.0f, 26.0f)) {
        return false;
    }

    float roadSpread = 0.0f;
    if (needAdjRoad && !EvaluatePortPairRoad(owner, spec, lim, bx, bz, yB, out, &roadSpread)) {
        return false;
    }

    float worst = (spreadA > spreadB) ? spreadA : spreadB;
    if (0.5f * abDiff > worst) worst = 0.5f * abDiff;
    if (roadSpread > worst) worst = roadSpread;
    out->worstSpread = worst;
    return true;
}

struct SmokePortSearchContext {
    int owner;
    SmokePortPairSpec spec;
    bool needAdjRoad;
    SmokePortFlatnessLimits lim;
    SmokePortPairResolvedSite best;
    bool haveBest;
};

static bool ConsiderPortPairCenter(SmokePortSearchContext* ctx, float bx, float bz)
{
    SmokePortPairResolvedSite cur = {};
    if (!EvaluatePortPairCandidate(ctx->owner, ctx->spec, ctx->needAdjRoad, ctx->lim, bx, bz, &cur)) {
        return false;
    }
    if (!ctx->haveBest || cur.worstSpread < ctx->best.worstSpread) {
        ctx->best = cur;
        ctx->haveBest = true;
    }
    return ctx->haveBest && (ctx->best.worstSpread <= 0.05f);
}

static void RunSmokePortPairPass(SmokePortSearchContext* ctx)
{
    static const float kClearances[2] = { 48.0f, 38.0f };
    for (float clearance : kClearances) {
        float cands[24][3] = {};
        const int n = SmokeProbe_FindClearBuildSites(ctx->owner, false, clearance, cands, nullptr, 24);
        for (int i = 0; i < n; ++i) {
            if (ConsiderPortPairCenter(ctx, cands[i][0], cands[i][2])) return;
        }
    }

    const bool diag = TwoStates_IsActive() && (TwoStates_GetBorderOrientation() == COOP_BORDER_DIAGONAL);
    const float nx = diag ? 0.70710678f : 1.0f;
    const float nz = diag ? -0.70710678f : 0.0f;
    const float tx = diag ? 0.70710678f : 0.0f;
    const float tz = diag ? 0.70710678f : 1.0f;
    const float sign = (ctx->owner == 1) ? -1.0f : 1.0f;
    static const float kTDists[17] = {
        0.0f, 200.0f, -200.0f, 400.0f, -400.0f, 650.0f, -650.0f, 950.0f, -950.0f,
        1300.0f, -1300.0f, 1700.0f, -1700.0f, 2150.0f, -2150.0f, 2600.0f, -2600.0f
    };
    for (int step = 0; step < 16; ++step) {
        const float signedNd = sign * (650.0f + 160.0f * static_cast<float>(step));
        for (float td : kTDists) {
            const float bx = signedNd * nx + td * tx;
            const float bz = signedNd * nz + td * tz;
            if (ConsiderPortPairCenter(ctx, bx, bz)) return;
        }
    }
}

static bool FindSmokePortPairSite(int owner, const SmokePortPairSpec& spec, bool needAdjRoad,
                                  float outA[3], float outB[3],
                                  float outRoadA[3], float outRoadB[3], float outRoadMid[3])
{
    static const SmokePortFlatnessLimits kPasses[2] = {
        { 2.6f, 0.65f, 0.90f },
        { 2.5f, 1.25f, 1.60f },
    };
    SmokePortSearchContext ctx = {};
    ctx.owner = owner;
    ctx.spec = spec;
    ctx.needAdjRoad = needAdjRoad;
    ctx.best.worstSpread = 1e9f;

    int pass = 0;
    for (; pass < 2; ++pass) {
        ctx.lim = kPasses[pass];
        RunSmokePortPairPass(&ctx);
        if (ctx.haveBest) break;
    }
    if (!ctx.haveBest) return false;

    const SmokePortPairResolvedSite& best = ctx.best;
    DiagLog_Printf("SMOKE", "[SMOKE_PORTSITE] owner=%d needRoad=%d A=(%.1f,%.2f,%.1f) B=(%.1f,%.2f,%.1f) spread=%.3f pass=%d",
                   owner, needAdjRoad ? 1 : 0,
                   best.posA[0], best.posA[1], best.posA[2],
                   best.posB[0], best.posB[1], best.posB[2],
                   static_cast<double>(best.worstSpread), pass);

    memcpy(outA, best.posA, sizeof(best.posA));
    memcpy(outB, best.posB, sizeof(best.posB));
    if (needAdjRoad) {
        if (outRoadA) memcpy(outRoadA, best.roadA, sizeof(best.roadA));
        if (outRoadB) memcpy(outRoadB, best.roadB, sizeof(best.roadB));
        if (outRoadMid) memcpy(outRoadMid, best.roadMid, sizeof(best.roadMid));
    }
    return true;
}

static void CleanupAutoConnPortScenario(int netCat, bool gotA, const float posA[3], int catA,
                                        bool gotB, const float posB[3], int catB)
{
    if (gotB) SubmitDemolishBuilding(posB, catB, true);
    if (gotA) SubmitDemolishBuilding(posA, catA, true);
    const float mid[3] = {
        0.5f * (posA[0] + posB[0]),
        0.5f * (posA[1] + posB[1]),
        0.5f * (posA[2] + posB[2])
    };
    RoadSyncRoadLink netLink = {};
    if (RoadSync_FindSmokeSegmentNearPos(netCat, mid, 36.0f, &netLink, nullptr, nullptr)) {
        (void)SubmitDemolishSegment(netCat, netLink, false);
    }
    RoadSyncRoadLink strayRoad = {};
    if (gotB && RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, posB, 28.0f, &strayRoad, nullptr, nullptr)) {
        (void)SubmitDemolishSegment(ROAD_SYNC_CATEGORY_ROAD, strayRoad, false);
    }
}

void SmokeWorld_TickAutoConnPortToPort(SmokeWorldScenarios* s, bool isHost,
                                       unsigned long long startTick, unsigned long long tick)
{
    if (!s || !s_worldExeBase || startTick == 0ULL || s_adv.autoConnPhase >= 4) return;
    const char* role = isHost ? "HOST" : "CLIENT";

    if (s_adv.autoConnPhase == 0) {
        if (tick < startTick) return;
        SmokePortPairSpec spec = {};
        const bool haveSpec = SelectSmokePortPairSpec(&spec, s_adv.autoConnType);
        const bool haveSite = haveSpec && FindSmokePortPairSite(1, spec, false, s_adv.autoConnPosA, s_adv.autoConnPosB,
                                                                nullptr, nullptr, nullptr);
        if (!haveSpec || !haveSite) {
            s_adv.autoConnPhase = 4;
            LogWorldAct(s->generation, tick, "BLD_AUTOCONN_PORT_TO_PORT", role, "FAILED", "no_port_type_or_site");
            return;
        }
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        s_adv.autoConnNetCat = spec.netCategory;
        s_adv.autoConnBld0 = sum.buildings + sum.constructions;
        s_adv.autoConnSeg0 = SmokeProbe_ReadNetCategoryCount(spec.netCategory);
        if (isHost) {
            // Place Building A with NO_AUTOCONN so A never lays a 150m access road across B's footprint.
            SubmitPlaceBuilding(s_adv.autoConnType, s_adv.autoConnPosA, true, BUILD_PLACE_PICK_NO_AUTOCONN, 0);
        }
        s_adv.autoConnWaitTick = tick + (isHost ? 16ULL : 20ULL);
        s_adv.autoConnPhase = 1;
        LogWorldAct(s->generation, tick, "BLD_AUTOCONN_PORT_TO_PORT", role, "SUBMITTED", s_adv.autoConnType);
        return;
    }

    if (s_adv.autoConnPhase == 1) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        const int bldNow = sum.buildings + sum.constructions;
        s_adv.autoConnGotA = SmokeProbe_FindNewestBuildingNear(s_adv.autoConnPosA, 24.0f,
                                                               s_adv.autoConnOutA, &s_adv.autoConnCatA);
        if (!s_adv.autoConnGotA) {
            if (tick >= s_adv.autoConnWaitTick) {
                s_adv.autoConnPhase = 4;
                LogWorldAct(s->generation, tick, "BLD_AUTOCONN_PORT_TO_PORT", role, "FAILED", "bldA_place_timeout");
            }
            return;
        }
        s_adv.autoConnBldAfterA = bldNow;
        s_adv.autoConnSegAfterA = SmokeProbe_ReadNetCategoryCount(s_adv.autoConnNetCat);
        if (isHost) {
            // Place Building B WITHOUT Ctrl (pickModes = 0) -> must auto-connect port-to-port with Building A!
            SubmitPlaceBuilding(s_adv.autoConnType, s_adv.autoConnPosB, true, 0, 0);
        }
        s_adv.autoConnWaitTick = tick + (isHost ? 16ULL : 20ULL);
        s_adv.autoConnPhase = 2;
        return;
    }

    if (s_adv.autoConnPhase == 2) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        const int bldNow = sum.buildings + sum.constructions;
        const bool gotB = SmokeProbe_FindNewestBuildingNear(s_adv.autoConnPosB, 24.0f,
                                                            s_adv.autoConnOutB, &s_adv.autoConnCatB);
        const int segNow = SmokeProbe_ReadNetCategoryCount(s_adv.autoConnNetCat);
        if ((!gotB || segNow <= s_adv.autoConnSegAfterA) && tick < s_adv.autoConnWaitTick) {
            return;
        }
        const int segDelta = segNow - s_adv.autoConnSegAfterA;
        const bool ok = s_adv.autoConnGotA && gotB && (segDelta >= 1);

        DiagLog_Printf("SMOKE",
                       "[SMOKE_AUTOCONN] role=%s type=%s netCat=%d blds=%d->%d->%d segs=%d->%d->%d delta=%+d ok=%d",
                       role, s_adv.autoConnType, s_adv.autoConnNetCat,
                       s_adv.autoConnBld0, s_adv.autoConnBldAfterA, bldNow,
                       s_adv.autoConnSeg0, s_adv.autoConnSegAfterA, segNow,
                       segDelta, ok ? 1 : 0);
        char det[128] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "type=%s,netCat=%d,blds=%d->%d->%d,segs=%d->%d->%d",
                    s_adv.autoConnType, s_adv.autoConnNetCat,
                    s_adv.autoConnBld0, s_adv.autoConnBldAfterA, bldNow,
                    s_adv.autoConnSeg0, s_adv.autoConnSegAfterA, segNow);
        LogWorldAct(s->generation, tick, "BLD_AUTOCONN_PORT_TO_PORT", role, ok ? "VERIFIED" : "FAILED", det);
        if (isHost) {
            // Keep A, B, and the auto-connected segment alive through POST_AUTOCONN parity (startTick + 16)!
            s_adv.autoConnGotB = gotB;
            s_adv.autoConnCleanupTick = startTick + 20ULL;
            s_adv.autoConnPhase = 3;
        } else {
            s_adv.autoConnPhase = 4;
        }
        return;
    }

    if (s_adv.autoConnPhase == 3 && isHost && tick >= s_adv.autoConnCleanupTick) {
        CleanupAutoConnPortScenario(s_adv.autoConnNetCat, s_adv.autoConnGotA, s_adv.autoConnOutA, s_adv.autoConnCatA,
                                    s_adv.autoConnGotB, s_adv.autoConnOutB, s_adv.autoConnCatB);
        s_adv.autoConnPhase = 4;
    }
}

static bool IsPrimarySmokeClientInstance()
{
    char buf[16] = {};
    const DWORD n = GetEnvironmentVariableA("REPUBLICMP_CLIENT_IDX", buf, sizeof(buf));
    return (n == 0 || n >= sizeof(buf) || strcmp(buf, "1") == 0);
}

void SmokeWorld_TickCtrlSuppressAutoConn(SmokeWorldScenarios* s, bool isHost, bool twoStates,
                                         unsigned long long startTick, unsigned long long tick)
{
    if (!s || !s_worldExeBase || startTick == 0ULL || s_adv.ctrlSupPhase >= 4) return;
    const bool isSubmitter = !isHost && IsPrimarySmokeClientInstance();
    const char* role = isHost ? "HOST" : "CLIENT";

    const int owner = twoStates ? 2 : 1;
    if (s_adv.ctrlSupPhase == 0) {
        if (tick < startTick) return;
        SmokePortPairSpec spec = {};
        const bool haveSpec = SelectSmokePortPairSpec(&spec, s_adv.ctrlSupType);
        const bool haveSite = haveSpec && FindSmokePortPairSite(owner, spec, true,
                                                                s_adv.ctrlSupPosA, s_adv.ctrlSupPosB,
                                                                s_adv.ctrlSupRoadA, s_adv.ctrlSupRoadB,
                                                                s_adv.ctrlSupRoadMid);
        if (!haveSpec || !haveSite) {
            s_adv.ctrlSupPhase = 4;
            LogWorldAct(s->generation, tick, "BLD_CTRL_SUPPRESS_AUTOCONN", role, "FAILED", "no_ctrl_type_or_site");
            return;
        }
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        s_adv.ctrlSupNetCat = spec.netCategory;
        s_adv.ctrlSupBld0 = sum.buildings + sum.constructions;
        s_adv.ctrlSupRoadBeforePrep = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        if (isSubmitter) {
            SubmitPlaceBuilding(s_adv.ctrlSupType, s_adv.ctrlSupPosA, true, BUILD_PLACE_PICK_NO_AUTOCONN, 0);
            SubmitStraightSegment(ROAD_SYNC_CATEGORY_ROAD, s_adv.ctrlSupRoadA, s_adv.ctrlSupRoadB, 0, 0, nullptr);
        }
        s_adv.ctrlSupWaitTick = tick + (isSubmitter ? 16ULL : 20ULL);
        s_adv.ctrlSupPhase = 1;
        LogWorldAct(s->generation, tick, "BLD_CTRL_SUPPRESS_AUTOCONN", role, "SUBMITTED", s_adv.ctrlSupType);
        return;
    }

    if (s_adv.ctrlSupPhase == 1) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        const int bldNow = sum.buildings + sum.constructions;
        const int roadsNow = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        RoadSyncRoadLink roadLink = {};
        s_adv.ctrlSupGotA = SmokeProbe_FindNewestBuildingNear(s_adv.ctrlSupPosA, 24.0f,
                                                              s_adv.ctrlSupOutA, &s_adv.ctrlSupCatA);
        const bool gotRoad = RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, s_adv.ctrlSupRoadMid,
                                                              18.0f, &roadLink, nullptr, nullptr);
        if (!s_adv.ctrlSupGotA || !gotRoad) {
            if (tick >= s_adv.ctrlSupWaitTick) {
                if (isSubmitter) {
                    if (s_adv.ctrlSupGotA) SubmitDemolishBuilding(s_adv.ctrlSupOutA, s_adv.ctrlSupCatA, true);
                    if (gotRoad) (void)SubmitDemolishSegment(ROAD_SYNC_CATEGORY_ROAD, roadLink, false);
                }
                s_adv.ctrlSupPhase = 4;
                LogWorldAct(s->generation, tick, "BLD_CTRL_SUPPRESS_AUTOCONN", role, "FAILED", "prep_bldA_or_road_timeout");
            }
            return;
        }
        s_adv.ctrlSupBldBeforeB = bldNow;
        s_adv.ctrlSupRoadsBeforeB = roadsNow;
        s_adv.ctrlSupPathsBeforeB = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_PEDESTRIAN);
        s_adv.ctrlSupPipesBeforeB = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_PIPE);
        s_adv.ctrlSupConvBeforeB = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_CONVEYOR);
        s_adv.ctrlSupFcBeforeB = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_FACTORYCONN);
        if (isSubmitter) {
            s_adv.ctrlSupSubmitMs = GetTickCount64();
            // Place Building B right next to BOTH Building A's port AND the adjacent road WITH Ctrl (0x04)!
            SubmitPlaceBuilding(s_adv.ctrlSupType, s_adv.ctrlSupPosB, true, BUILD_PLACE_PICK_NO_AUTOCONN, 0);
        }
        s_adv.ctrlSupWaitTick = tick + (isSubmitter ? 16ULL : 20ULL);
        s_adv.ctrlSupPhase = 2;
        return;
    }

    if (s_adv.ctrlSupPhase == 2) {
        s_adv.ctrlSupGotB = SmokeProbe_FindNewestBuildingNear(s_adv.ctrlSupPosB, 24.0f,
                                                              s_adv.ctrlSupOutB, &s_adv.ctrlSupCatB);
        if (!s_adv.ctrlSupGotB && tick < s_adv.ctrlSupWaitTick) return;
        // Observers verify 1 tick after B lands, BEFORE submitter verifies & cleans up 3 ticks after B lands.
        s_adv.ctrlSupWaitTick = tick + (isSubmitter ? 3ULL : 1ULL);
        s_adv.ctrlSupPhase = 3;
        return;
    }

    if (s_adv.ctrlSupPhase == 3 && tick >= s_adv.ctrlSupWaitTick) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        const int bldAfterB = sum.buildings + sum.constructions;
        const int dRoad = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD) - s_adv.ctrlSupRoadsBeforeB;
        const int dPath = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_PEDESTRIAN) - s_adv.ctrlSupPathsBeforeB;
        const int dPipe = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_PIPE) - s_adv.ctrlSupPipesBeforeB;
        const int dConv = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_CONVEYOR) - s_adv.ctrlSupConvBeforeB;
        const int dFc = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_FACTORYCONN) - s_adv.ctrlSupFcBeforeB;
        const bool ok = s_adv.ctrlSupGotB &&
                        (dRoad == 0) && (dPath == 0) && (dPipe == 0) && (dConv == 0) && (dFc == 0);

        DiagLog_Printf("SMOKE",
                       "[SMOKE_CTRL_NO_AUTOCONN] role=%s type=%s pickModes=0x%X blds=%d->%d "
                       "dRoad=%d dPath=%d dPipe=%d dConv=%d dFc=%d ok=%d",
                       role, s_adv.ctrlSupType, BUILD_PLACE_PICK_NO_AUTOCONN,
                       s_adv.ctrlSupBldBeforeB, bldAfterB,
                       dRoad, dPath, dPipe, dConv, dFc, ok ? 1 : 0);

        if (isSubmitter) {
            if (s_adv.ctrlSupGotB) SubmitDemolishBuilding(s_adv.ctrlSupOutB, s_adv.ctrlSupCatB, true);
            if (s_adv.ctrlSupGotA) SubmitDemolishBuilding(s_adv.ctrlSupOutA, s_adv.ctrlSupCatA, true);
            RoadSyncRoadLink roadLink = {};
            if (RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, s_adv.ctrlSupRoadMid, 18.0f, &roadLink, nullptr, nullptr)) {
                (void)SubmitDemolishSegment(ROAD_SYNC_CATEGORY_ROAD, roadLink, false);
            }
            if (ok) {
                SmokeProbe_EmitClientLatency("BLD_CTRL_SUPPRESS_AUTOCONN", "CLIENT", s_adv.ctrlSupSubmitMs);
            }
        }
        s_adv.ctrlSupPhase = 4;
        char det[144] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE,
                    "type=%s,blds=%d->%d,dRoad=%d,dPath=%d,dPipe=%d,dConv=%d,dFc=%d",
                    s_adv.ctrlSupType, s_adv.ctrlSupBldBeforeB, bldAfterB,
                    dRoad, dPath, dPipe, dConv, dFc);
        LogWorldAct(s->generation, tick, "BLD_CTRL_SUPPRESS_AUTOCONN", role, ok ? "VERIFIED" : "FAILED", det);
    }
}

void SmokeWorld_TickTwoStatesVehOwnerShift(SmokeWorldScenarios* s, bool isHost, bool twoStates,
                                           unsigned long long startTick, unsigned long long tick)
{
    if (!s || !twoStates || !s_worldExeBase || startTick == 0ULL || tick < startTick || s_adv.vehOwnerShiftDone) {
        return;
    }
    s_adv.vehOwnerShiftDone = true;
    const char* role = isHost ? "HOST" : "CLIENT";
    LogWorldAct(s->generation, tick, "TWO_STATES_VEH_OWNER_SHIFT_AND_CROSS_BORDER", role, "SUBMITTED", "check_live_vehicles");

    unsigned char* world = const_cast<unsigned char*>(s_worldExeBase) + WORLD_RVA;
    int vehs = 0;
    int owner1 = 0;
    int owner2 = 0;
    int reindexed = 0;
    int flips = 0;
    int mismatches = 0;
    int invalidOwner = 0;
    int restoreFails = 0;

    unsigned char* anyBld = nullptr;
    uintptr_t bldBegin = 0;
    size_t bldCount = 0;
    if (SafeReadPtrVecBounds(world + WORLD_BUILDINGS_OFFSET, &bldBegin, &bldCount, 200000u)) {
        (void)SafeReadPod(reinterpret_cast<unsigned char* const*>(bldBegin), &anyBld);
    }

    uintptr_t vehBegin = 0;
    size_t vehCountRaw = 0;
    if (SafeReadPtrVecBounds(world + WORLD_VEHICLES_OFFSET, &vehBegin, &vehCountRaw, 200000u)) {
        vehs = static_cast<int>(vehCountRaw);
        unsigned char* const* arr = reinterpret_cast<unsigned char* const*>(vehBegin);
        for (int i = 0; i < vehs; ++i) {
            unsigned char* veh = nullptr;
            if (!SafeReadPod(&arr[i], &veh) || !veh || !IsPointerLikeX64(reinterpret_cast<uintptr_t>(veh))) {
                ++invalidOwner;
                continue;
            }
            int curId = -1;
            if (SafeReadPod(veh + VEH_ID_OFFSET, &curId) && curId == i) ++reindexed;
            const int baseOwner = TwoStates_GetVehicleOwner(i, veh);
            const int idOwner = TwoStates_GetVehicleOwner(i, nullptr);
            if (baseOwner == 1) ++owner1;
            else if (baseOwner == 2) ++owner2;
            else ++invalidOwner;
            if (idOwner != baseOwner) ++mismatches;

            float origPos[3] = {};
            uintptr_t origCurBld = 0;
            uintptr_t origStoppedBld = 0;
            if (SafeMemcpyPod(origPos, veh + VEH_POS_OFFSET, sizeof(origPos)) &&
                SafeReadPod(veh + VEH_CUR_BLD_OFFSET, &origCurBld) &&
                SafeReadPod(veh + VEH_STOPPED_BLD_OFFSET, &origStoppedBld)) {
                float probePos[3] = {
                    (baseOwner == 1) ? 1500.0f : -1500.0f,
                    origPos[1],
                    (baseOwner == 1) ? -1500.0f : 1500.0f
                };
                const uintptr_t probeBld = reinterpret_cast<uintptr_t>(anyBld);
                (void)SafeMemcpyPod(veh + VEH_POS_OFFSET, probePos, sizeof(probePos));
                (void)SafeWritePod(veh + VEH_CUR_BLD_OFFSET, probeBld);
                (void)SafeWritePod(veh + VEH_STOPPED_BLD_OFFSET, probeBld);
                const int afterOwner = TwoStates_GetVehicleOwner(i, veh);
                if (!SafeMemcpyPod(veh + VEH_POS_OFFSET, origPos, sizeof(origPos))) ++restoreFails;
                if (!SafeWritePod(veh + VEH_CUR_BLD_OFFSET, origCurBld)) ++restoreFails;
                if (!SafeWritePod(veh + VEH_STOPPED_BLD_OFFSET, origStoppedBld)) ++restoreFails;
                if (afterOwner != baseOwner) ++flips;
            } else {
                ++restoreFails;
            }
        }
    }

    const bool ok = (vehs >= 1) && (invalidOwner == 0) && (flips == 0) && (mismatches == 0) && (restoreFails == 0);
    DiagLog_Printf("SMOKE",
                   "[SMOKE_TWO_STATES_VEH_OWNER] role=%s vehs=%d w=%d e=%d reindexed=%d flips=%d mismatch=%d invalid=%d rfails=%d ok=%d",
                   role, vehs, owner1, owner2, reindexed, flips, mismatches, invalidOwner, restoreFails, ok ? 1 : 0);
    char det[160] = {};
    _snprintf_s(det, sizeof(det), _TRUNCATE,
                "vehs=%d,w=%d,e=%d,reidx=%d,flips=%d,mis=%d,inv=%d,rf=%d",
                vehs, owner1, owner2, reindexed, flips, mismatches, invalidOwner, restoreFails);
    LogWorldAct(s->generation, tick, "TWO_STATES_VEH_OWNER_SHIFT_AND_CROSS_BORDER", role, ok ? "VERIFIED" : "FAILED", det);
}

static bool EvaluateFarmBigSite(int owner, float bx, float bz, float maxSpread, float outPos[3])
{
    float yCenter = 0.0f, yLeft = 0.0f, yRight = 0.0f;
    float sCenter = 0.0f, sLeft = 0.0f, sRight = 0.0f;
    if (!MeasureOwnedFootprintSpread(owner, bx, bz, 64.0f, 2.6f, &yCenter, &sCenter) ||
        !MeasureOwnedFootprintSpread(owner, bx - 96.0f, bz, 54.0f, 2.6f, &yLeft, &sLeft) ||
        !MeasureOwnedFootprintSpread(owner, bx + 96.0f, bz, 54.0f, 2.6f, &yRight, &sRight)) {
        return false;
    }
    const float maxDiff = (fabsf(yCenter - yLeft) > fabsf(yCenter - yRight))
        ? fabsf(yCenter - yLeft) : fabsf(yCenter - yRight);
    if (sCenter > maxSpread || sLeft > maxSpread || sRight > maxSpread || maxDiff > maxSpread) {
        return false;
    }
    const float pCenter[3] = { bx, yCenter, bz };
    const float pLeft[3]   = { bx - 105.0f, yLeft, bz };
    const float pRight[3]  = { bx + 105.0f, yRight, bz };
    if (!IsSmokePortPointClear(pCenter, 175.0f, 160.0f) ||
        !IsSmokePortPointClear(pLeft, 85.0f, 75.0f) ||
        !IsSmokePortPointClear(pRight, 85.0f, 75.0f)) {
        return false;
    }
    memcpy(outPos, pCenter, sizeof(pCenter));
    return true;
}

static bool IsFarEnoughXZ(float x, float z, const float* avoidPos, float minDist)
{
    if (!avoidPos) return true;
    const float dx = x - avoidPos[0];
    const float dz = z - avoidPos[2];
    return (dx * dx + dz * dz) >= (minDist * minDist);
}

static bool EvaluateFarmSmallSite(int owner, float bx, float bz, bool needAdjRoad,
                                  float maxSpread, const float* avoidA, float avoidDistA,
                                  const float* avoidB, float avoidDistB,
                                  float outPos[3], float outRoadA[3], float outRoadMid[3], float outRoadB[3])
{
    if (!IsFarEnoughXZ(bx, bz, avoidA, avoidDistA) || !IsFarEnoughXZ(bx, bz, avoidB, avoidDistB)) {
        return false;
    }
    float yCenter = 0.0f, spread = 0.0f;
    if (!MeasureOwnedFootprintSpread(owner, bx, bz, 46.0f, 2.6f, &yCenter, &spread) || spread > maxSpread) {
        return false;
    }
    const float pos[3] = { bx, yCenter, bz };
    if (!IsSmokePortPointClear(pos, 72.0f, 60.0f)) return false;
    if (needAdjRoad) {
        const float rx[3] = { bx + 60.0f, bx + 76.0f, bx + 92.0f };
        float ry[3] = {};
        for (int k = 0; k < 3; ++k) {
            float rs = 0.0f;
            if (!MeasureOwnedFootprintSpread(owner, rx[k], bz, 8.0f, 2.6f, &ry[k], &rs) ||
                rs > maxSpread || fabsf(ry[k] - yCenter) > maxSpread) {
                return false;
            }
            const float rpt[3] = { rx[k], ry[k], bz };
            if (!IsSmokePortPointClear(rpt, 36.0f, 24.0f)) return false;
        }
        outRoadA[0] = rx[0];   outRoadA[1] = ry[0];   outRoadA[2] = bz;
        outRoadMid[0] = rx[1]; outRoadMid[1] = ry[1]; outRoadMid[2] = bz;
        outRoadB[0] = rx[2];   outRoadB[1] = ry[2];   outRoadB[2] = bz;
    }
    memcpy(outPos, pos, sizeof(pos));
    return true;
}

static bool SearchFarmCandidateGrid(int owner, bool isBig, bool needAdjRoad,
                                    const float* avoidA, float avoidDistA,
                                    const float* avoidB, float avoidDistB,
                                    float outPos[3], float outRoadA[3], float outRoadMid[3], float outRoadB[3])
{
    static const float kMaxSpreads[2] = { 1.4f, 3.0f };
    const bool diag = TwoStates_IsActive() && (TwoStates_GetBorderOrientation() == COOP_BORDER_DIAGONAL);
    const float nx = diag ? 0.70710678f : 1.0f;
    const float nz = diag ? -0.70710678f : 0.0f;
    const float tx = diag ? 0.70710678f : 0.0f;
    const float tz = diag ? 0.70710678f : 1.0f;
    const float sign = (owner == 1) ? -1.0f : 1.0f;
    static const float kTDists[17] = {
        0.0f, 220.0f, -220.0f, 450.0f, -450.0f, 700.0f, -700.0f, 1000.0f, -1000.0f,
        1350.0f, -1350.0f, 1750.0f, -1750.0f, 2200.0f, -2200.0f, 2700.0f, -2700.0f
    };

    for (float maxSpread : kMaxSpreads) {
        float cands[24][3] = {};
        const int n = SmokeProbe_FindClearBuildSites(owner, false, isBig ? 90.0f : 48.0f, cands, nullptr, 24);
        for (int i = 0; i < n; ++i) {
            const bool hit = isBig
                ? EvaluateFarmBigSite(owner, cands[i][0], cands[i][2], maxSpread, outPos)
                : EvaluateFarmSmallSite(owner, cands[i][0], cands[i][2], needAdjRoad, maxSpread,
                                        avoidA, avoidDistA, avoidB, avoidDistB,
                                        outPos, outRoadA, outRoadMid, outRoadB);
            if (hit) return true;
        }
        for (int step = 0; step < 18; ++step) {
            const float signedNd = sign * (700.0f + 180.0f * static_cast<float>(step));
            for (float td : kTDists) {
                const float bx = signedNd * nx + td * tx;
                const float bz = signedNd * nz + td * tz;
                const bool hit = isBig
                    ? EvaluateFarmBigSite(owner, bx, bz, maxSpread, outPos)
                    : EvaluateFarmSmallSite(owner, bx, bz, needAdjRoad, maxSpread,
                                            avoidA, avoidDistA, avoidB, avoidDistB,
                                            outPos, outRoadA, outRoadMid, outRoadB);
                if (hit) return true;
            }
        }
    }
    return false;
}

static bool FindFarmFieldPtrInVecNear(size_t vecOff, const float pos[3], float maxDistXZ,
                                      unsigned long long* outPtr, int* outId, int* outCat, float* outProg)
{
    if (outPtr) *outPtr = 0ULL;
    if (outId) *outId = -1;
    if (outCat) *outCat = -1;
    if (outProg) *outProg = 0.0f;
    if (!s_worldExeBase || !pos) return false;
    uintptr_t beg = 0;
    size_t count = 0;
    if (!SafeReadPtrVecBounds(s_worldExeBase + WORLD_RVA + vecOff, &beg, &count, 200000u)) return false;
    const auto* arr = reinterpret_cast<const unsigned char* const*>(beg);
    const float maxSq = maxDistXZ * maxDistXZ;
    float bestSq = maxSq + 1.0f;
    unsigned long long bestPtr = 0ULL;
    int bestId = -1, bestCat = -1;
    float bestProg = 0.0f;
    for (size_t i = 0; i < count; ++i) {
        const unsigned char* b = nullptr;
        if (!SafeReadPod(&arr[i], &b) || !b || !IsPointerLikeX64(reinterpret_cast<uintptr_t>(b))) continue;
        float bx = 0.0f, bz = 0.0f;
        if (!SafeReadPod(b + OBJ_POS_OFFSET, &bx) || !SafeReadPod(b + OBJ_POS_OFFSET + 8u, &bz)) continue;
        const float dx = bx - pos[0];
        const float dz = bz - pos[2];
        const float d2 = dx * dx + dz * dz;
        if (d2 > maxSq || d2 >= bestSq) continue;
        const unsigned char* btype = nullptr;
        int32_t cat = -1;
        if (!SafeReadPod(b + BLD_TYPE_OFFSET, &btype) || !btype ||
            !IsPointerLikeX64(reinterpret_cast<uintptr_t>(btype)) ||
            !SafeReadPod(btype + BLD_TYPE_CATEGORY_OFFSET, &cat) ||
            cat != BLD_CAT_FARM_FIELD) {
            continue;
        }
        int id = -1;
        float prog = 0.0f;
        (void)SafeReadPod(b + 0u, &id);
        (void)SafeReadPod(b + BLD_PROGRESS_OFFSET, &prog);
        bestSq = d2;
        bestPtr = reinterpret_cast<unsigned long long>(b);
        bestId = id;
        bestCat = cat;
        bestProg = prog;
    }
    if (!bestPtr) return false;
    if (outPtr) *outPtr = bestPtr;
    if (outId) *outId = bestId;
    if (outCat) *outCat = bestCat;
    if (outProg) *outProg = bestProg;
    return true;
}

static bool VerifyFarmFieldDualVector(const float pos[3], unsigned long long* outPtr, int* outId)
{
    unsigned long long ptrBld = 0ULL, ptrCon = 0ULL;
    int idBld = -1, idCon = -1, catBld = -1, catCon = -1;
    float progBld = 0.0f, progCon = 0.0f;
    const bool inBld = FindFarmFieldPtrInVecNear(WORLD_BUILDINGS_OFFSET, pos, 28.0f, &ptrBld, &idBld, &catBld, &progBld);
    const bool inCon = FindFarmFieldPtrInVecNear(WORLD_CONSTRUCTIONS_OFFSET, pos, 28.0f, &ptrCon, &idCon, &catCon, &progCon);
    if (!inBld || !inCon || ptrBld == 0ULL || ptrBld != ptrCon ||
        catBld != BLD_CAT_FARM_FIELD || catCon != BLD_CAT_FARM_FIELD ||
        fabsf(progBld - 1.0f) > 1e-3f) {
        return false;
    }
    if (outPtr) *outPtr = ptrBld;
    if (outId) *outId = idBld;
    return true;
}

static bool IsFarmFieldStillInEitherVector(const float pos[3])
{
    return FindFarmFieldPtrInVecNear(WORLD_BUILDINGS_OFFSET, pos, 28.0f, nullptr, nullptr, nullptr, nullptr) ||
           FindFarmFieldPtrInVecNear(WORLD_CONSTRUCTIONS_OFFSET, pos, 28.0f, nullptr, nullptr, nullptr, nullptr);
}

static bool FindSmokeRoadVehicleForFieldStop(int owner, unsigned long long* outVehPtr, int* outVehId, unsigned* outStops)
{
    if (outVehPtr) *outVehPtr = 0ULL;
    if (outVehId) *outVehId = 0;
    if (outStops) *outStops = 0u;
    if (!s_worldExeBase) return false;
    uintptr_t beg = 0;
    size_t count = 0;
    if (!SafeReadPtrVecBounds(s_worldExeBase + WORLD_RVA + WORLD_VEHICLES_OFFSET, &beg, &count, 200000u)) return false;
    const auto* arr = reinterpret_cast<const unsigned char* const*>(beg);
    const bool twoStates = TwoStates_IsActive();
    unsigned long long bestPtr = 0ULL;
    int bestId = 0, bestScore = -1;
    unsigned bestStops = 0u;
    for (size_t i = 0; i < count; ++i) {
        const unsigned char* v = nullptr;
        if (!SafeReadPod(&arr[i], &v) || !v || !IsPointerLikeX64(reinterpret_cast<uintptr_t>(v))) continue;
        const unsigned char* vtype = nullptr;
        int32_t vcat = -1;
        if (!SafeReadPod(v + VEH_TYPE_PTR_OFFSET, &vtype) || !vtype ||
            !IsPointerLikeX64(reinterpret_cast<uintptr_t>(vtype)) ||
            !SafeReadPod(vtype + VEH_TYPE_CATEGORY_OFFSET, &vcat) || (vcat != 1 && vcat != 2)) {
            continue;
        }
        int vid = 0;
        if (!SafeReadPod(v + VEH_ID_OFFSET, &vid)) continue;
        if (twoStates && TwoStates_GetVehicleOwner(vid, v) != owner) continue;
        const unsigned long long vp = reinterpret_cast<unsigned long long>(v);
        const int parkClass = SmokeProbe_ClassifyVehicleParkingForStops(vp);
        if (parkClass <= 0) continue;
        unsigned stops = 0u;
        if (!SmokeProbe_ReadVehicleStopCount(vp, &stops)) continue;
        const int score = parkClass * 2 + ((vcat == 1) ? 1 : 0);
        if (score > bestScore) {
            bestScore = score;
            bestPtr = vp;
            bestId = vid;
            bestStops = stops;
            if (bestScore >= 5) break;
        }
    }
    if (!bestPtr) return false;
    if (outVehPtr) *outVehPtr = bestPtr;
    if (outVehId) *outVehId = bestId;
    if (outStops) *outStops = bestStops;
    return true;
}

static bool VerifyVehicleStopPointsToField(unsigned long long vehPtr, unsigned long long fieldPtr, unsigned* outStopIdx)
{
    if (outStopIdx) *outStopIdx = 0u;
    if (!vehPtr || !fieldPtr || !IsPointerLikeX64(static_cast<uintptr_t>(vehPtr))) return false;
    uintptr_t beg = 0;
    size_t count = 0;
    if (!SafeReadPtrVecBounds(reinterpret_cast<const unsigned char*>(static_cast<uintptr_t>(vehPtr)) + VEH_STOP_BLD_PTR_VEC_OFF,
                              &beg, &count, 256u)) {
        return false;
    }
    const auto* arr = reinterpret_cast<const uintptr_t*>(beg);
    for (size_t i = count; i > 0; --i) {
        uintptr_t b = 0;
        if (SafeReadPod(&arr[i - 1u], &b) && static_cast<unsigned long long>(b) == fieldPtr) {
            if (outStopIdx) *outStopIdx = static_cast<unsigned>(i - 1u);
            return true;
        }
    }
    return false;
}

static bool FindOwnedFarmWithSourceSlots(int owner, unsigned long long* outFarmPtr, unsigned long long* outOrigSrc)
{
    if (outFarmPtr) *outFarmPtr = 0ULL;
    if (outOrigSrc) *outOrigSrc = 0ULL;
    if (!s_worldExeBase) return false;
    uintptr_t beg = 0;
    size_t count = 0;
    if (!SafeReadPtrVecBounds(s_worldExeBase + WORLD_RVA + WORLD_BUILDINGS_OFFSET, &beg, &count, 200000u)) return false;
    const auto* arr = reinterpret_cast<const unsigned char* const*>(beg);
    const bool twoStates = TwoStates_IsActive();
    for (size_t i = 0; i < count; ++i) {
        const unsigned char* b = nullptr;
        if (!SafeReadPod(&arr[i], &b) || !b || !IsPointerLikeX64(reinterpret_cast<uintptr_t>(b))) continue;
        const unsigned char* btype = nullptr;
        int32_t cat = -1;
        if (!SafeReadPod(b + BLD_TYPE_OFFSET, &btype) || !btype ||
            !IsPointerLikeX64(reinterpret_cast<uintptr_t>(btype)) ||
            !SafeReadPod(btype + BLD_TYPE_CATEGORY_OFFSET, &cat) || cat != 14) {
            continue;
        }
        int id = 0;
        float bx = 0.0f, bz = 0.0f;
        if (!SafeReadPod(b, &id) || !SafeReadPod(b + OBJ_POS_OFFSET, &bx) || !SafeReadPod(b + OBJ_POS_OFFSET + 8u, &bz)) {
            continue;
        }
        if (twoStates && !TwoStates_CanControlBuilding(id, bx, bz, owner)) continue;
        const unsigned long long bp = reinterpret_cast<unsigned long long>(b);
        unsigned long long origSrc = 0ULL;
        if (SourceSlots_ReadFirstSlot(bp, &origSrc)) {
            if (outFarmPtr) *outFarmPtr = bp;
            if (outOrigSrc) *outOrigSrc = origSrc;
            return true;
        }
    }
    return false;
}

static void SubmitFarmFieldsCleanup(bool isHost, bool isPrimaryClient)
{
    const bool isSlotSubmitter = (s_farm.slotOwner == 2) ? isPrimaryClient : isHost;
    const bool isStopSubmitter = (s_farm.stopOwner == 2) ? isPrimaryClient : isHost;

    if (isSlotSubmitter && s_farm.slotSubmitted && s_farm.slotBldPtr != 0ULL) {
        (void)SourceSlots_SubmitSmokeRestoreFirstSlot(s_farm.slotBldPtr, s_farm.slotOrigSrc);
    }
    unsigned stopIdx = 0u;
    if (isStopSubmitter && s_farm.stopSubmitted && s_farm.vehPtr != 0ULL && s_farm.stopFieldPtr != 0ULL &&
        VerifyVehicleStopPointsToField(s_farm.vehPtr, s_farm.stopFieldPtr, &stopIdx)) {
        const unsigned long long delArgs[7] = {
            s_farm.vehPtr, static_cast<unsigned long long>(stopIdx), 0ULL, 0ULL, 0ULL, 0ULL, 0ULL
        };
        unsigned char msgBuf[256] = {};
        size_t msgSize = 0;
        if (GameCalls_CaptureMsgForTest(0x818D5Du, delArgs, msgBuf, sizeof(msgBuf), &msgSize) &&
            msgSize > 0 && msgSize <= sizeof(msgBuf)) {
            Commands_Submit(LS_CMD_GAME_CALL, msgBuf, msgSize);
        }
    }
    if (isHost) {
        if (s_farm.gotHostBig) SubmitDemolishBuilding(s_farm.hostBigOut, BLD_CAT_FARM_FIELD, true);
        if (s_farm.gotHostSmall) SubmitDemolishBuilding(s_farm.hostSmallOut, BLD_CAT_FARM_FIELD, true);
        const float portMid[3] = {
            s_farm.hostSmallCand[0] + 52.0f, s_farm.hostSmallCand[1], s_farm.hostSmallCand[2]
        };
        RoadSyncRoadLink linkA = {}, linkB = {};
        if (RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, s_farm.hostRoadMid, 24.0f, &linkA, nullptr, nullptr)) {
            (void)SubmitDemolishSegment(ROAD_SYNC_CATEGORY_ROAD, linkA, false);
        }
        if (RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, portMid, 16.0f, &linkB, nullptr, nullptr) &&
            (fabsf(linkB.edgeA[0] - linkA.edgeA[0]) > 1.0f || fabsf(linkB.edgeA[2] - linkA.edgeA[2]) > 1.0f ||
             fabsf(linkB.edgeB[0] - linkA.edgeB[0]) > 1.0f || fabsf(linkB.edgeB[2] - linkA.edgeB[2]) > 1.0f)) {
            (void)SubmitDemolishSegment(ROAD_SYNC_CATEGORY_ROAD, linkB, false);
        }
    } else if (isPrimaryClient && s_farm.gotCliSmall) {
        SubmitDemolishBuilding(s_farm.cliSmallOut, BLD_CAT_FARM_FIELD, true);
    }
}

static void FarmFieldsPhase0Init(const SmokeWorldScenarios* s, bool isHost, bool twoStates,
                                 unsigned long long startTick, unsigned long long tick, const char* role)
{
    if (tick < startTick) return;
    static const char* const kBigNames[] = { "field_big" };
    static const char* const kSmallNames[] = { "field_small" };
    const bool haveBig = SmokeProbe_FindBuildingTypeInMenu(kBigNames, 1, 0xFFFFFFFFu, s_farm.bigType, sizeof(s_farm.bigType)) &&
                         _stricmp(s_farm.bigType, "field_big") == 0;
    const bool haveSmall = SmokeProbe_FindBuildingTypeInMenu(kSmallNames, 1, 0xFFFFFFFFu, s_farm.smallType, sizeof(s_farm.smallType)) &&
                           _stricmp(s_farm.smallType, "field_small") == 0;
    const bool siteBig = haveBig && SearchFarmCandidateGrid(1, true, false, nullptr, 0.0f, nullptr, 0.0f,
                                                            s_farm.hostBigCand, nullptr, nullptr, nullptr);
    const bool siteSmall = haveSmall && siteBig &&
        SearchFarmCandidateGrid(1, false, true, s_farm.hostBigCand, 250.0f, nullptr, 0.0f,
                                s_farm.hostSmallCand, s_farm.hostRoadA, s_farm.hostRoadMid, s_farm.hostRoadB);
    const int cliOwner = twoStates ? 2 : 1;
    const bool siteCli = haveSmall && siteSmall &&
        SearchFarmCandidateGrid(cliOwner, false, false, s_farm.hostBigCand, 250.0f, s_farm.hostSmallCand, 140.0f,
                                s_farm.cliSmallCand, nullptr, nullptr, nullptr);
    if (!haveBig || !haveSmall || !siteBig || !siteSmall || !siteCli) {
        s_farm.phase = 6;
        LogWorldAct(s->generation, tick, "FARM_FIELDS_PLACE_ASSIGN_DEMOLISH", role, "FAILED", "no_field_type_or_site");
        return;
    }
    PlacementCollision_ResetShortlistFastPathStatsForTest();
    s_farm.roadsBeforeBig = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
    if (isHost) {
        SubmitPlaceBuilding(s_farm.bigType, s_farm.hostBigCand, true, BUILD_PLACE_PICK_NO_AUTOCONN, 0);
    }
    s_farm.waitTick = tick + 14ULL;
    s_farm.phase = 1;
    char det[128] = {};
    _snprintf_s(det, sizeof(det), _TRUNCATE, "big=%s,small=%s,cliOwner=%d", s_farm.bigType, s_farm.smallType, cliOwner);
    LogWorldAct(s->generation, tick, "FARM_FIELDS_PLACE_ASSIGN_DEMOLISH", role, "SUBMITTED", det);
}

static void FarmFieldsPhase1WaitBig(const SmokeWorldScenarios* s, bool isHost, bool isPrimaryClient,
                                    unsigned long long tick, const char* role)
{
    s_farm.gotHostBig = SmokeProbe_FindNewestBuildingNear(s_farm.hostBigCand, 32.0f,
                                                          s_farm.hostBigOut, &s_farm.hostBigCat);
    if (!s_farm.gotHostBig) {
        if (tick >= s_farm.waitTick) {
            s_farm.phase = 6;
            LogWorldAct(s->generation, tick, "FARM_FIELDS_PLACE_ASSIGN_DEMOLISH", role, "FAILED", "field_big_timeout");
        }
        return;
    }
    s_farm.dRoadBig = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD) - s_farm.roadsBeforeBig;
    PlacementCollision_GetShortlistFastPathStatsForTest(&s_farm.fastEmptySkips,
                                                        &s_farm.fastShortlistHits,
                                                        &s_farm.fastFullFallbacks);
    if (isHost) {
        SubmitStraightSegment(ROAD_SYNC_CATEGORY_ROAD, s_farm.hostRoadA, s_farm.hostRoadB, 0, 0, nullptr);
    } else if (isPrimaryClient) {
        s_farm.submitMs = GetTickCount64();
        SubmitPlaceBuilding(s_farm.smallType, s_farm.cliSmallCand, true, BUILD_PLACE_PICK_NO_AUTOCONN, 0);
    }
    s_farm.waitTick = tick + 14ULL;
    s_farm.phase = 2;
}

static void FarmFieldsPhase2WaitRoadCli(const SmokeWorldScenarios* s, bool isHost, bool isPrimaryClient,
                                        unsigned long long tick, const char* role)
{
    RoadSyncRoadLink roadLink = {};
    s_farm.gotRoadStub = RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, s_farm.hostRoadMid,
                                                          24.0f, &roadLink, nullptr, nullptr);
    s_farm.gotCliSmall = SmokeProbe_FindNewestBuildingNear(s_farm.cliSmallCand, 28.0f,
                                                           s_farm.cliSmallOut, &s_farm.cliSmallCat);
    if (!s_farm.gotRoadStub || !s_farm.gotCliSmall) {
        if (tick >= s_farm.waitTick) {
            SubmitFarmFieldsCleanup(isHost, isPrimaryClient);
            s_farm.phase = 6;
            LogWorldAct(s->generation, tick, "FARM_FIELDS_PLACE_ASSIGN_DEMOLISH", role, "FAILED",
                        !s_farm.gotRoadStub ? "road_stub_timeout" : "cli_field_small_timeout");
        }
        return;
    }
    s_farm.roadsBeforeSmall = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
    if (isHost) {
        SubmitPlaceBuilding(s_farm.smallType, s_farm.hostSmallCand, true, 0, 0);
    }
    s_farm.waitTick = tick + 14ULL;
    s_farm.phase = 3;
}

static void FarmFieldsPhase3VerifyAndAssign(const SmokeWorldScenarios* s, bool isHost, bool isPrimaryClient,
                                            bool twoStates, unsigned long long tick, const char* role)
{
    s_farm.gotHostSmall = SmokeProbe_FindNewestBuildingNear(s_farm.hostSmallCand, 28.0f,
                                                            s_farm.hostSmallOut, &s_farm.hostSmallCat);
    if (!s_farm.gotHostSmall) {
        if (tick >= s_farm.waitTick) {
            SubmitFarmFieldsCleanup(isHost, isPrimaryClient);
            s_farm.phase = 6;
            LogWorldAct(s->generation, tick, "FARM_FIELDS_PLACE_ASSIGN_DEMOLISH", role, "FAILED", "host_field_small_timeout");
        }
        return;
    }
    s_farm.dRoadSmall = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD) - s_farm.roadsBeforeSmall;
    int hostBigId = -1, hostSmallId = -1, cliSmallId = -1;
    const bool dualBig = VerifyFarmFieldDualVector(s_farm.hostBigOut, &s_farm.hostBigPtr, &hostBigId);
    const bool dualSmall = VerifyFarmFieldDualVector(s_farm.hostSmallOut, &s_farm.hostSmallPtr, &hostSmallId);
    const bool dualCli = VerifyFarmFieldDualVector(s_farm.cliSmallOut, &s_farm.cliSmallPtr, &cliSmallId);
    s_farm.dualVecOk = dualBig && dualSmall && dualCli;

    s_farm.twoStatesOwnOk = true;
    if (twoStates) {
        const int ownBig = TwoStates_GetBuildingOwner(hostBigId, s_farm.hostBigOut[0], s_farm.hostBigOut[2]);
        const int ownSmall = TwoStates_GetBuildingOwner(hostSmallId, s_farm.hostSmallOut[0], s_farm.hostSmallOut[2]);
        const int ownCli = TwoStates_GetBuildingOwner(cliSmallId, s_farm.cliSmallOut[0], s_farm.cliSmallOut[2]);
        const bool hostBlockedOnEast = !TwoStates_CanControlBuilding(cliSmallId, s_farm.cliSmallOut[0], s_farm.cliSmallOut[2], 1);
        const bool cliBlockedOnWest = !TwoStates_CanControlBuilding(hostSmallId, s_farm.hostSmallOut[0], s_farm.hostSmallOut[2], 2);
        s_farm.twoStatesOwnOk = (ownBig == 1) && (ownSmall == 1) && (ownCli == 2) &&
                                hostBlockedOnEast && cliBlockedOnWest;
    }

    s_farm.stopOwner = 1;
    s_farm.stopFieldPtr = s_farm.hostSmallPtr;
    bool haveVeh = FindSmokeRoadVehicleForFieldStop(1, &s_farm.vehPtr, &s_farm.vehId, &s_farm.stopsBefore);
    if (!haveVeh && twoStates && s_farm.cliSmallPtr != 0ULL) {
        haveVeh = FindSmokeRoadVehicleForFieldStop(2, &s_farm.vehPtr, &s_farm.vehId, &s_farm.stopsBefore);
        if (haveVeh) {
            s_farm.stopOwner = 2;
            s_farm.stopFieldPtr = s_farm.cliSmallPtr;
        }
    }
    s_farm.slotOwner = 1;
    s_farm.slotFieldPtr = s_farm.hostSmallPtr;
    bool haveFarmSlot = FindOwnedFarmWithSourceSlots(1, &s_farm.slotBldPtr, &s_farm.slotOrigSrc);
    if (!haveFarmSlot && twoStates && s_farm.cliSmallPtr != 0ULL) {
        haveFarmSlot = FindOwnedFarmWithSourceSlots(2, &s_farm.slotBldPtr, &s_farm.slotOrigSrc);
        if (haveFarmSlot) {
            s_farm.slotOwner = 2;
            s_farm.slotFieldPtr = s_farm.cliSmallPtr;
        }
    }

    const bool isStopSubmitter = (s_farm.stopOwner == 2) ? isPrimaryClient : isHost;
    const bool isSlotSubmitter = (s_farm.slotOwner == 2) ? isPrimaryClient : isHost;
    if (isStopSubmitter) {
        if (haveVeh && s_farm.stopFieldPtr != 0ULL) {
            s_farm.stopSubmitted = RouteTools_SubmitSmokeAddVehicleStop(s_farm.vehPtr, s_farm.stopFieldPtr, -1);
        }
    } else {
        s_farm.stopSubmitted = haveVeh && (s_farm.stopFieldPtr != 0ULL);
    }
    if (isSlotSubmitter) {
        if (haveFarmSlot && s_farm.slotFieldPtr != 0ULL) {
            s_farm.slotSubmitted = SourceSlots_SubmitSmokeRestoreFirstSlot(s_farm.slotBldPtr, s_farm.slotFieldPtr);
        }
    } else {
        s_farm.slotSubmitted = haveFarmSlot && (s_farm.slotFieldPtr != 0ULL);
    }
    s_farm.waitTick = tick + 10ULL;
    s_farm.phase = 4;
}

static void FarmFieldsPhase4VerifyAndCleanup(bool isHost, bool isPrimaryClient, unsigned long long tick)
{
    if (s_farm.cleanupSubmitted) return;
    bool stopReady = !s_farm.stopSubmitted;
    if (s_farm.stopSubmitted && s_farm.vehPtr != 0ULL && s_farm.stopFieldPtr != 0ULL) {
        unsigned curStops = 0u;
        stopReady = SmokeProbe_ReadVehicleStopCount(s_farm.vehPtr, &curStops) &&
                    curStops > s_farm.stopsBefore &&
                    VerifyVehicleStopPointsToField(s_farm.vehPtr, s_farm.stopFieldPtr, nullptr);
    }
    bool slotReady = !s_farm.slotSubmitted;
    if (s_farm.slotSubmitted && s_farm.slotBldPtr != 0ULL && s_farm.slotFieldPtr != 0ULL) {
        unsigned long long curSrc = 0ULL;
        slotReady = SourceSlots_ReadFirstSlot(s_farm.slotBldPtr, &curSrc) && (curSrc == s_farm.slotFieldPtr);
    }
    if ((!stopReady || !slotReady) && tick < s_farm.waitTick) return;
    s_farm.stopVerified = stopReady;
    s_farm.slotVerified = slotReady;
    s_farm.cleanupSubmitted = true;
    SubmitFarmFieldsCleanup(isHost, isPrimaryClient);
    s_farm.waitTick = tick + 12ULL;
    s_farm.phase = 5;
}

static void FarmFieldsPhase5Finalize(const SmokeWorldScenarios* s, bool isPrimaryClient,
                                     unsigned long long tick, const char* role)
{
    const bool goneBig = !IsFarmFieldStillInEitherVector(s_farm.hostBigOut);
    const bool goneSmall = !IsFarmFieldStillInEitherVector(s_farm.hostSmallOut);
    const bool goneCli = !IsFarmFieldStillInEitherVector(s_farm.cliSmallOut);
    const bool allGone = goneBig && goneSmall && goneCli;
    if (!allGone && tick < s_farm.waitTick) return;

    const bool fastPathOk = (s_farm.fastFullFallbacks == 0ULL) &&
                            ((s_farm.fastShortlistHits + s_farm.fastEmptySkips) > 0ULL);
    const bool autoConnOk = (s_farm.dRoadBig == 0) && (s_farm.dRoadSmall >= 1);
    const bool assignOk = (s_farm.stopSubmitted || s_farm.slotSubmitted) &&
                          s_farm.stopVerified && s_farm.slotVerified;
    const bool ok = fastPathOk && autoConnOk && s_farm.dualVecOk && s_farm.twoStatesOwnOk && assignOk && allGone;

    DiagLog_Printf("SMOKE",
                   "[SMOKE_FARM_FIELDS] role=%s dRoadBig=%d dRoadSmall=%d fastHit=%llu fastSkip=%llu fastFb=%llu "
                   "dual=%d tsOwn=%d stop=%d/%d slot=%d/%d gone=%d/%d/%d ok=%d",
                   role, s_farm.dRoadBig, s_farm.dRoadSmall,
                   s_farm.fastShortlistHits, s_farm.fastEmptySkips, s_farm.fastFullFallbacks,
                   s_farm.dualVecOk ? 1 : 0, s_farm.twoStatesOwnOk ? 1 : 0,
                   s_farm.stopSubmitted ? 1 : 0, s_farm.stopVerified ? 1 : 0,
                   s_farm.slotSubmitted ? 1 : 0, s_farm.slotVerified ? 1 : 0,
                   goneBig ? 1 : 0, goneSmall ? 1 : 0, goneCli ? 1 : 0, ok ? 1 : 0);
    if (isPrimaryClient && ok && s_farm.submitMs > 0ULL) {
        SmokeProbe_EmitClientLatency("FARM_FIELDS_PLACE_ASSIGN_DEMOLISH", "CLIENT", s_farm.submitMs);
    }
    s_farm.phase = 6;
    char det[160] = {};
    _snprintf_s(det, sizeof(det), _TRUNCATE,
                "dRoadBig=%d,dRoadSmall=%d,fastFb=%llu,dual=%d,tsOwn=%d,stop=%d/%d,gone=%d",
                s_farm.dRoadBig, s_farm.dRoadSmall, s_farm.fastFullFallbacks,
                s_farm.dualVecOk ? 1 : 0, s_farm.twoStatesOwnOk ? 1 : 0,
                s_farm.stopSubmitted ? 1 : 0, s_farm.stopVerified ? 1 : 0, allGone ? 1 : 0);
    LogWorldAct(s->generation, tick, "FARM_FIELDS_PLACE_ASSIGN_DEMOLISH", role, ok ? "VERIFIED" : "FAILED", det);
}

void SmokeWorld_TickFarmFieldsEndToEnd(SmokeWorldScenarios* s, bool isHost, bool twoStates,
                                       unsigned long long startTick, unsigned long long tick)
{
    if (!s || !s_worldExeBase || startTick == 0ULL || s_farm.phase >= 6) return;
    const bool isPrimaryClient = !isHost && IsPrimarySmokeClientInstance();
    const char* role = isHost ? "HOST" : "CLIENT";
    switch (s_farm.phase) {
    case 0: FarmFieldsPhase0Init(s, isHost, twoStates, startTick, tick, role); break;
    case 1: FarmFieldsPhase1WaitBig(s, isHost, isPrimaryClient, tick, role); break;
    case 2: FarmFieldsPhase2WaitRoadCli(s, isHost, isPrimaryClient, tick, role); break;
    case 3: FarmFieldsPhase3VerifyAndAssign(s, isHost, isPrimaryClient, twoStates, tick, role); break;
    case 4: FarmFieldsPhase4VerifyAndCleanup(isHost, isPrimaryClient, tick); break;
    case 5: FarmFieldsPhase5Finalize(s, isPrimaryClient, tick, role); break;
    default: break;
    }
}

static bool FindOwnedDistributionOfficeAndTarget(int owner, bool requireCompletedDo,
                                                 unsigned long long* outDoPtr, int* outDoId,
                                                 unsigned long long* outTargetPtr, int* outTargetId)
{
    if (!s_worldExeBase || !outDoPtr || !outDoId || !outTargetPtr || !outTargetId) return false;
    uintptr_t beg = 0, end = 0;
    if (!SafeReadPod(s_worldExeBase + VEC_BUILDINGS_BEGIN_RVA, &beg) ||
        !SafeReadPod(s_worldExeBase + VEC_BUILDINGS_END_RVA, &end) ||
        !IsPointerLikeX64(beg) || end <= beg || ((end - beg) % sizeof(uintptr_t)) != 0u) {
        return false;
    }
    const size_t count = static_cast<size_t>((end - beg) / sizeof(uintptr_t));
    if (count > 65536u) return false;
    unsigned long long foundDo = 0ULL;
    int foundDoId = -1;
    for (size_t i = 0; i < count; ++i) {
        uintptr_t bp = 0;
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + i * sizeof(uintptr_t)), &bp) ||
            !IsPointerLikeX64(bp)) {
            continue;
        }
        uintptr_t tp = 0;
        int cat = -1, id = -1;
        float pos[3] = {};
        float prog = 0.0f;
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(bp + BLD_TYPE_OFFSET), &tp) ||
            !IsPointerLikeX64(tp) ||
            !SafeReadPod(reinterpret_cast<const int*>(tp + BLD_TYPE_CATEGORY_OFFSET), &cat) ||
            cat != BLD_CAT_DISTRIBUTION_OFFICE ||
            !SafeReadPod(reinterpret_cast<const int*>(bp), &id) ||
            !SafeMemcpyPod(pos, reinterpret_cast<const void*>(bp + OBJ_POS_OFFSET), sizeof(pos)) ||
            !SafeReadPod(reinterpret_cast<const float*>(bp + BLD_PROGRESS_OFFSET), &prog) ||
            (requireCompletedDo && prog < 0.99f)) {
            continue;
        }
        if (TwoStates_IsActive() && TwoStates_GetBuildingOwner(id, pos[0], pos[2]) != owner) continue;
        foundDo = static_cast<unsigned long long>(bp);
        foundDoId = id;
        break;
    }
    if (!foundDo) return false;
    for (size_t i = 0; i < count; ++i) {
        uintptr_t bp = 0;
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + i * sizeof(uintptr_t)), &bp) ||
            !IsPointerLikeX64(bp) || static_cast<unsigned long long>(bp) == foundDo) {
            continue;
        }
        int id = -1;
        float pos[3] = {};
        float prog = 0.0f;
        if (!SafeReadPod(reinterpret_cast<const int*>(bp), &id) ||
            !SafeMemcpyPod(pos, reinterpret_cast<const void*>(bp + OBJ_POS_OFFSET), sizeof(pos)) ||
            !SafeReadPod(reinterpret_cast<const float*>(bp + BLD_PROGRESS_OFFSET), &prog) ||
            prog < 0.99f) {
            continue;
        }
        if (TwoStates_IsActive() && TwoStates_GetBuildingOwner(id, pos[0], pos[2]) != owner) continue;
        unsigned char existingFlag = 0u;
        unsigned existingVec0 = 0u;
        if (CargoSettings_ReadSmokeHalfState(1, foundDo, static_cast<unsigned long long>(bp), 0u,
                                             &existingFlag, &existingVec0)) {
            continue;
        }
        *outDoPtr = foundDo;
        *outDoId = foundDoId;
        *outTargetPtr = static_cast<unsigned long long>(bp);
        *outTargetId = id;
        return true;
    }
    return false;
}

struct SmokeRoadVehProbeInfo {
    const BYTE* veh;
    unsigned vehId;
    bool hasSeg;
    bool hasBay;
    bool inTransit;
};

static bool ReadRoadVehProbeCandidate(const BYTE* v, int idx, int wantOwner, SmokeRoadVehProbeInfo* out)
{
    if (!v || !out) return false;
    if (wantOwner != 0 && TwoStates_IsActive() && TwoStates_GetVehicleOwner(idx, v) != wantOwner) {
        return false;
    }
    uintptr_t vType = 0, curBld = 0, bayBld = 0, activeSeg = 0;
    int vCat = -1;
    unsigned vId = 0u;
    uint8_t roadFlag = 0u, bayWait = 0u, bayArr = 0u;
    if (!SafeReadPod(v + VEH_TYPE_PTR_OFFSET, &vType) || !IsPointerLikeX64(vType) ||
        !SafeReadPod(reinterpret_cast<const int*>(vType + VEH_TYPE_CATEGORY_OFFSET), &vCat) ||
        !SafeReadPod(v + VEH_ID_OFFSET, &vId) ||
        !SafeReadPod(v + VEH_IS_RAIL_FLAG_OFFSET, &roadFlag) ||
        !SafeReadPod(v + VEH_CUR_BLD_OFFSET, &curBld) ||
        !SafeReadPod(v + VEH_BAY_TARGET_BLD_OFFSET, &bayBld) ||
        !SafeReadPod(v + VEH_ACTIVE_NET_SEG_OFFSET, &activeSeg) ||
        !SafeReadPod(v + VEH_BAY_WAITING_FLAG_OFFSET, &bayWait) ||
        !SafeReadPod(v + VEH_BAY_ARRIVED_FLAG_OFFSET, &bayArr)) {
        return false;
    }
    const bool isRoad = (roadFlag != 0u) || (vCat < 3 || vCat > 9);
    if (!isRoad) return false;
    out->veh = v;
    out->vehId = vId;
    out->hasSeg = IsPointerLikeX64(activeSeg);
    out->hasBay = IsPointerLikeX64(bayBld);
    out->inTransit = (curBld == 0u) && !(out->hasBay && (bayWait != 0u || bayArr != 0u));
    return true;
}

static bool MatchesRoadVehProbePass(int pass, const SmokeRoadVehProbeInfo& info)
{
    if (pass == 0) return info.inTransit && info.hasSeg && info.hasBay;
    if (pass <= 2) return info.inTransit && info.hasSeg;
    if (pass == 3) return info.inTransit;
    return !info.hasBay;
}

static bool ProbeInTransitRoadVehicleActiveSeg(int preferredOwner, bool twoStates)
{
    if (!s_worldExeBase) return false;
    uintptr_t beg = 0, end = 0;
    if (!SafeReadPod(s_worldExeBase + WORLD_RVA + WORLD_VEHICLES_OFFSET, &beg) ||
        !SafeReadPod(s_worldExeBase + WORLD_RVA + WORLD_VEHICLES_OFFSET + 8u, &end) ||
        !IsPointerLikeX64(beg) || end <= beg || ((end - beg) % sizeof(uintptr_t)) != 0u) {
        return false;
    }
    const size_t count = static_cast<size_t>((end - beg) / sizeof(uintptr_t));
    if (count > 65536u) return false;
    for (int pass = 0; pass < 5; ++pass) {
        const int wantOwner = (pass <= 1) ? preferredOwner
                            : ((pass == 2 && twoStates) ? (preferredOwner == 1 ? 2 : 1) : 0);
        for (size_t i = 0; i < count; ++i) {
            uintptr_t vp = 0;
            if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + i * sizeof(uintptr_t)), &vp) ||
                !IsPointerLikeX64(vp)) {
                continue;
            }
            SmokeRoadVehProbeInfo info = {};
            if (!ReadRoadVehProbeCandidate(reinterpret_cast<const BYTE*>(vp), static_cast<int>(i),
                                           wantOwner, &info) ||
                !MatchesRoadVehProbePass(pass, info)) {
                continue;
            }
            s_doRoad.roadVehFound = true;
            s_doRoad.roadVehId = info.vehId;
            s_doRoad.roadVehActiveSegNonNull = info.hasSeg;
            s_doRoad.roadVehNotBayDocked = !VehicleSoftSync_IsVehicleActivelyBayDockedForTest(info.veh, false);
            return true;
        }
    }
    return false;
}

static bool DoRoadBeginLinkEdit(bool isHost, bool isPrimaryClient, unsigned long long tick)
{
    const bool isSubmitter = (s_doRoad.doOwner == 2) ? isPrimaryClient : isHost;
    if (isSubmitter) {
        if (isPrimaryClient) s_doRoad.submitMs = GetTickCount64();
        if (!CargoSettings_SubmitSmokeBuildingLink(s_doRoad.doPtr, s_doRoad.targetPtr, true, true, true)) {
            return false;
        }
    }
    s_doRoad.linkSubmitted = true;
    s_doRoad.waitTick = tick + 16ULL;
    s_doRoad.phase = 2;
    return true;
}

static void DoRoadPhase0Init(const SmokeWorldScenarios* s, bool isHost, bool isPrimaryClient,
                             bool twoStates, unsigned long long startTick, unsigned long long tick,
                             const char* role)
{
    if (tick < startTick) return;
    (void)ProbeInTransitRoadVehicleActiveSeg(1, twoStates);
    s_doRoad.doOwner = 1;
    bool haveDo = FindOwnedDistributionOfficeAndTarget(1, true, &s_doRoad.doPtr, &s_doRoad.doId,
                                                       &s_doRoad.targetPtr, &s_doRoad.targetId);
    if (!haveDo && twoStates) {
        haveDo = FindOwnedDistributionOfficeAndTarget(2, true, &s_doRoad.doPtr, &s_doRoad.doId,
                                                      &s_doRoad.targetPtr, &s_doRoad.targetId);
        if (haveDo) s_doRoad.doOwner = 2;
    }
    if (haveDo) {
        if (!DoRoadBeginLinkEdit(isHost, isPrimaryClient, tick)) {
            s_doRoad.phase = 5;
            LogWorldAct(s->generation, tick, "DO_DEBOUNCE_AND_INTRANSIT_ROAD_HEAL", role, "FAILED",
                        "submit_do_link_failed");
            return;
        }
        char det[128] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "existing_do=%d,target=%d,owner=%d",
                    s_doRoad.doId, s_doRoad.targetId, s_doRoad.doOwner);
        LogWorldAct(s->generation, tick, "DO_DEBOUNCE_AND_INTRANSIT_ROAD_HEAL", role, "SUBMITTED", det);
        return;
    }
    // Fallback when map has no pre-existing DO: place a temporary DO on owner=1 and demolish cleanly.
    static const char* const kDoNames[] = {
        "distribution_office_small", "distribution_office", "distribution_office_medium"
    };
    float sites[4][3] = {};
    float dir[3] = {};
    const bool haveType = SmokeProbe_FindBuildingTypeInMenu(kDoNames, 3, BLD_CAT_DISTRIBUTION_OFFICE,
                                                            s_doRoad.doType, sizeof(s_doRoad.doType));
    const int nSites = haveType ? SmokeProbe_FindClearBuildSites(1, false, 64.0f, sites, dir, 4) : 0;
    if (!haveType || nSites <= 0) {
        s_doRoad.phase = 5;
        LogWorldAct(s->generation, tick, "DO_DEBOUNCE_AND_INTRANSIT_ROAD_HEAL", role, "FAILED",
                    "no_do_type_or_site");
        return;
    }
    memcpy(s_doRoad.doCand, sites[0], sizeof(s_doRoad.doCand));
    s_doRoad.placedTempDo = true;
    s_doRoad.doOwner = 1;
    if (isHost) {
        SubmitPlaceBuilding(s_doRoad.doType, s_doRoad.doCand, true, BUILD_PLACE_PICK_NO_AUTOCONN, 0);
    }
    s_doRoad.waitTick = tick + 14ULL;
    s_doRoad.phase = 1;
    char det[128] = {};
    _snprintf_s(det, sizeof(det), _TRUNCATE, "temp_do=%s", s_doRoad.doType);
    LogWorldAct(s->generation, tick, "DO_DEBOUNCE_AND_INTRANSIT_ROAD_HEAL", role, "SUBMITTED", det);
}

static void DoRoadPhase1WaitTempDo(const SmokeWorldScenarios* s, bool isHost, bool isPrimaryClient,
                                   bool twoStates, unsigned long long tick, const char* role)
{
    int cat = -1;
    const bool nearFound = SmokeProbe_FindNewestBuildingNear(s_doRoad.doCand, 32.0f, s_doRoad.doPos, &cat);
    const bool ready = nearFound &&
        FindOwnedDistributionOfficeAndTarget(1, false, &s_doRoad.doPtr, &s_doRoad.doId,
                                             &s_doRoad.targetPtr, &s_doRoad.targetId);
    if (!ready) {
        if (tick >= s_doRoad.waitTick) {
            if (nearFound && isHost && s_doRoad.placedTempDo) {
                SubmitDemolishBuilding(s_doRoad.doPos, BLD_CAT_DISTRIBUTION_OFFICE, true);
            }
            s_doRoad.phase = 5;
            LogWorldAct(s->generation, tick, "DO_DEBOUNCE_AND_INTRANSIT_ROAD_HEAL", role, "FAILED",
                        nearFound ? "temp_do_not_in_bld_vec" : "temp_do_timeout");
        }
        return;
    }
    (void)ProbeInTransitRoadVehicleActiveSeg(1, twoStates);
    if (!DoRoadBeginLinkEdit(isHost, isPrimaryClient, tick)) {
        if (isHost && s_doRoad.placedTempDo) {
            SubmitDemolishBuilding(s_doRoad.doPos, BLD_CAT_DISTRIBUTION_OFFICE, true);
        }
        s_doRoad.phase = 5;
        LogWorldAct(s->generation, tick, "DO_DEBOUNCE_AND_INTRANSIT_ROAD_HEAL", role, "FAILED",
                    "temp_do_link_submit_failed");
    }
}

static void DoRoadPhase2WaitDebounce(const SmokeWorldScenarios* s, bool isHost, bool isPrimaryClient,
                                     bool twoStates, unsigned long long tick, const char* role)
{
    if (!s_doRoad.roadVehFound || !s_doRoad.roadVehActiveSegNonNull) {
        (void)ProbeInTransitRoadVehicleActiveSeg(s_doRoad.doOwner, twoStates);
    }
    unsigned char flag = 0u;
    unsigned vec0 = 0u;
    const bool linked = CargoSettings_ReadSmokeHalfState(1, s_doRoad.doPtr, s_doRoad.targetPtr, 0u,
                                                         &flag, &vec0) &&
                        flag == 1u && vec0 > 0u;
    if (!linked) {
        if (tick >= s_doRoad.waitTick) {
            if (isHost && s_doRoad.placedTempDo) {
                SubmitDemolishBuilding(s_doRoad.doPos, BLD_CAT_DISTRIBUTION_OFFICE, true);
            }
            s_doRoad.phase = 5;
            LogWorldAct(s->generation, tick, "DO_DEBOUNCE_AND_INTRANSIT_ROAD_HEAL", role, "FAILED",
                        "do_link_timeout");
        }
        return;
    }
    unsigned char rb = 0u;
    float deb = 0.0f;
    const bool readOk = SafeReadPod(reinterpret_cast<const unsigned char*>(s_doRoad.doPtr + BLD_DO_REBUILD_FLAG_OFFSET), &rb) &&
                        SafeReadPod(reinterpret_cast<const float*>(s_doRoad.doPtr + BLD_DO_DEBOUNCE_TIMER_OFFSET), &deb);
    s_doRoad.rebuildAfter = rb;
    s_doRoad.debounceAfter = deb;
    s_doRoad.debounceVerified = readOk && (rb == 1u) && (deb > 0.1f) && (deb <= 3.01f);

    const bool isSubmitter = (s_doRoad.doOwner == 2) ? isPrimaryClient : isHost;
    if (isSubmitter) {
        (void)SmokeCapture_SubmitRemoveBuildingLink(s_doRoad.doPtr, s_doRoad.targetPtr);
    }
    s_doRoad.waitTick = tick + 14ULL;
    s_doRoad.phase = 3;
}

static void DoRoadPhase3WaitUnlink(const SmokeWorldScenarios* s, bool isHost, bool isPrimaryClient,
                                   bool twoStates, unsigned long long tick, const char* role)
{
    if (!s_doRoad.roadVehFound || !s_doRoad.roadVehActiveSegNonNull) {
        (void)ProbeInTransitRoadVehicleActiveSeg(s_doRoad.doOwner, twoStates);
    }
    unsigned char flag = 0u;
    unsigned vec0 = 0u;
    const bool stillLinked = CargoSettings_ReadSmokeHalfState(1, s_doRoad.doPtr, s_doRoad.targetPtr, 0u,
                                                              &flag, &vec0);
    if (stillLinked && tick < s_doRoad.waitTick) return;
    if (s_doRoad.placedTempDo) {
        if (isHost) {
            SubmitDemolishBuilding(s_doRoad.doPos, BLD_CAT_DISTRIBUTION_OFFICE, true);
        }
        s_doRoad.waitTick = tick + 12ULL;
        s_doRoad.phase = 4;
        return;
    }
    const bool unlinked = !stillLinked;
    const bool roadOk = s_doRoad.roadVehFound && s_doRoad.roadVehNotBayDocked;
    const bool ok = s_doRoad.debounceVerified && unlinked && roadOk;
    DiagLog_Printf("SMOKE",
                   "[SMOKE_DO_ROAD_HEAL] role=%s doId=%d rb=%u deb=%.2f unlinked=%d vehId=%u seg798=%d notDocked=%d tempDo=0 ok=%d",
                   role, s_doRoad.doId, static_cast<unsigned>(s_doRoad.rebuildAfter), s_doRoad.debounceAfter,
                   unlinked ? 1 : 0, s_doRoad.roadVehId, s_doRoad.roadVehActiveSegNonNull ? 1 : 0,
                   s_doRoad.roadVehNotBayDocked ? 1 : 0, ok ? 1 : 0);
    if (isPrimaryClient && ok && s_doRoad.submitMs > 0ULL) {
        SmokeProbe_EmitClientLatency("DO_DEBOUNCE_AND_INTRANSIT_ROAD_HEAL", "CLIENT", s_doRoad.submitMs);
    }
    s_doRoad.phase = 5;
    char det[160] = {};
    _snprintf_s(det, sizeof(det), _TRUNCATE,
                "rb=%u,deb=%.2f,unlinked=%d,veh=%u,seg798=%d,notDocked=%d",
                static_cast<unsigned>(s_doRoad.rebuildAfter), s_doRoad.debounceAfter,
                unlinked ? 1 : 0, s_doRoad.roadVehId, s_doRoad.roadVehActiveSegNonNull ? 1 : 0,
                s_doRoad.roadVehNotBayDocked ? 1 : 0);
    LogWorldAct(s->generation, tick, "DO_DEBOUNCE_AND_INTRANSIT_ROAD_HEAL", role, ok ? "VERIFIED" : "FAILED", det);
}

static void DoRoadPhase4WaitTempDemol(const SmokeWorldScenarios* s, bool isPrimaryClient,
                                      bool twoStates, unsigned long long tick, const char* role)
{
    if (!s_doRoad.roadVehFound || !s_doRoad.roadVehActiveSegNonNull) {
        (void)ProbeInTransitRoadVehicleActiveSeg(s_doRoad.doOwner, twoStates);
    }
    float dummyPos[3] = {};
    int dummyCat = -1;
    const bool gone = !SmokeProbe_FindNewestBuildingNear(s_doRoad.doPos, 16.0f, dummyPos, &dummyCat);
    uint8_t collapseActive = 0u;
    if (!gone && s_doRoad.doPtr != 0ULL &&
        SmokeProbe_IsObjectPtrLiveWithId(s_worldExeBase, VEC_BUILDINGS_BEGIN_RVA, 0u,
                                         s_doRoad.doPtr, s_doRoad.doId)) {
        (void)SafeReadPod(reinterpret_cast<const uint8_t*>(s_doRoad.doPtr + BLD_COLLAPSE_ACTIVE_OFFSET),
                          &collapseActive);
    }
    if (!gone && tick < s_doRoad.waitTick) return;
    const bool demolOk = gone || (collapseActive != 0u);
    const bool roadOk = s_doRoad.roadVehFound && s_doRoad.roadVehNotBayDocked;
    const bool ok = s_doRoad.debounceVerified && demolOk && roadOk;
    DiagLog_Printf("SMOKE",
                   "[SMOKE_DO_ROAD_HEAL] role=%s doId=%d rb=%u deb=%.2f gone=%d col=%u vehId=%u seg798=%d notDocked=%d tempDo=1 ok=%d",
                   role, s_doRoad.doId, static_cast<unsigned>(s_doRoad.rebuildAfter), s_doRoad.debounceAfter,
                   gone ? 1 : 0, static_cast<unsigned>(collapseActive), s_doRoad.roadVehId,
                   s_doRoad.roadVehActiveSegNonNull ? 1 : 0, s_doRoad.roadVehNotBayDocked ? 1 : 0, ok ? 1 : 0);
    if (isPrimaryClient && ok && s_doRoad.submitMs > 0ULL) {
        SmokeProbe_EmitClientLatency("DO_DEBOUNCE_AND_INTRANSIT_ROAD_HEAL", "CLIENT", s_doRoad.submitMs);
    }
    s_doRoad.phase = 5;
    char det[160] = {};
    _snprintf_s(det, sizeof(det), _TRUNCATE,
                "rb=%u,deb=%.2f,gone=%d,col=%u,veh=%u,seg798=%d,notDocked=%d",
                static_cast<unsigned>(s_doRoad.rebuildAfter), s_doRoad.debounceAfter,
                gone ? 1 : 0, static_cast<unsigned>(collapseActive), s_doRoad.roadVehId,
                s_doRoad.roadVehActiveSegNonNull ? 1 : 0, s_doRoad.roadVehNotBayDocked ? 1 : 0);
    LogWorldAct(s->generation, tick, "DO_DEBOUNCE_AND_INTRANSIT_ROAD_HEAL", role, ok ? "VERIFIED" : "FAILED", det);
}

static void PlanClientSoftDriftTicks(unsigned long long armTick, unsigned long long verifyTick,
                                     unsigned long long* outT1, unsigned long long* outT2)
{
    *outT1 = 0ULL;
    *outT2 = 0ULL;
    if (verifyTick < armTick + 160ULL) return;
    unsigned long long t1 = armTick + 5ULL;
    if (verifyTick >= 1000ULL && armTick < 650ULL) {
        t1 = 654ULL; // full (verifyTick=1132): > AFTER_BLOCK3(640), t2=719 << AFTER_BLOCK4(852)
    } else if (verifyTick >= 750ULL && armTick < 590ULL) {
        t1 = 594ULL; // one_state (verifyTick=796): > AFTER_BLOCK4(555), t2=659 << POST_AUTOCONN(716)
    }
    const unsigned long long t2 = t1 + 65ULL;
    if (t1 > armTick && t2 + 90ULL <= verifyTick) {
        *outT1 = t1;
        *outT2 = t2;
    }
}

static unsigned int PerturbClientVehicleFuelBounded(unsigned int cycleIdx)
{
    if (!s_worldExeBase) return 0u;
    uintptr_t vehBeg = 0;
    uintptr_t vehEnd = 0;
    if (!SafeReadPod(s_worldExeBase + VEC_VEHICLES_BEGIN_RVA, &vehBeg) ||
        !SafeReadPod(s_worldExeBase + VEC_VEHICLES_END_RVA, &vehEnd) ||
        !IsPointerLikeX64(vehBeg) || vehEnd <= vehBeg ||
        ((vehEnd - vehBeg) % sizeof(uintptr_t)) != 0u) {
        return 0u;
    }
    const size_t totalVeh = static_cast<size_t>((vehEnd - vehBeg) / sizeof(uintptr_t));
    if (totalVeh == 0u || totalVeh > 65536u) return 0u;

    const BYTE* const worldPtr = s_worldExeBase + WORLD_RVA;
    const size_t startIdx = (static_cast<size_t>(cycleIdx) * 2u) % totalVeh;
    unsigned int perturbed = 0u;
    for (size_t step = 0u; step < totalVeh && perturbed < 2u; ++step) {
        const size_t idx = (startIdx + step) % totalVeh;
        uintptr_t vehPtr = 0;
        int vehId = -1;
        float curFuel = 0.0f;
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(vehBeg + idx * sizeof(uintptr_t)), &vehPtr) ||
            !IsPointerLikeX64(vehPtr) ||
            VehicleSoftSync_IsVehicleInSpaceFlightForTest(worldPtr, reinterpret_cast<const BYTE*>(vehPtr)) ||
            !SafeReadPod(reinterpret_cast<const int*>(vehPtr + VEH_ID_OFFSET), &vehId) || vehId < 0 ||
            !SafeReadPod(reinterpret_cast<const float*>(vehPtr + VEH_FUEL_OFFSET), &curFuel) ||
            !isfinite(curFuel)) {
            continue;
        }
        const float clampedBase = (curFuel >= 0.0f) ? curFuel : 0.0f;
        const float nextFuel = clampedBase + 0.75f;
        if (!isfinite(nextFuel) || nextFuel < 0.0f) continue;
        if (SafeWritePod(reinterpret_cast<float*>(vehPtr + VEH_FUEL_OFFSET), nextFuel)) {
            ++perturbed;
        }
    }
    return perturbed;
}

static bool IsNonUtilityWorldResourcePtr(uintptr_t resPtr, uintptr_t resBeg, uintptr_t resEnd)
{
    if (!IsPointerLikeX64(resPtr)) return false;
    if (resBeg != 0u && resEnd > resBeg) {
        if (resPtr < resBeg || resPtr >= resEnd ||
            ((resPtr - resBeg) % WORLD_RESOURCE_STRIDE) != 0u) {
            return false;
        }
    }
    char tag[16] = {};
    if (!SafeMemcpyPod(tag, reinterpret_cast<const void*>(resPtr), sizeof(tag) - 1u)) return false;
    tag[sizeof(tag) - 1u] = '\0';
    if (tag[0] < 'a' || tag[0] > 'z') return false;
    static const char* const kSkipUtils[4] = { "eletric", "water", "usagewater", "heat" };
    for (const char* u : kSkipUtils) {
        if (strcmp(tag, u) == 0) return false;
    }
    return true;
}

static bool TryPerturbSingleBldNonUtilitySlot(uintptr_t bld, uintptr_t resBeg, uintptr_t resEnd, float minAmt)
{
    int bldId = -1;
    uint8_t demol = 0u;
    uint8_t collapse = 0u;
    float prog = 0.0f;
    uintptr_t bldType = 0;
    int32_t cat = -1;
    uintptr_t slotVec[2] = {};
    if (!SafeReadPod(reinterpret_cast<const int*>(bld), &bldId) || bldId < 0 ||
        !SafeReadPod(reinterpret_cast<const uint8_t*>(bld + BLD_IS_DEMOLITION_SITE_OFFSET), &demol) || demol != 0u ||
        !SafeReadPod(reinterpret_cast<const uint8_t*>(bld + BLD_COLLAPSE_ACTIVE_OFFSET), &collapse) || collapse != 0u ||
        !SafeReadPod(reinterpret_cast<const float*>(bld + BLD_PROGRESS_OFFSET), &prog) || !isfinite(prog) || prog < 1.0f ||
        !SafeReadPod(reinterpret_cast<const uintptr_t*>(bld + BLD_TYPE_OFFSET), &bldType) || !IsPointerLikeX64(bldType) ||
        !SafeReadPod(reinterpret_cast<const int32_t*>(bldType + BLD_TYPE_CAT_OFF), &cat) || cat < 0 || cat == 8 ||
        !SafeMemcpyPod(slotVec, reinterpret_cast<const void*>(bld + BLD_STORAGE_OFFSET), sizeof(slotVec)) ||
        !IsPointerLikeX64(slotVec[0]) || slotVec[1] <= slotVec[0] ||
        ((slotVec[1] - slotVec[0]) % BLD_STORAGE_SLOT_SIZE) != 0u) {
        return false;
    }
    size_t slotCount = static_cast<size_t>((slotVec[1] - slotVec[0]) / BLD_STORAGE_SLOT_SIZE);
    if (slotCount > 16u) slotCount = 16u;
    for (size_t sIdx = 0u; sIdx < slotCount; ++sIdx) {
        uintptr_t entVec[2] = {};
        if (!SafeMemcpyPod(entVec, reinterpret_cast<const void*>(slotVec[0] + sIdx * BLD_STORAGE_SLOT_SIZE), sizeof(entVec)) ||
            !IsPointerLikeX64(entVec[0]) || entVec[1] <= entVec[0] ||
            ((entVec[1] - entVec[0]) % 0x10u) != 0u) {
            continue;
        }
        const size_t entCount = static_cast<size_t>((entVec[1] - entVec[0]) / 0x10u);
        if (entCount == 0u || entCount > 8u) continue;
        for (size_t eIdx = 0u; eIdx < entCount; ++eIdx) {
            const uintptr_t entAddr = entVec[0] + eIdx * 0x10u;
            uintptr_t resPtr = 0;
            float curAmt = 0.0f;
            if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(entAddr), &resPtr) ||
                !IsNonUtilityWorldResourcePtr(resPtr, resBeg, resEnd) ||
                !SafeReadPod(reinterpret_cast<const float*>(entAddr + 0x08u), &curAmt) ||
                !isfinite(curAmt) || curAmt < minAmt || curAmt > 1.0e5f) {
                continue;
            }
            const float nextAmt = curAmt + 0.35f;
            if (isfinite(nextAmt) && nextAmt >= 0.35f &&
                SafeWritePod(reinterpret_cast<float*>(entAddr + 0x08u), nextAmt)) {
                return true;
            }
        }
    }
    return false;
}

static unsigned int PerturbClientNonUtilityBldStorageBounded(unsigned int cycleIdx)
{
    if (!s_worldExeBase) return 0u;
    uintptr_t bldBeg = 0;
    uintptr_t bldEnd = 0;
    if (!SafeReadPod(s_worldExeBase + VEC_BUILDINGS_BEGIN_RVA, &bldBeg) ||
        !SafeReadPod(s_worldExeBase + VEC_BUILDINGS_END_RVA, &bldEnd) ||
        !IsPointerLikeX64(bldBeg) || bldEnd <= bldBeg ||
        ((bldEnd - bldBeg) % sizeof(uintptr_t)) != 0u) {
        return 0u;
    }
    const size_t totalBld = static_cast<size_t>((bldEnd - bldBeg) / sizeof(uintptr_t));
    if (totalBld == 0u || totalBld > 65536u) return 0u;

    uintptr_t resBeg = 0;
    uintptr_t resEnd = 0;
    if (!SafeReadPod(s_worldExeBase + WORLD_RVA + WORLD_RESOURCES_OFFSET, &resBeg) ||
        !SafeReadPod(s_worldExeBase + WORLD_RVA + WORLD_RESOURCES_OFFSET + 8u, &resEnd) ||
        !IsPointerLikeX64(resBeg) || resEnd <= resBeg) {
        resBeg = 0;
        resEnd = 0;
    }

    const size_t startIdx = (static_cast<size_t>(cycleIdx) * 7u) % totalBld;
    static const float kMinAmts[2] = { 0.01f, 0.0f };
    for (float minAmt : kMinAmts) {
        for (size_t step = 0u; step < totalBld; ++step) {
            const size_t idx = (startIdx + step) % totalBld;
            uintptr_t bld = 0;
            if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(bldBeg + idx * sizeof(uintptr_t)), &bld) ||
                !IsPointerLikeX64(bld)) {
                continue;
            }
            if (TryPerturbSingleBldNonUtilitySlot(bld, resBeg, resEnd, minAmt)) {
                return 1u;
            }
        }
    }
    return 0u;
}

static void MaybeInjectClientSoftDriftCycle(unsigned long long verifyTick, unsigned long long tick,
                                            const VehicleSoftSyncDiagStats& st)
{
    if (s_bldPickSteady.injectCycles >= 2u || tick + 90ULL > verifyTick) return;
    const unsigned long long targetTick = (s_bldPickSteady.injectCycles == 0u)
        ? s_bldPickSteady.injectTick1
        : s_bldPickSteady.injectTick2;
    if (targetTick == 0ULL || tick < targetTick) return;
    if (s_bldPickSteady.injectCycles == 0u && tick + 155ULL > verifyTick) return;

    const unsigned int cycleIdx = s_bldPickSteady.injectCycles;
    const unsigned int vehPerturbed = PerturbClientVehicleFuelBounded(cycleIdx);
    const unsigned int bldPerturbed = PerturbClientNonUtilityBldStorageBounded(cycleIdx);
    if (cycleIdx == 0u) {
        s_bldPickSteady.injectTick2 = tick + 65ULL;
    }
    ++s_bldPickSteady.injectCycles;
    s_bldPickSteady.vehInjectedTotal += vehPerturbed;
    s_bldPickSteady.bldInjectedTotal += bldPerturbed;
    s_bldPickSteady.lastInjectApplied = st.batchesApplied;
    DiagLog_Printf("SMOKE",
                   "[SMOKE_BLDPICK_DRIFT] role=CLIENT cycle=%u tick=%llu vehFuelInj=%u bldStorInj=%u verifyTick=%llu",
                   s_bldPickSteady.injectCycles, tick, vehPerturbed, bldPerturbed, verifyTick);
}

static void TickBldPickGuardAndSoftSyncSteadyCadence(const SmokeWorldScenarios* s, bool isHost,
                                                     unsigned long long verifyTick, unsigned long long tick)
{
    if (s_bldPickSteady.phase >= 2) return;
    const char* role = isHost ? "HOST" : "CLIENT";
    VehicleSoftSyncDiagStats st = {};
    VehicleSoftSync_GetDiagStats(&st);

    if (s_bldPickSteady.phase == 0) {
        const bool hostReady = !isHost || (st.sweepsCompleted >= 1ULL) || (tick >= 150ULL);
        if (tick < 90ULL || !hostReady) return;
        s_bldPickSteady.patchActiveAtArm = C3dGuards_IsExeNullBldTypePickPatchActive(s_worldExeBase);
        s_bldPickSteady.armTick = tick;
        s_bldPickSteady.armMatchedTick = isHost ? LockstepNet_LastMatchedTick() : tick;
        s_bldPickSteady.armApplied = st.batchesApplied;
        s_bldPickSteady.armBldStorageUpdated = st.bldStorageUpdated;
        s_bldPickSteady.lastInjectApplied = st.batchesApplied;
        s_bldPickSteady.prevBatchesSent = st.batchesSent;
        s_bldPickSteady.prevSweepsCompleted = st.sweepsCompleted;
        s_bldPickSteady.prevImmediateSweeps = st.immediateSweeps;
        if (!isHost) {
            PlanClientSoftDriftTicks(tick, verifyTick,
                                     &s_bldPickSteady.injectTick1, &s_bldPickSteady.injectTick2);
        }
        s_bldPickSteady.phase = 1;
        char det[128] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "patch=%d,sweeps=%llu,applied=%llu,matched=%llu",
                    s_bldPickSteady.patchActiveAtArm ? 1 : 0, st.sweepsCompleted,
                    st.batchesApplied, s_bldPickSteady.armMatchedTick);
        LogWorldAct(s->generation, tick, "BLDPICK_GUARD_AND_SOFTSYNC_STEADY", role, "SUBMITTED", det);
        return;
    }

    if (isHost) {
        const bool steadyOutsideSweep =
            (st.sweepsCompleted >= 1ULL) &&
            (st.immediateSweeps == st.sweepsCompleted) &&
            (st.sweepsCompleted == s_bldPickSteady.prevSweepsCompleted) &&
            (st.immediateSweeps == s_bldPickSteady.prevImmediateSweeps);
        if (steadyOutsideSweep && st.batchesSent > s_bldPickSteady.prevBatchesSent) {
            s_bldPickSteady.periodicBatches += (st.batchesSent - s_bldPickSteady.prevBatchesSent);
        }
        s_bldPickSteady.prevBatchesSent = st.batchesSent;
        s_bldPickSteady.prevSweepsCompleted = st.sweepsCompleted;
        s_bldPickSteady.prevImmediateSweeps = st.immediateSweeps;
    } else {
        MaybeInjectClientSoftDriftCycle(verifyTick, tick, st);
    }

    if (tick < verifyTick) return;
    const bool patchNow = C3dGuards_IsExeNullBldTypePickPatchActive(s_worldExeBase);
    const unsigned long long nowMatched = isHost ? LockstepNet_LastMatchedTick() : tick;
    const unsigned long long dApplied = (st.batchesApplied >= s_bldPickSteady.armApplied)
        ? (st.batchesApplied - s_bldPickSteady.armApplied) : 0ULL;
    const unsigned long long dBldStor = (st.bldStorageUpdated >= s_bldPickSteady.armBldStorageUpdated)
        ? (st.bldStorageUpdated - s_bldPickSteady.armBldStorageUpdated) : 0ULL;
    const char* desyncStr = LockstepNet_Desync();
    const bool noUnwantedResync = (s->generation == 0) && (desyncStr != nullptr && desyncStr[0] == '\0');
    const bool clientInjectOk = isHost || (s_bldPickSteady.injectTick2 == 0ULL) ||
        (s_bldPickSteady.injectCycles == 2u &&
         (s_bldPickSteady.vehInjectedTotal > 0u || s_bldPickSteady.bldInjectedTotal > 0u) &&
         st.batchesApplied > s_bldPickSteady.lastInjectApplied);
    const bool softSyncOk = isHost
        ? (st.sweepsCompleted >= 1ULL && s_bldPickSteady.periodicBatches >= 1ULL)
        : (dApplied >= 1ULL && clientInjectOk);
    const bool matchedOk = isHost
        ? (nowMatched > s_bldPickSteady.armMatchedTick && nowMatched + 120ULL >= tick)
        : (nowMatched > s_bldPickSteady.armMatchedTick);
    const bool ok = s_bldPickSteady.patchActiveAtArm && patchNow && softSyncOk && matchedOk && noUnwantedResync;

    DiagLog_Printf("SMOKE",
                   "[SMOKE_BLDPICK_SOFTSYNC] role=%s patch=%d/%d sweeps=%llu periodic=%llu dApplied=%llu inj=%u(veh=%u,bld=%u) dStorUpd=%llu matched=%llu->%llu gen=%d ok=%d",
                   role, s_bldPickSteady.patchActiveAtArm ? 1 : 0, patchNow ? 1 : 0,
                   st.sweepsCompleted, s_bldPickSteady.periodicBatches, dApplied,
                   s_bldPickSteady.injectCycles, s_bldPickSteady.vehInjectedTotal, s_bldPickSteady.bldInjectedTotal,
                   dBldStor, s_bldPickSteady.armMatchedTick, nowMatched, s->generation, ok ? 1 : 0);
    s_bldPickSteady.phase = 2;
    char det[192] = {};
    _snprintf_s(det, sizeof(det), _TRUNCATE,
                "patch=%d,periodic=%llu,dApplied=%llu,inj=%u,vehInj=%u,bldInj=%u,matched=%llu->%llu,resyncs=%d",
                (s_bldPickSteady.patchActiveAtArm && patchNow) ? 1 : 0,
                s_bldPickSteady.periodicBatches, dApplied,
                s_bldPickSteady.injectCycles, s_bldPickSteady.vehInjectedTotal, s_bldPickSteady.bldInjectedTotal,
                s_bldPickSteady.armMatchedTick, nowMatched, s->generation);
    LogWorldAct(s->generation, tick, "BLDPICK_GUARD_AND_SOFTSYNC_STEADY", role, ok ? "VERIFIED" : "FAILED", det);
}

void SmokeWorld_TickDoDebounceAndInTransitRoadHeal(SmokeWorldScenarios* s, bool isHost, bool twoStates,
                                                   unsigned long long startTick, unsigned long long tick)
{
    if (!s || !s_worldExeBase || startTick == 0ULL) return;
    TickBldPickGuardAndSoftSyncSteadyCadence(s, isHost, startTick, tick);
    if (s_doRoad.phase >= 5) return;
    const bool isPrimaryClient = !isHost && IsPrimarySmokeClientInstance();
    const char* role = isHost ? "HOST" : "CLIENT";
    switch (s_doRoad.phase) {
    case 0: DoRoadPhase0Init(s, isHost, isPrimaryClient, twoStates, startTick, tick, role); break;
    case 1: DoRoadPhase1WaitTempDo(s, isHost, isPrimaryClient, twoStates, tick, role); break;
    case 2: DoRoadPhase2WaitDebounce(s, isHost, isPrimaryClient, twoStates, tick, role); break;
    case 3: DoRoadPhase3WaitUnlink(s, isHost, isPrimaryClient, twoStates, tick, role); break;
    case 4: DoRoadPhase4WaitTempDemol(s, isPrimaryClient, twoStates, tick, role); break;
    default: break;
    }
}
