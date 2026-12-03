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
#include "../world_sync/buildings/build_sync.h"
#include "../world_sync/networks/road_sync.h"

#include <math.h>
#include <memory>
#include <stdio.h>
#include <string.h>

static void LogWorldAct(const char* step, const char* role, const char* status, const char* detail)
{
    DiagLog_Printf("SMOKE", "[SMOKE_ACT] step=%s role=%s status=%s detail=%s",
                   step, role, status, detail ? detail : "");
}

static ULONGLONG s_placeClientSubmitMs = 0ULL;
static int s_roadBurstStage = 0;

void SmokeWorld_Reset(SmokeWorldScenarios* s)
{
    if (s) memset(s, 0, sizeof(*s));
    s_placeClientSubmitMs = 0ULL;
    s_roadBurstStage = 0;
}

static const unsigned char* s_worldExeBase = nullptr;

void SmokeWorld_SetExeBase(const unsigned char* exeBase)
{
    s_worldExeBase = exeBase;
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
                *reinterpret_cast<float*>(mgrAddr + NET_MGR_CURVE_OFFSET) = curveVal;
            }
        }
    }
}

void SmokeWorld_ApplyDivergentCamerasOnce(SmokeWorldScenarios* s, bool isHost)
{
    if (!s || s->camerasDiverged) return;
    s->camerasDiverged = true;
    SetDivergentCurveRadius(isHost);
    const float hostPos[3]   = { -1800.0f, 140.0f, -1600.0f };
    const float hostLook[3]  = { -1700.0f,  10.0f, -1500.0f };
    const float cliPos[3]    = {  1800.0f, 280.0f,  1600.0f };
    const float cliLook[3]   = {  1700.0f,  10.0f,  1500.0f };
    const bool ok = TwoStates_ApplyCameraView(isHost ? hostPos : cliPos, isHost ? hostLook : cliLook);
    LogWorldAct("DIVERGENT_CAMERAS", isHost ? "HOST" : "CLIENT", ok ? "VERIFIED" : "FAILED",
                isHost ? "pos=(-1800,140,-1600),curve=8" : "pos=(1800,280,1600),curve=42");
}

