// SPDX-License-Identifier: GPL-3.0-only
// See smoke_scenarios_world.h.
#include "smoke_scenarios_world.h"
#include "smoke_world_probe.h"
#include "smoke_chaos_poison.h"
#include "settings_sync.h"
#include "two_states.h"
#include "../core/diag_log.h"
#include "../core/engine_rva.h"
#include "../core/safe_mem.h"
#include "../determinism/state_hash.h"
#include "../lockstep/brush_tools.h"
#include "../lockstep/commands.h"
#include "../lockstep/hover_tools.h"
#include "../lockstep/route_tools.h"
#include "../world_sync/buildings/build_mode.h"
#include "../world_sync/buildings/build_sync.h"
#include "../world_sync/networks/road_sync.h"

#include <math.h>
#include <memory>
#include <stdio.h>
#include <string.h>

static void LogWorldAct(int gen, unsigned long long tick, const char* step, const char* role,
                        const char* status, const char* detail)
{
    SmokeProbe_LogAct(step, role, status, gen, tick, detail);
}

void SmokeWorld_Reset(SmokeWorldScenarios* s)
{
    if (s) memset(s, 0, sizeof(*s));
}

static const unsigned char* s_worldExeBase = nullptr;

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

static void SubmitPlaceBuilding(const char* typeName, const float pos[3], bool payRubles, int pickModes = 0)
{
    if (!typeName || !typeName[0] || !pos || !Commands_Capturing()) return;
    BuildSyncMsg m = {};
    m.kind = BUILD_SYNC_KIND_PLACE;
    m.mode = MakeSmokeBuildMode(payRubles);
    strncpy_s(m.typeName, typeName, _TRUNCATE);
    m.x = m.cursorX = pos[0];
    m.y = m.cursorY = pos[1];
    m.z = m.cursorZ = pos[2];
    m.cursorRot = 0.0f;
    m.pickModes = pickModes;
    Commands_Submit(LS_CMD_PLACE, &m, sizeof(m));
}

static void SubmitDemolishBuilding(const float pos[3], int category)
{
    if (!pos || !Commands_Capturing()) return;
    BuildSyncMsg m = {};
    m.kind = BUILD_SYNC_KIND_DEMOLISH;
    m.mode = MakeSmokeBuildMode(true);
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

static void StepPlaceRoleBuilding(int gen, int stateOwner, const char* stepName, const char* role,
                                  unsigned long long submitTick, unsigned long long tick,
                                  bool residential, int* phase, int* tryIdx, int* bldBefore,
                                  float cands[4][3], int* candCount,
                                  unsigned long long* clientSubmitMs,
                                  bool* outPlaced, float outPos[3], int* outCat, char outType[64])
{
    if (*phase == SW_DONE) return;
    if (*phase == SW_PENDING && tick >= submitTick) {
        static const char* const kDepotNames[] = {
            "road_depot", "road_depot_small", "road_depot_medium", "depot_road"
        };
        const bool foundType = residential
            ? SmokeProbe_FindResidentialTypeInMenu(outType, 64u)
            : SmokeProbe_FindBuildingTypeInMenu(kDepotNames, 4, 0x0Eu, outType, 64u);
        if (!foundType) {
            *phase = SW_DONE;
            LogWorldAct(gen, tick, stepName, role, "FAILED",
                        residential ? "no_res_type_in_menu" : "no_depot_type_in_menu");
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
        if (clientSubmitMs && strcmp(role, "CLIENT") == 0) *clientSubmitMs = GetTickCount64();
        SubmitPlaceBuilding(outType, cands[0], true, pickModes);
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
                ++(*tryIdx);
                const int pickModes = (stateOwner == 1 && !residential) ? 2 : 0;
                if (clientSubmitMs && strcmp(role, "CLIENT") == 0) *clientSubmitMs = GetTickCount64();
                SubmitPlaceBuilding(outType, cands[*tryIdx], true, pickModes);
                return;
            }
            *phase = SW_DONE;
            char det[96] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "type=%s,bld=%d->%d", outType, *bldBefore, s.buildings);
            LogWorldAct(gen, tick, stepName, role, "FAILED", det);
        }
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

static bool SubmitSmokeRoadUpgradePiece(const RoadSyncRoadLink& link, int newType)
{
    if (!Commands_Capturing()) return false;
    RoadSyncUpgradeMsg u = {};
    u.mode = MakeSmokeBuildMode(true);
    u.category = ROAD_SYNC_CATEGORY_ROAD;
    u.newType = newType;
    u.newVariant = 0;
    u.pieceCount = 1;
    memcpy(u.pieces[0].segStart, link.edgeA, 12);
    memcpy(u.pieces[0].segEnd, link.edgeB, 12);
    u.pieces[0].segPointCount = link.edgePoints;
    u.pieces[0].rangeStart = -1;
    u.pieces[0].rangeEnd = link.edgePoints;
    u.pieces[0].oldType = -1;
    u.pieces[0].oldVariant = 0;
    u.pieces[0].flag39c = -1;
    Commands_Submit(LS_CMD_UPGRADE, &u, sizeof(u));
    return true;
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

void SmokeWorld_TickTerrainBrush(SmokeWorldScenarios* s, bool isHost,
                                 unsigned long long startTick, unsigned long long tick)
{
    if (!s || !isHost || startTick == 0ULL || s->terrainBrushPhase == SW_DONE) return;
    if (s->terrainBrushPhase == SW_PENDING && tick >= startTick) {
        float cands[4][3] = {};
        if (SmokeProbe_FindClearBuildSites(1, false, 35.0f, cands, nullptr, 4) > 0 &&
            BrushTools_SubmitSmokeTerrainLevel(cands[0])) {
            memcpy(s->terrainBrushPos, cands[0], sizeof(s->terrainBrushPos));
            s->terrainBrushStartTick = tick;
            s->terrainBrushPhase = SW_SUBMITTED;
            LogWorldAct(s->generation, tick, "TERRAIN_BRUSH_HOST", "HOST", "SUBMITTED", "level_stroke");
        } else {
            s->terrainBrushPhase = SW_DONE;
            LogWorldAct(s->generation, tick, "TERRAIN_BRUSH_HOST", "HOST", "FAILED", "brush_not_ready");
        }
        return;
    }
    if (s->terrainBrushPhase == SW_SUBMITTED && tick >= s->terrainBrushStartTick + 25ULL) {
        float afterH = 0.0f;
        const bool hOk = TwoStates_SampleTerrainHeight(s->terrainBrushPos[0], s->terrainBrushPos[2], &afterH) &&
                         isfinite(afterH) && afterH >= 1.5f;
        s->terrainBrushPhase = SW_DONE;
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "h=%.2f", afterH);
        LogWorldAct(s->generation, tick, "TERRAIN_BRUSH_HOST", "HOST", hOk ? "VERIFIED" : "FAILED", det);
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
                                  unsigned long long railTick, unsigned long long tick)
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