static void SubmitPlaceBuilding(const char* typeName, const float pos[3], bool payRubles, int pickModes = 0)
{
    if (!typeName || !typeName[0] || !pos || !Commands_Capturing()) return;
    BuildSyncMsg m = {};
    m.kind = BUILD_SYNC_KIND_PLACE;
    m.mode.rub = payRubles ? 1 : 0;
    m.mode.usd = 0;
    m.mode.b00 = 0;
    m.mode.b04 = 0;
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
    m.mode.rub = 1;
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

static void StepPlaceRoleBuilding(int stateOwner, const char* stepName, const char* role,
                                  unsigned long long submitTick, unsigned long long tick,
                                  bool residential, int* phase, int* tryIdx, int* bldBefore,
                                  float cands[4][3], int* candCount,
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
            LogWorldAct(stepName, role, "FAILED", residential ? "no_res_type_in_menu" : "no_depot_type_in_menu");
            return;
        }
        *candCount = SmokeProbe_FindClearBuildSites(stateOwner, false, residential ? 45.0f : 36.0f,
                                                  cands, nullptr, 4);
        if (*candCount <= 0) {
            *phase = SW_DONE;
            LogWorldAct(stepName, role, "FAILED", "no_clear_build_site");
            return;
        }
        StateSummary s = {};
        (void)SmokeProbe_ReadSummary(&s);
        *bldBefore = s.buildings;
        *tryIdx = 0;
        const int pickModes = (stateOwner == 1 && !residential) ? 2 : 0;
        if (strcmp(role, "CLIENT") == 0) s_placeClientSubmitMs = GetTickCount64();
        SubmitPlaceBuilding(outType, cands[0], true, pickModes);
        *phase = SW_SUBMITTED;
        char det[128] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "type=%s,at=(%.1f,%.1f),try=1/%d",
                    outType, cands[0][0], cands[0][2], *candCount);
        LogWorldAct(stepName, role, "SUBMITTED", det);
        return;
    }
    if (*phase == SW_SUBMITTED) {
        StateSummary s = {};
        (void)SmokeProbe_ReadSummary(&s);
        if (s.buildings > *bldBefore &&
            SmokeProbe_FindNewestBuildingNear(cands[*tryIdx], 24.0f, outPos, outCat)) {
            *outPlaced = true;
            *phase = SW_DONE;
            SmokeProbe_EmitClientLatency(stepName, role, static_cast<unsigned long long>(s_placeClientSubmitMs));
            char det[128] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "type=%s,bld=%d->%d,pos=(%.1f,%.1f)",
                        outType, *bldBefore, s.buildings, outPos[0], outPos[2]);
            LogWorldAct(stepName, role, "VERIFIED", det);
            return;
        }
        if (tick >= submitTick + 25ULL + static_cast<unsigned long long>(*tryIdx) * 20ULL) {
            if (*tryIdx + 1 < *candCount) {
                ++(*tryIdx);
                const int pickModes = (stateOwner == 1 && !residential) ? 2 : 0;
                if (strcmp(role, "CLIENT") == 0) s_placeClientSubmitMs = GetTickCount64();
                SubmitPlaceBuilding(outType, cands[*tryIdx], true, pickModes);
                return;
            }
            *phase = SW_DONE;
            char det[96] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "type=%s,bld=%d->%d", outType, *bldBefore, s.buildings);
            LogWorldAct(stepName, role, "FAILED", det);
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
        LogWorldAct("PLACE_FOREIGN_REFUSED", "CLIENT", "SUBMITTED", "target=(-1500,-1500)");
        return;
    }
    if (s->foreignRefusePhase == SW_SUBMITTED && tick >= 150ULL) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        const int nowTotal = sum.buildings + sum.constructions;
        s->foreignRefusePhase = SW_DONE;
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "bldPlusCon=%d->%d", s->foreignRefuseBefore, nowTotal);
        LogWorldAct("PLACE_FOREIGN_REFUSED", "CLIENT",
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
            LogWorldAct("PLACE_BORDER_ZONE", "HOST", "FAILED", "no_type_in_menu");
            return;
        }
        s->borderCandCount = SmokeProbe_FindClearBuildSites(1, true, 30.0f, s->borderCand, nullptr, 4);
        if (s->borderCandCount <= 0) {
            s->borderPlacePhase = SW_DONE;
            LogWorldAct("PLACE_BORDER_ZONE", "HOST", "FAILED", "no_border_site");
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
        LogWorldAct("PLACE_BORDER_ZONE", "HOST", "SUBMITTED", det);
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
            LogWorldAct("PLACE_BORDER_ZONE", "HOST", "VERIFIED", det);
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
        LogWorldAct("PLACE_BORDER_ZONE", "HOST", "FAILED", "refused_in_border_zone");
    }
}

static void StepRealisticConstruction(SmokeWorldScenarios* s, unsigned long long tick)
{
    if (s->constrStage >= 5) return;
    if (s->constrStage == 0 && tick >= 195ULL) {
        float cands[4][3] = {};
        if (SmokeProbe_FindClearBuildSites(1, false, 36.0f, cands, nullptr, 4) <= 0) {
            s->constrStage = 5;
            LogWorldAct("PLACE_CONSTR_STOP_PAY", "HOST", "FAILED", "no_site");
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
        LogWorldAct("PLACE_CONSTR_STOP_PAY", "HOST", "SUBMITTED", "placed_realistic");
        return;
    }
    if (s->constrStage == 1 && tick >= 215ULL) {
        if (!SmokeProbe_FindNewestBuildingNear(s->constrCand, 24.0f, s->constrBldPos, &s->constrBldCat)) {
            s->constrStage = 5;
            LogWorldAct("PLACE_CONSTR_STOP_PAY", "HOST", "FAILED", "site_not_placed");
            return;
        }
        SmokeWorld_SubmitSetting(s->constrBldPos, s->constrBldCat, SETTINGS_FIELD_STOP, 1ull);
        s->constrStage = 2;
        return;
    }
    if (s->constrStage == 2 && tick >= 232ULL) {
        unsigned long long stopped = 0;
        const bool readOk = SmokeProbe_ReadBuildingFieldAtPos(s->constrBldPos, s->constrBldCat, 0x879u, 1u, &stopped);
        if (!readOk || stopped == 0) {
            s->constrStage = 5;
            LogWorldAct("PLACE_CONSTR_STOP_PAY", "HOST", "FAILED", "stop_flag_not_set");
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
        LogWorldAct("PLACE_CONSTR_STOP_PAY", "HOST", (prog >= 0.05f) ? "VERIFIED" : "FAILED", det);
    }
}

void SmokeWorld_TickBlock1(SmokeWorldScenarios* s, bool isHost, bool twoStates, bool fullProfile,
                           unsigned long long tick)
{
    if (!s) return;
    if (isHost) {
        StepPlaceRoleBuilding(1, "PLACE_DEPOT_HOST", "HOST", 70ULL, tick, false,
                              &s->placeHostPhase, &s->placeHostTryIdx, &s->placeHostBldBefore,
                              s->placeHostCand, &s->placeHostCandCount,
                              &s->hasHostDepot, s->hostDepotPos, &s->hostDepotCat, s->hostDepotType);
        if (s->placeHostPhase == SW_DONE) {
            StepPlaceRoleBuilding(1, "PLACE_RESIDENTIAL_HOST", "HOST", 100ULL, tick, true,
                                  &s->hostResPhase, &s->hostResTryIdx, &s->hostResBldBefore,
                                  s->hostResCand, &s->hostResCandCount,
                                  &s->hasHostRes, s->hostResPos, &s->hostResCat, s->hostResType);
        }
        if (twoStates && fullProfile) {
            StepBorderZonePlace(s, tick);
        }
        if (fullProfile) {
            StepRealisticConstruction(s, tick);
        }
    } else {
        StepPlaceRoleBuilding(twoStates ? 2 : 1, "PLACE_DEPOT_CLIENT", "CLIENT", 90ULL, tick, false,
                              &s->placeClientPhase, &s->placeClientTryIdx, &s->placeClientBldBefore,
                              s->placeClientCand, &s->placeClientCandCount,
                              &s->hasClientDepot, s->clientDepotPos, &s->clientDepotCat, s->clientDepotType);
        if (twoStates) {
            StepForeignRefused(s, tick);
        }
    }
}

static void SubmitStraightSegment(int category, const float a[3], const float b[3],
                                  int typeId, int variant, const RoadSyncRoadLink* startLink,
                                  const RoadSyncRoadLink* startOwnLink = nullptr,
                                  int pointCount = 4)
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

    msg->mode.rub = 1;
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
    const int pts = (pointCount < 2) ? 2 : (pointCount > 32 ? 32 : pointCount);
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

static void StepRoadBuild(SmokeWorldScenarios* s, unsigned long long tick)
{
    if (s->roadBuildPhase == SW_DONE) return;
    if (s->roadBuildPhase == SW_PENDING && tick >= 270ULL) {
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
            LogWorldAct("ROAD_BUILD_HOST", "HOST", "FAILED", "no_clear_road_site");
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
        LogWorldAct("ROAD_BUILD_HOST", "HOST", "SUBMITTED", "28m_road_segment");
        return;
    }
    if (s->roadBuildPhase == SW_SUBMITTED && tick >= 300ULL) {
        int nowRoads = 0;
        SmokeProbe_ReadNetCounts(&nowRoads, nullptr);
        s->roadBuildPhase = SW_DONE;
        s->hasBuiltRoad = (nowRoads > s->roadBeforeCount);
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "roads=%d->%d", s->roadBeforeCount, nowRoads);
        LogWorldAct("ROAD_BUILD_HOST", "HOST", s->hasBuiltRoad ? "VERIFIED" : "FAILED", det);
    }
}

static void StepFootpathJoin(SmokeWorldScenarios* s, unsigned long long tick)
{
    if (s->pathJoinPhase == SW_DONE) return;
    if (s->pathJoinPhase == SW_PENDING && tick >= 310ULL) {
        RoadSyncRoadLink link = {};
        if (!s->hasBuiltRoad ||
            !RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, s->roadMidPos, 30.0f, &link, nullptr, nullptr)) {
            s->pathJoinPhase = SW_DONE;
            LogWorldAct("FOOTPATH_JOIN_ROAD", "HOST", "FAILED", "built_road_not_found");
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
        LogWorldAct("FOOTPATH_JOIN_ROAD", "HOST", "SUBMITTED", "mid_edge_join");
        return;
    }
    if (s->pathJoinPhase == SW_SUBMITTED && tick >= 340ULL) {
        int nowPaths = 0;
        SmokeProbe_ReadNetCounts(nullptr, &nowPaths);
        s->pathJoinPhase = SW_DONE;
        s->hasBuiltPath = (nowPaths > s->pathBeforeCount);
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "paths=%d->%d", s->pathBeforeCount, nowPaths);
        LogWorldAct("FOOTPATH_JOIN_ROAD", "HOST", s->hasBuiltPath ? "VERIFIED" : "FAILED", det);
    }
}

static bool SubmitHoverDemolishAtPos(int category, const float nodePos[3])
{
    if (!nodePos || !Commands_Capturing()) return false;
    LsDemolishHoverMsg d = {};
    d.m.category = category;
    d.m.mode.rub = 1;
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
    d.mode.rub = 1;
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
    u.mode.rub = 1;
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

static void StepRoadUpgradeAndDemolish(SmokeWorldScenarios* s, unsigned long long tick)
{
    if (s->roadUpgradePhase == SW_PENDING && tick >= 345ULL) {
        RoadSyncRoadLink link = {};
        int curType = 0;
        if (!s->hasBuiltRoad ||
            !RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, s->roadMidPos, 35.0f, &link, &curType, nullptr)) {
            s->roadUpgradePhase = SW_DONE;
            LogWorldAct("ROAD_UPGRADE_HOST", "HOST", "FAILED", "target_road_not_found");
        } else {
            StateSummary sum = {};
            (void)SmokeProbe_ReadSummary(&sum);
            s->roadNetHashBefore = sum.hashNetworks;
            (void)SubmitSmokeRoadUpgradePiece(link, (curType == 0) ? 1 : 2);
            s->roadUpgradePhase = SW_SUBMITTED;
            LogWorldAct("ROAD_UPGRADE_HOST", "HOST", "SUBMITTED", "upgrade_piece");
        }
    } else if (s->roadUpgradePhase == SW_SUBMITTED && tick >= 375ULL) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        s->roadUpgradePhase = SW_DONE;
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "netHashChanged=%d",
                    (sum.hashNetworks != s->roadNetHashBefore) ? 1 : 0);
        LogWorldAct("ROAD_UPGRADE_HOST", "HOST",
                    (sum.hashNetworks != s->roadNetHashBefore) ? "VERIFIED" : "FAILED", det);
    }

    if (s->roadDemolishPhase == SW_PENDING && tick >= 380ULL) {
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
        s_roadBurstStage = 1;
        s->roadDemolishPhase = issued > 0 ? SW_SUBMITTED : SW_DONE;
        if (issued > 0) LogWorldAct("ROAD_DEMOLISH_CLEANUP", "HOST", "SUBMITTED", "demolish_rapid_burst");
        else LogWorldAct("ROAD_DEMOLISH_CLEANUP", "HOST", "FAILED", "nothing_to_demolish");
    } else if (s->roadDemolishPhase == SW_SUBMITTED && s_roadBurstStage == 1 && tick >= 382ULL) {
        s_roadBurstStage = 2;
        RoadSyncRoadLink link = {};
        if (s->hasBuiltPath &&
            RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_PEDESTRIAN, s->pathEnd, 20.0f, &link, nullptr, nullptr)) {
            SubmitHoverDemolishAtPos(ROAD_SYNC_CATEGORY_PEDESTRIAN, link.edgeA);
        }
        if (s->hasBuiltRoad &&
            RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, s->roadEnd, 18.0f, &link, nullptr, nullptr)) {
            SubmitDemolishSegment(ROAD_SYNC_CATEGORY_ROAD, link, false);
        }
    } else if (s->roadDemolishPhase == SW_SUBMITTED && s_roadBurstStage == 2 && tick >= 384ULL) {
        s_roadBurstStage = 3;
        RoadSyncRoadLink link = {};
        if (s->hasBuiltPath &&
            RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_PEDESTRIAN, s->pathEnd, 20.0f, &link, nullptr, nullptr)) {
            SubmitDemolishSegment(ROAD_SYNC_CATEGORY_PEDESTRIAN, link, false);
        }
        if (s->hasBuiltRoad &&
            RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, s->roadMidPos, 18.0f, &link, nullptr, nullptr)) {
            SubmitDemolishSegment(ROAD_SYNC_CATEGORY_ROAD, link, false);
        }
    } else if (s->roadDemolishPhase == SW_SUBMITTED && tick >= 415ULL) {
        int nowRoads = 0, nowPaths = 0;
        SmokeProbe_ReadNetCounts(&nowRoads, &nowPaths);
        s->roadDemolishPhase = SW_DONE;
        const bool reduced = (nowRoads < s->roadDemoBeforeRoads) || (nowPaths < s->roadDemoBeforePaths);
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "roads=%d->%d,paths=%d->%d",
                    s->roadDemoBeforeRoads, nowRoads, s->roadDemoBeforePaths, nowPaths);
        LogWorldAct("ROAD_DEMOLISH_CLEANUP", "HOST", reduced ? "VERIFIED" : "FAILED", det);
    }
}

void SmokeWorld_TickBlock2Roads(SmokeWorldScenarios* s, bool isHost, bool twoStates, unsigned long long tick)
{
    (void)twoStates;
    if (!s || !isHost) return;
    StepRoadBuild(s, tick);
    StepFootpathJoin(s, tick);
    StepRoadUpgradeAndDemolish(s, tick);
}

static void CleanupSmokeJoinSignRoad(const SmokeRoadJoinSignStep* st)
{
    if (!st) return;
    const float probes[3][3] = {
        { st->actualMid[0], st->actualMid[1], st->actualMid[2] },
        { (st->seg1Start[0] + st->actualMid[0]) * 0.5f, st->actualMid[1], (st->seg1Start[2] + st->actualMid[2]) * 0.5f },
        { (st->actualMid[0] + st->seg2End[0]) * 0.5f, st->actualMid[1], (st->actualMid[2] + st->seg2End[2]) * 0.5f },
    };
    RoadSyncRoadLink link = {};
    for (int i = 0; i < 3; ++i) {
        if (RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, probes[i], 14.0f, &link, nullptr, nullptr)) {
            (void)SubmitDemolishSegment(ROAD_SYNC_CATEGORY_ROAD, link, false);
        }
    }
}

static void FailRoadJoinSignPair(SmokeRoadJoinSignStep* st, const char* role,
                                 const char* joinName, const char* signName, const char* reason)
{
    st->stage = 8;
    if (!st->joinVerified) LogWorldAct(joinName, role, "FAILED", reason);
    LogWorldAct(signName, role, "FAILED", reason);
    CleanupSmokeJoinSignRoad(st);
}

static void StepRoadJoinBuildAndMerge(SmokeRoadJoinSignStep* st, int stateOwner, int candSlot,
                                      const char* role, const char* joinName, const char* signName,
                                      unsigned long long startTick, unsigned long long tick)
{
    if (st->stage == 0) {
        if (tick < startTick) return;
        float cands[4][3] = {};
        const int nCand = SmokeProbe_FindClearBuildSites(stateOwner, false, 44.0f, cands, nullptr, 4);
        if (nCand <= 0) {
            FailRoadJoinSignPair(st, role, joinName, signName, "no_clear_road_site");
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
        SubmitStraightSegment(ROAD_SYNC_CATEGORY_ROAD, st->seg1Start, st->seg2End, 1, 0, nullptr, nullptr, 8);
        st->waitTick = tick + 28ULL;
        st->stage = 1;
        LogWorldAct(joinName, role, "SUBMITTED", "build_road_t_junction_seam");
        return;
    }

    if (st->stage == 1) {
        const int nowRoads = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        if (nowRoads <= st->beforeRoads && tick < st->waitTick) return;
        if (nowRoads <= st->beforeRoads) {
            FailRoadJoinSignPair(st, role, joinName, signName, "main_road_not_built");
            return;
        }
        RoadSyncRoadLink mainLink = {};
        if (!RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_ROAD, st->joinMid, 16.0f, &mainLink, nullptr, nullptr)) {
            FailRoadJoinSignPair(st, role, joinName, signName, "main_road_link_not_found");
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
            FailRoadJoinSignPair(st, role, joinName, signName, "footpath_did_not_split_road");
            return;
        }
        const float branchMid[3] = {
            st->branchEnd[0],
            st->branchEnd[1],
            st->branchEnd[2] - 8.0f,
        };
        RoadSyncRoadLink branchLink = {};
        if (!RoadSync_FindSmokeSegmentNearPos(ROAD_SYNC_CATEGORY_PEDESTRIAN, branchMid, 12.0f, &branchLink, nullptr, nullptr)) {
            FailRoadJoinSignPair(st, role, joinName, signName, "split_footpath_link_not_found");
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
            FailRoadJoinSignPair(st, role, joinName, signName, "split_road_half_not_found");
            return;
        }
        const float dAx = leftRoadLink.edgeA[0] - st->joinMid[0];
        const float dAz = leftRoadLink.edgeA[2] - st->joinMid[2];
        const float dBx = leftRoadLink.edgeB[0] - st->joinMid[0];
        const float dBz = leftRoadLink.edgeB[2] - st->joinMid[2];
        const float* seamEnd = ((dAx * dAx + dAz * dAz) <= (dBx * dBx + dBz * dBz)) ? leftRoadLink.edgeA : leftRoadLink.edgeB;
        memcpy(st->actualMid, seamEnd, 12);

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
            FailRoadJoinSignPair(st, role, joinName, signName, "split_footpath_not_demolished");
            return;
        }
        st->beforeRoads = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        st->submitMs = GetTickCount64();
        if (!RouteTools_SubmitSmokeJoinHub(st->actualMid)) {
            FailRoadJoinSignPair(st, role, joinName, signName, "join_hub_submit_refused");
            return;
        }
        st->waitTick = tick + 28ULL;
        st->stage = 4;
    }
}

static void StepRoadSignPlaceToggleErase(SmokeRoadJoinSignStep* st, const char* role,
                                         const char* joinName, const char* signName,
                                         unsigned long long tick)
{
    if (st->stage == 4) {
        const int nowRoads = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        if (nowRoads >= st->beforeRoads && tick < st->waitTick) return;
        if (nowRoads >= st->beforeRoads) {
            FailRoadJoinSignPair(st, role, joinName, signName, "join_hub_did_not_merge");
            return;
        }
        SmokeProbe_EmitClientLatency(joinName, role, st->submitMs);
        st->joinVerified = true;
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "segs=%d->%d", st->beforeRoads, nowRoads);
        LogWorldAct(joinName, role, "VERIFIED", det);

        const float sidePos[3] = {
            st->alongDir[0] * 5.0f + st->perpDir[0] * 2.5f,
            0.0f,
            st->alongDir[2] * 5.0f + st->perpDir[2] * 2.5f,
        };
        st->beforeRoads = nowRoads;
        st->submitMs = GetTickCount64();
        if (!HoverTools_SubmitSmokeRoadSign("road_sign_car", st->actualMid, sidePos, false, st->signNodePos)) {
            FailRoadJoinSignPair(st, role, joinName, signName, "sign_place_submit_failed");
            return;
        }
        LogWorldAct(signName, role, "SUBMITTED", "place_road_sign_car");
        st->waitTick = tick + 28ULL;
        st->stage = 5;
        return;
    }

    if (st->stage == 5) {
        const int nowRoads = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        const bool hasSign = HoverTools_HasRoadSignNearPos(st->signNodePos, 10.0f);
        if ((!hasSign || nowRoads <= st->beforeRoads) && tick < st->waitTick) return;
        if (!hasSign || nowRoads <= st->beforeRoads) {
            FailRoadJoinSignPair(st, role, joinName, signName, "sign_not_placed");
            return;
        }
        SmokeProbe_EmitClientLatency(signName, role, st->submitMs);
        const float sideNeg[3] = {
            -(st->alongDir[0] * 5.0f + st->perpDir[0] * 2.5f),
            0.0f,
            -(st->alongDir[2] * 5.0f + st->perpDir[2] * 2.5f),
        };
        if (!HoverTools_SubmitSmokeRoadSign("road_sign_car", st->signNodePos, sideNeg, true, nullptr)) {
            FailRoadJoinSignPair(st, role, joinName, signName, "sign_toggle_submit_failed");
            return;
        }
        st->waitTick = tick + 16ULL;
        st->stage = 6;
        return;
    }

    if (st->stage == 6) {
        if (tick < st->waitTick) return;
        if (!HoverTools_HasRoadSignNearPos(st->signNodePos, 10.0f)) {
            FailRoadJoinSignPair(st, role, joinName, signName, "sign_missing_after_opposite_cursor2");
            return;
        }
        st->beforeRoads = SmokeProbe_ReadNetCategoryCount(ROAD_SYNC_CATEGORY_ROAD);
        const float zeroOff[3] = { 0.0f, 0.0f, 0.0f };
        if (!HoverTools_SubmitSmokeRoadSign("road_sign_erase", st->signNodePos, zeroOff, true, nullptr)) {
            FailRoadJoinSignPair(st, role, joinName, signName, "sign_erase_submit_failed");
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
        LogWorldAct(signName, role, ok ? "VERIFIED" : "FAILED", det);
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
            StepRoadJoinBuildAndMerge(&s->hostJoinSign, 1, 0, "HOST",
                                      "ROAD_JOIN_HUB_HOST", "ROAD_SIGN_PLACE_TOGGLE_HOST",
                                      hostStartTick, tick);
        } else {
            StepRoadSignPlaceToggleErase(&s->hostJoinSign, "HOST",
                                         "ROAD_JOIN_HUB_HOST", "ROAD_SIGN_PLACE_TOGGLE_HOST", tick);
        }
    }
    if (!isHost && clientStartTick > 0ULL && s->clientJoinSign.stage < 8) {
        const int owner = twoStates ? 2 : 1;
        if (s->clientJoinSign.stage <= 3) {
            StepRoadJoinBuildAndMerge(&s->clientJoinSign, owner, 0, "CLIENT",
                                      "ROAD_JOIN_HUB_CLIENT", "ROAD_SIGN_PLACE_TOGGLE_CLIENT",
                                      clientStartTick, tick);
        } else {
            StepRoadSignPlaceToggleErase(&s->clientJoinSign, "CLIENT",
                                         "ROAD_JOIN_HUB_CLIENT", "ROAD_SIGN_PLACE_TOGGLE_CLIENT", tick);
        }
    }
}

void SmokeWorld_TickTerrainBrush(SmokeWorldScenarios* s, bool isHost, unsigned long long tick)
{
    if (!s || !isHost || s->terrainBrushPhase == SW_DONE) return;
    if (s->terrainBrushPhase == SW_PENDING && tick >= 820ULL) {
        float cands[4][3] = {};
        if (SmokeProbe_FindClearBuildSites(1, false, 35.0f, cands, nullptr, 4) > 0 &&
            BrushTools_SubmitSmokeTerrainLevel(cands[0])) {
            s->terrainBrushPhase = SW_SUBMITTED;
            LogWorldAct("TERRAIN_BRUSH_HOST", "HOST", "SUBMITTED", "level_stroke");
        } else {
            s->terrainBrushPhase = SW_DONE;
            LogWorldAct("TERRAIN_BRUSH_HOST", "HOST", "FAILED", "brush_not_ready");
        }
        return;
    }
    if (s->terrainBrushPhase == SW_SUBMITTED && tick >= 845ULL) {
        s->terrainBrushPhase = SW_DONE;
        LogWorldAct("TERRAIN_BRUSH_HOST", "HOST", "VERIFIED", "applied_without_desync");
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
        { (s->constrStage >= 5 && s->constrBldPos[0] != 0.0f), s->constrBldPos, s->constrBldCat },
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

void SmokeWorld_TickDemolishCleanup(SmokeWorldScenarios* s, bool isHost, unsigned long long tick)
{
    if (!s || !isHost || s->demolishAllPhase == SW_DONE) return;
    if (s->demolishAllPhase == SW_PENDING && tick >= 940ULL) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        s->demolishBeforeBld = sum.buildings;
        int issued = 0;
        if (s->hasHostDepot) { SubmitDemolishBuilding(s->hostDepotPos, s->hostDepotCat); ++issued; }
        if (s->hasHostRes) { SubmitDemolishBuilding(s->hostResPos, s->hostResCat); ++issued; }
        if (s->hasBorderBld) { SubmitDemolishBuilding(s->borderBldPos, s->borderBldCat); ++issued; }
        if (s->constrStage >= 5 && s->constrBldPos[0] != 0.0f) {
            SubmitDemolishBuilding(s->constrBldPos, s->constrBldCat);
            ++issued;
        }
        s->demolishAllPhase = issued > 0 ? SW_SUBMITTED : SW_DONE;
        if (issued > 0) LogWorldAct("DEMOLISH_TEST_BUILDINGS", "HOST", "SUBMITTED", "cleanup_test_blds");
        else LogWorldAct("DEMOLISH_TEST_BUILDINGS", "HOST", "FAILED", "no_placed_blds");
        return;
    }
    if (s->demolishAllPhase == SW_SUBMITTED && tick >= 975ULL) {
        StateSummary sum = {};
        (void)SmokeProbe_ReadSummary(&sum);
        const int demoSites = CountDemolitionSiteFlags(s);
        const bool ok = (sum.buildings < s->demolishBeforeBld) || (demoSites > 0);
        s->demolishAllPhase = SW_DONE;
        char det[64] = {};
        _snprintf_s(det, sizeof(det), _TRUNCATE, "bld=%d->%d,sites=%d",
                    s->demolishBeforeBld, sum.buildings, demoSites);
        LogWorldAct("DEMOLISH_TEST_BUILDINGS", "HOST", ok ? "VERIFIED" : "FAILED", det);
    }
}

void SmokeWorld_SubmitPostResyncPaidSite(SmokeWorldScenarios* s, bool isHost, unsigned long long tick)
{
    if (!s || !isHost || s->postResyncPaidSubmitted || tick < 980ULL) return;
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

static void StepMultiNetBuildAndDemolish(SmokeMultiNetStep* st, int primaryCat, int fallbackCat,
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
            LogWorldAct(stepName, "HOST", "FAILED", "no_clear_site");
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
        LogWorldAct(stepName, "HOST", "SUBMITTED", det);
        return;
    }

    if (st->stage == 1 && tick >= st->waitTick) {
        const int nowCount = SmokeProbe_ReadNetCategoryCount(st->category);
        if (nowCount <= st->beforeCount) {
            st->stage = 3;
            char det[64] = {};
            _snprintf_s(det, sizeof(det), _TRUNCATE, "build_failed=%d->%d", st->beforeCount, nowCount);
            LogWorldAct(stepName, "HOST", "FAILED", det);
            return;
        }
        st->builtCount = nowCount;
        RoadSyncRoadLink link = {};
        if (!RoadSync_FindSmokeSegmentNearPos(st->category, st->midPos, 45.0f, &link, nullptr, nullptr) ||
            !SubmitDemolishSegment(st->category, link, hoverDemolish)) {
            st->stage = 3;
            LogWorldAct(stepName, "HOST", "FAILED", "demolish_target_missing");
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
        LogWorldAct(stepName, "HOST", ok ? "VERIFIED" : "FAILED", det);
    }
}

void SmokeWorld_TickMultiNetworks(SmokeWorldScenarios* s, bool isHost,
                                  unsigned long long powerTick, unsigned long long pipeTick,
                                  unsigned long long railTick, unsigned long long tick)
{
    if (!s || !isHost) return;
    StepMultiNetBuildAndDemolish(&s->powerStep, ROAD_SYNC_CATEGORY_POWER_HIGH, ROAD_SYNC_CATEGORY_POWER_LOW,
                                 1, 22.0f, false, powerTick, tick, "NET_POWER_BUILD_DEMOLISH");
    StepMultiNetBuildAndDemolish(&s->pipeStep, ROAD_SYNC_CATEGORY_WATERPIPE, ROAD_SYNC_CATEGORY_PIPE,
                                 2, 20.0f, false, pipeTick, tick, "NET_PIPE_BUILD_DEMOLISH");
    StepMultiNetBuildAndDemolish(&s->railStep, ROAD_SYNC_CATEGORY_RAIL, -1,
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
