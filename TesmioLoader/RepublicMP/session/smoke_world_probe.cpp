// SPDX-License-Identifier: GPL-3.0-only
// See smoke_world_probe.h.
#include "smoke_world_probe.h"
#include "two_states.h"
#include "../core/diag_log.h"
#include "../core/engine_rva.h"
#include "../core/safe_mem.h"
#include "../world_sync/networks/road_sync.h"
#include "../world_sync/vehicles/vehicle_soft_sync.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static const unsigned char* s_probeExeBase = nullptr;

static bool ReadPtrVecSeh(const BYTE* vecAddr, uintptr_t* outBeg, size_t* outCount)
{
    *outBeg = 0;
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
            const size_t cnt = static_cast<size_t>((end - beg) / sizeof(uintptr_t));
            if (cnt <= 65536u) {
                *outBeg = beg;
                *outCount = cnt;
                ok = true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static bool ReadBuildingIdentity(uintptr_t bld, float outPos[3], int* outCat, float* outProgress)
{
    if (!IsPointerLikeX64(bld)) return false;
    uintptr_t btype = 0;
    int cat = -1;
    float prog = 0.0f;
    float pos[3] = {};
    if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(bld + BLD_TYPE_OFFSET), &btype) ||
        !IsPointerLikeX64(btype) ||
        !SafeReadPod(reinterpret_cast<const int*>(btype + 0x368u), &cat) ||
        !SafeReadPod(reinterpret_cast<const float*>(bld + BLD_PROGRESS_OFFSET), &prog) ||
        !SafeMemcpyPod(pos, reinterpret_cast<const void*>(bld + OBJ_POS_OFFSET), sizeof(pos))) {
        return false;
    }
    if (!isfinite(pos[0]) || !isfinite(pos[1]) || !isfinite(pos[2])) return false;
    if (outPos) memcpy(outPos, pos, sizeof(pos));
    if (outCat) *outCat = cat;
    if (outProgress) *outProgress = prog;
    return true;
}

void SmokeProbe_SetExeBase(const unsigned char* exeBase)
{
    s_probeExeBase = exeBase;
}

bool SmokeProbe_ReadSummary(StateSummary* out)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    return StateHash_Compute(out);
}

void SmokeProbe_LogAct(const char* step, const char* role, const char* status,
                       int gen, unsigned long long tick, const char* detail)
{
    DiagLog_Printf("SMOKE", "[SMOKE_ACT] step=%s role=%s status=%s gen=%d tick=%llu detail=%s",
                   step ? step : "?", role ? role : "?", status ? status : "?",
                   gen, tick, detail ? detail : "");
}

void SmokeProbe_FormatParityLine(const char* tag, const char* role, unsigned long long tick,
                                 const StateSummary* summary, char* outBuf, size_t outCap)
{
    if (!outBuf || outCap == 0) return;
    if (!summary) {
        _snprintf_s(outBuf, outCap, _TRUNCATE,
                    "[SMOKE_PARITY] tag=%s role=%s tick=%llu all=0000000000000000 "
                    "bld=-1 con=-1 veh=-1 cit=-1 lines=-1 loans=-1 net=0000000000000000 rub=0/0 usd=0/0 "
                    "clk=0000000000000000 bldh=0000000000000000 conh=0000000000000000 vehh=0000000000000000 "
                    "pos=0000000000000000 cith=0000000000000000 linh=0000000000000000 loanh=0000000000000000 "
                    "rsch=0000000000000000 spc=0000000000000000",
                    tag ? tag : "?", role ? role : "?", tick);
        return;
    }
    const StateSummary& s = *summary;
    const unsigned long long allHash = StateHash_All(s);
    const double rubA = TwoStates_IsActive() ? s.rubState[0] : s.rub;
    const double rubB = TwoStates_IsActive() ? s.rubState[1] : s.rub;
    const double usdA = TwoStates_IsActive() ? s.usdState[0] : s.usd;
    const double usdB = TwoStates_IsActive() ? s.usdState[1] : s.usd;
    _snprintf_s(outBuf, outCap, _TRUNCATE,
                "[SMOKE_PARITY] tag=%s role=%s tick=%llu all=%016llX "
                "bld=%d con=%d veh=%d cit=%d lines=%d loans=%d net=%016llX rub=%.0f/%.0f usd=%.0f/%.0f "
                "clk=%016llX bldh=%016llX conh=%016llX vehh=%016llX pos=%016llX "
                "cith=%016llX linh=%016llX loanh=%016llX rsch=%016llX spc=%016llX",
                tag ? tag : "?", role ? role : "?", tick, allHash,
                s.buildings, s.constructions, s.vehicles, s.citizens,
                s.lines, s.loans, s.hashNetworks, rubA, rubB, usdA, usdB,
                s.hashClock, s.hashBuildings, s.hashConstructions, s.hashVehicles, s.hashVehiclesPos,
                s.hashCitizens, s.hashLines, s.hashLoans, s.hashResearch, s.hashSpace);
}

void SmokeProbe_LogParity(const char* tag, const char* role, unsigned long long tick)
{
    StateSummary s = {};
    char line[768] = {};
    const bool ok = StateHash_Compute(&s);
    SmokeProbe_FormatParityLine(tag, role, tick, ok ? &s : nullptr, line, sizeof(line));
    DiagLog_Printf("SMOKE", "%s", line);
}

void SmokeProbe_EmitClientLatency(const char* step, const char* role, unsigned long long submitMs)
{
    if (!step || !role || strcmp(role, "CLIENT") != 0 || submitMs == 0ULL) return;
    const ULONGLONG applyMs = GetTickCount64();
    const ULONGLONG latencyMs = (applyMs >= submitMs) ? (applyMs - submitMs) : 0ULL;
    DiagLog_Printf("SMOKE",
                   "[SMOKE_LATENCY] step=%s role=CLIENT submit_ms=%llu apply_ms=%llu latency_ms=%llu",
                   step, submitMs, static_cast<unsigned long long>(applyMs),
                   static_cast<unsigned long long>(latencyMs));
}

void SmokeProbe_ReadNetCounts(int* outRoads, int* outPaths)
{
    if (outRoads) *outRoads = -1;
    if (outPaths) *outPaths = -1;
    if (!s_probeExeBase) return;
    const __int64 thisPtr = reinterpret_cast<__int64>(s_probeExeBase + WORLD_RVA);
    if (outRoads) *outRoads = RoadSync_SegmentCount(thisPtr, ROAD_SYNC_CATEGORY_ROAD);
    if (outPaths) *outPaths = RoadSync_SegmentCount(thisPtr, ROAD_SYNC_CATEGORY_PEDESTRIAN);
}

int SmokeProbe_ReadNetCategoryCount(int category)
{
    if (!s_probeExeBase) return -1;
    const __int64 thisPtr = reinterpret_cast<__int64>(s_probeExeBase + WORLD_RVA);
    return RoadSync_SegmentCount(thisPtr, category);
}

static bool ReadRoadSegmentMidpoint(uintptr_t seg, float outMid[3])
{
    if (!IsPointerLikeX64(seg) || !outMid) return false;
    uintptr_t n0 = 0;
    uintptr_t n1 = 0;
    float p0[3] = {};
    float p1[3] = {};
    if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(seg + 0x20u), &n0) ||
        !SafeReadPod(reinterpret_cast<const uintptr_t*>(seg + 0x28u), &n1) ||
        !IsPointerLikeX64(n0) || !IsPointerLikeX64(n1) ||
        !SafeMemcpyPod(p0, reinterpret_cast<const void*>(n0 + 4u), sizeof(p0)) ||
        !SafeMemcpyPod(p1, reinterpret_cast<const void*>(n1 + 4u), sizeof(p1))) {
        return false;
    }
    float mid[3] = {
        (p0[0] + p1[0]) * 0.5f,
        (p0[1] + p1[1]) * 0.5f,
        (p0[2] + p1[2]) * 0.5f,
    };
    uintptr_t ptsRange[2] = {};
    if (SafeMemcpyPod(ptsRange, reinterpret_cast<const void*>(seg + 0x08u), sizeof(ptsRange)) &&
        IsPointerLikeX64(ptsRange[0]) && ptsRange[1] > ptsRange[0] &&
        ((ptsRange[1] - ptsRange[0]) % sizeof(RoadSyncPoint)) == 0u) {
        const size_t cnt = static_cast<size_t>((ptsRange[1] - ptsRange[0]) / sizeof(RoadSyncPoint));
        if (cnt > 0u && cnt <= static_cast<size_t>(ROAD_SYNC_MAX_POINTS)) {
            float ptPos[3] = {};
            if (SafeMemcpyPod(ptPos, reinterpret_cast<const void*>(ptsRange[0] + (cnt / 2u) * sizeof(RoadSyncPoint)),
                              sizeof(ptPos))) {
                memcpy(mid, ptPos, sizeof(mid));
            }
        }
    }
    if (!isfinite(mid[0]) || !isfinite(mid[1]) || !isfinite(mid[2])) return false;
    memcpy(outMid, mid, sizeof(mid));
    return true;
}

static bool ReadRoadSegmentsVec(uintptr_t* outBeg, size_t* outCount)
{
    *outBeg = 0;
    *outCount = 0;
    if (!s_probeExeBase) return false;
    uintptr_t mgr = 0;
    if (!SafeReadPod(s_probeExeBase + WORLD_RVA + WORLD_ROAD_MANAGER_OFFSET, &mgr) ||
        !IsPointerLikeX64(mgr)) {
        return false;
    }
    return ReadPtrVecSeh(reinterpret_cast<const BYTE*>(mgr + 0x2B0u), outBeg, outCount);
}

int SmokeProbe_CountRoadSegsNearPos(const float nearPos[3], float maxDistXZ)
{
    if (!nearPos || maxDistXZ <= 0.0f) return -1;
    uintptr_t beg = 0;
    size_t count = 0;
    if (!ReadRoadSegmentsVec(&beg, &count)) return -1;
    const float maxSq = maxDistXZ * maxDistXZ;
    int matches = 0;
    for (size_t i = 0; i < count; ++i) {
        uintptr_t seg = 0;
        float mid[3] = {};
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + i * sizeof(uintptr_t)), &seg) ||
            !ReadRoadSegmentMidpoint(seg, mid)) {
            continue;
        }
        const float dx = mid[0] - nearPos[0];
        const float dz = mid[2] - nearPos[2];
        if ((dx * dx + dz * dz) <= maxSq) {
            ++matches;
        }
    }
    return matches;
}

bool SmokeProbe_ReadRoadConstrSiteAtPos(const float nearPos[3], float maxDistXZ,
                                        SmokeRoadConstrSiteInfo* outInfo)
{
    if (outInfo) memset(outInfo, 0, sizeof(*outInfo));
    if (!nearPos || maxDistXZ <= 0.0f || !outInfo) return false;
    uintptr_t beg = 0;
    size_t count = 0;
    if (!ReadRoadSegmentsVec(&beg, &count) || count == 0u) return false;
    float bestD2 = maxDistXZ * maxDistXZ;
    bool found = false;
    SmokeRoadConstrSiteInfo best = {};
    for (size_t i = count; i > 0u; --i) {
        uintptr_t seg = 0;
        uintptr_t sitePtr = 0;
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + (i - 1u) * sizeof(uintptr_t)), &seg) ||
            !IsPointerLikeX64(seg) ||
            !SafeReadPod(reinterpret_cast<const uintptr_t*>(seg + 0x138u), &sitePtr) ||
            !IsPointerLikeX64(sitePtr)) {
            continue;
        }
        float mid[3] = {};
        if (!ReadRoadSegmentMidpoint(seg, mid)) {
            if (!SafeMemcpyPod(mid, reinterpret_cast<const void*>(sitePtr + OBJ_POS_OFFSET), sizeof(mid)) ||
                !isfinite(mid[0]) || !isfinite(mid[2])) {
                continue;
            }
        }
        const float dx = mid[0] - nearPos[0];
        const float dz = mid[2] - nearPos[2];
        const float d2 = dx * dx + dz * dz;
        if (d2 > bestD2) continue;
        unsigned char payRub = 0;
        unsigned char payUsd = 0;
        unsigned char autoStop = 0;
        if (!SafeReadPod(reinterpret_cast<const unsigned char*>(sitePtr + BLD_PAY_RUB_OFFSET), &payRub) ||
            !SafeReadPod(reinterpret_cast<const unsigned char*>(sitePtr + BLD_PAY_USD_OFFSET), &payUsd) ||
            !SafeReadPod(reinterpret_cast<const unsigned char*>(sitePtr + 0x879u), &autoStop)) {
            continue;
        }
        bestD2 = d2;
        best.sitePtr = static_cast<unsigned long long>(sitePtr);
        best.payRub = payRub;
        best.payUsd = payUsd;
        best.autoStop = autoStop;
        best.ownerSlot = TwoStates_GetBuildingOwnerSlot(reinterpret_cast<const BYTE*>(sitePtr));
        found = true;
    }
    if (found) *outInfo = best;
    return found;
}

static bool ContainsInsensitiveAscii(const char* haystack, const char* needle)
{
    if (!haystack || !needle || !needle[0]) return false;
    const size_t nlen = strlen(needle);
    const size_t hlen = strlen(haystack);
    if (nlen > hlen) return false;
    for (size_t i = 0; i + nlen <= hlen; ++i) {
        size_t j = 0;
        for (; j < nlen; ++j) {
            if (tolower(static_cast<unsigned char>(haystack[i + j])) !=
                tolower(static_cast<unsigned char>(needle[j]))) {
                break;
            }
        }
        if (j == nlen) return true;
    }
    return false;
}

static bool ScanMenuPass(uintptr_t beg, size_t count, const char* const* preferredNames, int nameCount,
                         unsigned fallbackCategory, int pass, char* outName, size_t outCap)
{
    constexpr size_t kMenuStride = 0x2D0u;
    for (size_t i = 0; i < count; ++i) {
        const uintptr_t rec = beg + i * kMenuStride;
        char cand[64] = {};
        if (!SafeMemcpyPod(cand, reinterpret_cast<const void*>(rec), sizeof(cand) - 1u) || !cand[0]) continue;
        cand[sizeof(cand) - 1u] = '\0';
        uintptr_t btype = 0;
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(rec + 0x48u), &btype) ||
            !IsPointerLikeX64(btype)) {
            continue;
        }
        int cat = -1;
        if (!SafeReadPod(reinterpret_cast<const int*>(btype + 0x368u), &cat)) continue;

        if (pass < 2 && preferredNames) {
            for (int k = 0; k < nameCount; ++k) {
                if (!preferredNames[k]) continue;
                const bool hit = (pass == 0)
                    ? (_stricmp(cand, preferredNames[k]) == 0)
                    : ContainsInsensitiveAscii(cand, preferredNames[k]);
                if (hit) {
                    strncpy_s(outName, outCap, cand, _TRUNCATE);
                    return true;
                }
            }
        } else if (pass == 2 && fallbackCategory != 0xFFFFFFFFu &&
                   static_cast<unsigned>(cat) == fallbackCategory) {
            strncpy_s(outName, outCap, cand, _TRUNCATE);
            return true;
        }
    }
    return false;
}

static bool ReadMenuRange(uintptr_t* outBeg, size_t* outCount)
{
    *outBeg = 0;
    *outCount = 0;
    if (!s_probeExeBase) return false;
    constexpr size_t kMenuOffset = 0xD320u;
    constexpr size_t kMenuStride = 0x2D0u;
    uintptr_t range[2] = {};
    if (!SafeMemcpyPod(range, s_probeExeBase + WORLD_RVA + kMenuOffset, sizeof(range))) return false;
    const uintptr_t beg = range[0];
    const uintptr_t end = range[1];
    if (!IsPointerLikeX64(beg) || end <= beg || ((end - beg) % kMenuStride) != 0u) return false;
    const size_t count = static_cast<size_t>((end - beg) / kMenuStride);
    if (count == 0 || count > 4096u) return false;
    *outBeg = beg;
    *outCount = count;
    return true;
}

bool SmokeProbe_FindBuildingTypeInMenu(const char* const* preferredNames, int nameCount,
                                       unsigned fallbackCategory, char* outName, size_t outCap)
{
    if (!outName || outCap < 2u) return false;
    outName[0] = '\0';
    uintptr_t beg = 0;
    size_t count = 0;
    if (!ReadMenuRange(&beg, &count)) return false;

    for (int pass = 0; pass < 3; ++pass) {
        if (ScanMenuPass(beg, count, preferredNames, nameCount, fallbackCategory, pass, outName, outCap)) {
            return true;
        }
    }
    return false;
}

static bool FindResidentialTypeInMenuEx(bool pickSmallest, char* outName, size_t outCap)
{
    if (!outName || outCap < 2u) return false;
    outName[0] = '\0';
    uintptr_t beg = 0;
    size_t count = 0;
    if (!ReadMenuRange(&beg, &count)) return false;

    constexpr size_t kMenuStride = 0x2D0u;
    constexpr int kBldCatResidential = 2;
    constexpr int kBldSubtypeDormHotel = 1;
    const float minFlats = pickSmallest ? 2.0f : 6.0f;
    float bestFlatsPreferred = 1e9f;
    char bestNamePreferred[64] = {};
    float bestFlatsFallback = 1e9f;
    char bestNameFallback[64] = {};
    for (size_t i = 0; i < count; ++i) {
        const uintptr_t rec = beg + i * kMenuStride;
        char cand[64] = {};
        if (!SafeMemcpyPod(cand, reinterpret_cast<const void*>(rec), sizeof(cand) - 1u) || !cand[0]) continue;
        cand[sizeof(cand) - 1u] = '\0';
        uintptr_t btype = 0;
        uintptr_t resSpec = 0;
        int cat = -1;
        int subtype = -1;
        float maxFlatsF = 0.0f;
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(rec + 0x48u), &btype) ||
            !IsPointerLikeX64(btype) ||
            !SafeReadPod(reinterpret_cast<const int*>(btype + BLD_TYPE_CAT_OFF), &cat) ||
            cat != kBldCatResidential ||
            !SafeReadPod(reinterpret_cast<const int*>(btype + BLD_TYPE_SUBTYPE_OFF), &subtype) ||
            subtype == kBldSubtypeDormHotel ||
            !SafeReadPod(reinterpret_cast<const uintptr_t*>(btype + BLD_TYPE_RES_SPEC_PTR_OFF), &resSpec) ||
            !IsPointerLikeX64(resSpec) ||
            !SafeReadPod(reinterpret_cast<const float*>(resSpec + RES_SPEC_MAX_FLATS_FLOAT_OFF), &maxFlatsF)) {
            continue;
        }
        if (!isfinite(maxFlatsF) || maxFlatsF < minFlats || maxFlatsF > 250.0f) continue;
        if (!pickSmallest && maxFlatsF >= 14.0f && maxFlatsF < bestFlatsPreferred) {
            bestFlatsPreferred = maxFlatsF;
            strncpy_s(bestNamePreferred, cand, _TRUNCATE);
        }
        if (maxFlatsF < bestFlatsFallback) {
            bestFlatsFallback = maxFlatsF;
            strncpy_s(bestNameFallback, cand, _TRUNCATE);
        }
    }
    const char* chosen = (!pickSmallest && bestNamePreferred[0]) ? bestNamePreferred : bestNameFallback;
    if (!chosen[0]) return false;
    strncpy_s(outName, outCap, chosen, _TRUNCATE);
    return true;
}

bool SmokeProbe_FindResidentialTypeInMenu(char* outName, size_t outCap)
{
    return FindResidentialTypeInMenuEx(false, outName, outCap);
}

bool SmokeProbe_FindSmallestResidentialTypeInMenu(char* outName, size_t outCap)
{
    return FindResidentialTypeInMenuEx(true, outName, outCap);
}

static bool IsPosClearInVec(const BYTE* vecAddr, float x, float z, float minClearSq)
{
    uintptr_t beg = 0;
    size_t count = 0;
    if (!ReadPtrVecSeh(vecAddr, &beg, &count)) return true;
    for (size_t i = 0; i < count; ++i) {
        uintptr_t bld = 0;
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + i * sizeof(uintptr_t)), &bld) ||
            !IsPointerLikeX64(bld)) {
            continue;
        }
        float pos[3] = {};
        if (!SafeMemcpyPod(pos, reinterpret_cast<const void*>(bld + OBJ_POS_OFFSET), sizeof(pos))) continue;
        const float dx = pos[0] - x;
        const float dz = pos[2] - z;
        if ((dx * dx + dz * dz) < minClearSq) return false;
    }
    return true;
}

static bool IsFlatDryTerrainAt(float x, float z, float* outY)
{
    float h = 0.0f;
    if (!TwoStates_SampleTerrainHeight(x, z, &h)) return false;
    if (h < 2.5f || h > 350.0f) return false;
    static const float kDx[4] = { 20.0f, -20.0f, 0.0f, 0.0f };
    static const float kDz[4] = { 0.0f, 0.0f, 20.0f, -20.0f };
    for (int i = 0; i < 4; ++i) {
        float hi = 0.0f;
        if (!TwoStates_SampleTerrainHeight(x + kDx[i], z + kDz[i], &hi)) return false;
        if (hi < 2.0f || fabsf(hi - h) > 1.25f) return false;
    }
    if (outY) *outY = h;
    return true;
}

static bool IsCandidateBuildPosValid(float x, float y, float z, int stateOwner, bool inBorderZone, float minClearance)
{
    if (!isfinite(x) || !isfinite(y) || !isfinite(z)) return false;
    if (fabsf(x) > 8500.0f || fabsf(z) > 8500.0f || y < 1.5f || y > 400.0f) return false;
    if (TwoStates_IsActive()) {
        const int zone = TwoStates_GetZoneAt(x, z);
        if (inBorderZone) {
            if (zone != 0) return false;
            if (TwoStates_GetBorderHalfWidth() > 30.0f &&
                (TwoStates_GetZoneAt(x - 20.0f, z) != 0 || TwoStates_GetZoneAt(x + 20.0f, z) != 0)) {
                return false;
            }
        } else {
            if (zone != stateOwner) return false;
        }
    }
    const float minSq = minClearance * minClearance;
    if (!IsPosClearInVec(s_probeExeBase + VEC_BUILDINGS_BEGIN_RVA, x, z, minSq)) return false;
    if (!IsPosClearInVec(s_probeExeBase + VEC_CONSTRUCTIONS_BEGIN_RVA, x, z, minSq)) return false;
    static const int kBlockedNetCats[] = {
        ROAD_SYNC_CATEGORY_ROAD,
        ROAD_SYNC_CATEGORY_PEDESTRIAN,
        ROAD_SYNC_CATEGORY_RAIL,
        ROAD_SYNC_CATEGORY_SECOND_ROAD,
        ROAD_SYNC_CATEGORY_FACTORYCONN,
        ROAD_SYNC_CATEGORY_POWER_HIGH,
        ROAD_SYNC_CATEGORY_WATERPIPE,
    };
    const float candPos[3] = { x, y, z };
    RoadSyncRoadLink dummyLink = {};
    for (int cat : kBlockedNetCats) {
        if (RoadSync_FindSmokeSegmentNearPos(cat, candPos, 22.0f, &dummyLink, nullptr, nullptr)) {
            return false;
        }
    }
    return true;
}

static void TryAppendBuildCandidate(float cx, float cy, float cz, int stateOwner, bool inBorderZone,
                                    float minClearance, bool hasTerrainSampler,
                                    float outSites[][3], int* ioFound, int maxSites)
{
    if (*ioFound >= maxSites) return;
    if (hasTerrainSampler && !IsFlatDryTerrainAt(cx, cz, &cy)) return;
    if (!IsCandidateBuildPosValid(cx, cy, cz, stateOwner, inBorderZone, minClearance)) return;
    for (int prev = 0; prev < *ioFound; ++prev) {
        const float dx = outSites[prev][0] - cx;
        const float dz = outSites[prev][2] - cz;
        if ((dx * dx + dz * dz) < (80.0f * 80.0f)) return;
    }
    outSites[*ioFound][0] = cx;
    outSites[*ioFound][1] = cy;
    outSites[*ioFound][2] = cz;
    ++(*ioFound);
}

static bool FindAnchorInTerritory(int stateOwner, bool inBorderZone, float outAnchor[3], float outPerp[3])
{
    RoadSyncRoadLink dummy = {};
    if (RoadSync_FindSmokeSampleSegment(ROAD_SYNC_CATEGORY_ROAD, stateOwner, inBorderZone,
                                        &dummy, outAnchor, outPerp, nullptr, nullptr)) {
        return true;
    }
    if (RoadSync_FindSmokeSampleSegment(ROAD_SYNC_CATEGORY_ROAD, 0, false,
                                        &dummy, outAnchor, outPerp, nullptr, nullptr)) {
        if (inBorderZone) {
            outAnchor[0] = 0.0f;
            outPerp[0] = 0.0f;
            outPerp[1] = 0.0f;
            outPerp[2] = 1.0f;
            return true;
        }
    }
    uintptr_t beg = 0;
    size_t count = 0;
    if (ReadPtrVecSeh(s_probeExeBase + VEC_BUILDINGS_BEGIN_RVA, &beg, &count)) {
        for (size_t i = 0; i < count; ++i) {
            uintptr_t bld = 0;
            float pos[3] = {};
            if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + i * sizeof(uintptr_t)), &bld) ||
                !ReadBuildingIdentity(bld, pos, nullptr, nullptr)) {
                continue;
            }
            if (!TwoStates_IsActive() || TwoStates_GetZoneAt(pos[0], pos[2]) == (inBorderZone ? 0 : stateOwner)) {
                memcpy(outAnchor, pos, sizeof(pos));
                outPerp[0] = 1.0f;
                outPerp[1] = 0.0f;
                outPerp[2] = 0.0f;
                return true;
            }
        }
    }
    return false;
}

int SmokeProbe_FindClearBuildSites(int stateOwner, bool inBorderZone, float minClearance,
                                   float outSites[][3], float outDir[3], int maxSites)
{
    if (!s_probeExeBase || !outSites || maxSites <= 0) return 0;
    float anchor[3] = {};
    float perp[3] = { 1.0f, 0.0f, 0.0f };
    float probeY = 0.0f;
    const bool hasTerrainSampler = TwoStates_SampleTerrainHeight(0.0f, 0.0f, &probeY);
    const bool hasAnchor = FindAnchorInTerritory(stateOwner, inBorderZone, anchor, perp);
    if (outDir) memcpy(outDir, perp, 12);

    int found = 0;
    if (hasAnchor) {
        const float along[3] = { -perp[2], 0.0f, perp[0] };
        static const float kPerpDists[] = { 28.0f, -28.0f, 44.0f, -44.0f, 64.0f, -64.0f, 88.0f, -88.0f };
        static const float kAlongDists[] = { 0.0f, 28.0f, -28.0f, 56.0f, -56.0f };
        for (float ad : kAlongDists) {
            for (float pd : kPerpDists) {
                if (found >= maxSites) return found;
                TryAppendBuildCandidate(anchor[0] + perp[0] * pd + along[0] * ad,
                                        anchor[1],
                                        anchor[2] + perp[2] * pd + along[2] * ad,
                                        stateOwner, inBorderZone, minClearance, hasTerrainSampler,
                                        outSites, &found, maxSites);
            }
        }
    }

    if (found < maxSites && hasTerrainSampler) {
        static const float kBorderXs[] = { 0.0f, -90.0f, 90.0f, -150.0f, 150.0f };
        static const float kWestXs[] = { -900.0f, -1300.0f, -1800.0f, -2400.0f, -3200.0f, -600.0f };
        static const float kEastXs[] = { 900.0f, 1300.0f, 1800.0f, 2400.0f, 3200.0f, 600.0f };
        static const float kBorderZs[] = { 0.0f, 400.0f, -400.0f, 900.0f, -900.0f, 1500.0f, -1500.0f, 2200.0f, -2200.0f, 3000.0f, -3000.0f };
        static const float kSideZs[] = { 0.0f, 400.0f, -400.0f, 900.0f, -900.0f, 1600.0f, -1600.0f, 2400.0f, -2400.0f };
        const float* xs = inBorderZone ? kBorderXs : ((stateOwner == 1) ? kWestXs : kEastXs);
        const size_t xCount = inBorderZone
            ? (sizeof(kBorderXs) / sizeof(kBorderXs[0]))
            : (sizeof(kWestXs) / sizeof(kWestXs[0]));
        const float* zs = inBorderZone ? kBorderZs : kSideZs;
        const size_t zCount = inBorderZone
            ? (sizeof(kBorderZs) / sizeof(kBorderZs[0]))
            : (sizeof(kSideZs) / sizeof(kSideZs[0]));
        for (size_t zi = 0; zi < zCount && found < maxSites; ++zi) {
            for (size_t xi = 0; xi < xCount && found < maxSites; ++xi) {
                TryAppendBuildCandidate(xs[xi], 20.0f, zs[zi], stateOwner, inBorderZone,
                                        minClearance, true, outSites, &found, maxSites);
            }
        }
    }
    return found;
}

static bool FindBuildingNearInVec(const BYTE* vecAddr, const float nearPos[3], float maxDistSq,
                                  float outPos[3], int* outCategory)
{
    uintptr_t beg = 0;
    size_t count = 0;
    if (!ReadPtrVecSeh(vecAddr, &beg, &count)) return false;
    float bestD2 = maxDistSq;
    bool hit = false;
    for (size_t i = count; i > 0; --i) {
        uintptr_t bld = 0;
        float pos[3] = {};
        int cat = -1;
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + (i - 1u) * sizeof(uintptr_t)), &bld) ||
            !ReadBuildingIdentity(bld, pos, &cat, nullptr)) {
            continue;
        }
        const float dx = pos[0] - nearPos[0];
        const float dz = pos[2] - nearPos[2];
        const float d2 = dx * dx + dz * dz;
        if (d2 <= bestD2) {
            bestD2 = d2;
            if (outPos) memcpy(outPos, pos, sizeof(pos));
            if (outCategory) *outCategory = cat;
            hit = true;
        }
    }
    return hit;
}

bool SmokeProbe_FindNewestBuildingNear(const float nearPos[3], float maxDistXZ,
                                       float outPos[3], int* outCategory)
{
    if (!s_probeExeBase || !nearPos) return false;
    const float maxSq = maxDistXZ * maxDistXZ;
    if (FindBuildingNearInVec(s_probeExeBase + VEC_BUILDINGS_BEGIN_RVA, nearPos, maxSq, outPos, outCategory)) {
        return true;
    }
    return FindBuildingNearInVec(s_probeExeBase + VEC_CONSTRUCTIONS_BEGIN_RVA, nearPos, maxSq, outPos, outCategory);
}

bool SmokeProbe_FindOwnedBuildingForSetting(int stateOwner, float outPos[3], int* outCategory,
                                            unsigned long long* outWorkersWord)
{
    if (!s_probeExeBase || !outPos || !outCategory || !outWorkersWord) return false;
    uintptr_t beg = 0;
    size_t count = 0;
    if (!ReadPtrVecSeh(s_probeExeBase + VEC_BUILDINGS_BEGIN_RVA, &beg, &count)) return false;
    const bool twoStatesActive = TwoStates_IsActive();
    for (size_t i = 0; i < count; ++i) {
        uintptr_t bld = 0;
        float pos[3] = {};
        int cat = -1;
        float prog = 0.0f;
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + i * sizeof(uintptr_t)), &bld) ||
            !ReadBuildingIdentity(bld, pos, &cat, &prog) ||
            prog < 1.0f || cat == 0x14) {
            continue;
        }
        if (twoStatesActive &&
            TwoStates_GetBuildingOwner(TwoStates_BuildingPosKey(pos[0], pos[2]), pos[0], pos[2]) != stateOwner) {
            continue;
        }
        unsigned long long word = 0;
        if (!SafeReadPod(reinterpret_cast<const unsigned long long*>(bld + 0xDECu), &word)) continue;
        memcpy(outPos, pos, sizeof(pos));
        *outCategory = cat;
        *outWorkersWord = word;
        return true;
    }
    return false;
}

static uintptr_t FindBuildingPtrInVec(const BYTE* vecAddr, const float pos[3], int category,
                                      float maxDistXZ, float maxDistY)
{
    uintptr_t beg = 0;
    size_t count = 0;
    if (!ReadPtrVecSeh(vecAddr, &beg, &count)) return 0;
    uintptr_t best = 0;
    float bestD2 = (maxDistXZ * maxDistXZ) * 2.0f + 1.0f;
    for (size_t i = 0; i < count; ++i) {
        uintptr_t bld = 0;
        float bpos[3] = {};
        int cat = -1;
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + i * sizeof(uintptr_t)), &bld) ||
            !ReadBuildingIdentity(bld, bpos, &cat, nullptr)) {
            continue;
        }
        if (cat != category && category != -1) continue;
        const float dx = fabsf(bpos[0] - pos[0]);
        const float dz = fabsf(bpos[2] - pos[2]);
        const float dy = fabsf(bpos[1] - pos[1]);
        if (dx <= maxDistXZ && dz <= maxDistXZ && dy <= maxDistY) {
            const float d2 = dx * dx + dz * dz;
            if (d2 < bestD2) {
                bestD2 = d2;
                best = bld;
            }
        }
    }
    return best;
}

unsigned long long SmokeProbe_FindBuildingPtrAtPos(const float pos[3], int category)
{
    if (!s_probeExeBase || !pos) return 0ULL;
    uintptr_t bld = FindBuildingPtrInVec(s_probeExeBase + VEC_BUILDINGS_BEGIN_RVA, pos, category, 1.0f, 2.0f);
    if (!bld) {
        bld = FindBuildingPtrInVec(s_probeExeBase + VEC_CONSTRUCTIONS_BEGIN_RVA, pos, category, 1.0f, 2.0f);
    }
    return static_cast<unsigned long long>(bld);
}

bool SmokeProbe_ReadBuildingCitizenCount(unsigned long long bldPtr, int* outCount)
{
    if (outCount) *outCount = 0;
    if (!IsPointerLikeX64(static_cast<uintptr_t>(bldPtr))) return false;
    uintptr_t cVec[2] = {};
    if (!SafeMemcpyPod(cVec, reinterpret_cast<const void*>(static_cast<uintptr_t>(bldPtr) + BLD_CITIZENS_BEGIN_OFF),
                       sizeof(cVec))) {
        return false;
    }
    if (cVec[0] == 0 && cVec[1] == 0) return true;
    if (!IsPointerLikeX64(cVec[0]) || cVec[1] < cVec[0] || ((cVec[1] - cVec[0]) % sizeof(uintptr_t)) != 0u) {
        return false;
    }
    const size_t cnt = static_cast<size_t>((cVec[1] - cVec[0]) / sizeof(uintptr_t));
    if (cnt > 4096u) return false;
    if (outCount) *outCount = static_cast<int>(cnt);
    return true;
}

static bool ReadBuildingFieldInVec(const BYTE* vecAddr, const float pos[3], int category,
                                   unsigned offset, unsigned size, unsigned long long* outVal)
{
    const uintptr_t bld = FindBuildingPtrInVec(vecAddr, pos, category, 0.75f, 1e9f);
    if (!bld) return false;
    unsigned long long tmp = 0;
    if (!SafeMemcpyPod(&tmp, reinterpret_cast<const void*>(bld + offset), size)) return false;
    *outVal = tmp;
    return true;
}

bool SmokeProbe_ReadBuildingFieldAtPos(const float pos[3], int category, unsigned offset,
                                       unsigned size, unsigned long long* outVal)
{
    if (!s_probeExeBase || !pos || !outVal || size == 0 || size > 8u) return false;
    *outVal = 0;
    if (ReadBuildingFieldInVec(s_probeExeBase + VEC_BUILDINGS_BEGIN_RVA, pos, category, offset, size, outVal)) {
        return true;
    }
    return ReadBuildingFieldInVec(s_probeExeBase + VEC_CONSTRUCTIONS_BEGIN_RVA, pos, category, offset, size, outVal);
}

unsigned long long SmokeProbe_FindOwnedBuildingPtrEx(int stateOwner, unsigned long long excludePtr)
{
    if (!s_probeExeBase) return 0ULL;
    uintptr_t beg = 0;
    size_t count = 0;
    if (!ReadPtrVecSeh(s_probeExeBase + VEC_BUILDINGS_BEGIN_RVA, &beg, &count)) return 0ULL;
    const bool twoStatesActive = TwoStates_IsActive();
    for (size_t i = 0; i < count; ++i) {
        uintptr_t bld = 0;
        float pos[3] = {};
        int cat = -1;
        float prog = 0.0f;
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + i * sizeof(uintptr_t)), &bld) ||
            static_cast<unsigned long long>(bld) == excludePtr ||
            !ReadBuildingIdentity(bld, pos, &cat, &prog) ||
            prog < 1.0f || cat == 0x14) {
            continue;
        }
        if (twoStatesActive &&
            TwoStates_GetBuildingOwner(TwoStates_BuildingPosKey(pos[0], pos[2]), pos[0], pos[2]) != stateOwner) {
            continue;
        }
        return static_cast<unsigned long long>(bld);
    }
    return 0ULL;
}

unsigned long long SmokeProbe_FindOwnedBuildingPtr(int stateOwner)
{
    return SmokeProbe_FindOwnedBuildingPtrEx(stateOwner, 0ULL);
}

unsigned long long SmokeProbe_FindOwnedConstructionOfficePtr(int stateOwner, float outPos[3], int* outCat)
{
    if (!s_probeExeBase) return 0ULL;
    uintptr_t beg = 0;
    size_t count = 0;
    if (!ReadPtrVecSeh(s_probeExeBase + VEC_BUILDINGS_BEGIN_RVA, &beg, &count)) return 0ULL;
    const bool twoStatesActive = TwoStates_IsActive();
    for (size_t i = 0; i < count; ++i) {
        uintptr_t bld = 0;
        float pos[3] = {};
        int cat = -1;
        float prog = 0.0f;
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + i * sizeof(uintptr_t)), &bld) ||
            !ReadBuildingIdentity(bld, pos, &cat, &prog) ||
            prog < 1.0f || cat != 0x0C) {
            continue;
        }
        if (twoStatesActive &&
            TwoStates_GetBuildingOwner(TwoStates_BuildingPosKey(pos[0], pos[2]), pos[0], pos[2]) != stateOwner) {
            continue;
        }
        if (outPos) memcpy(outPos, pos, 12);
        if (outCat) *outCat = cat;
        return static_cast<unsigned long long>(bld);
    }
    return 0ULL;
}

static bool ReadLastBuildingByProgress(bool wantCompleted, unsigned long long* outPtr,
                                       float outPos[3], int* outCat)
{
    if (outPtr) *outPtr = 0ULL;
    if (!s_probeExeBase) return false;
    uintptr_t beg = 0;
    size_t count = 0;
    if (!ReadPtrVecSeh(s_probeExeBase + VEC_BUILDINGS_BEGIN_RVA, &beg, &count) || count == 0u) return false;
    for (size_t step = 0; step < count && step < 16u; ++step) {
        uintptr_t bld = 0;
        float pos[3] = {};
        int cat = -1;
        float prog = 0.0f;
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + (count - 1u - step) * sizeof(uintptr_t)), &bld) ||
            !ReadBuildingIdentity(bld, pos, &cat, &prog) ||
            cat == 0x14 ||
            (wantCompleted ? (prog < 1.0f) : (prog >= 0.99f))) {
            continue;
        }
        if (outPtr) *outPtr = static_cast<unsigned long long>(bld);
        if (outPos) memcpy(outPos, pos, 12);
        if (outCat) *outCat = cat;
        return true;
    }
    return false;
}

bool SmokeProbe_ReadLastCompletedBuilding(unsigned long long* outPtr, float outPos[3], int* outCat)
{
    return ReadLastBuildingByProgress(true, outPtr, outPos, outCat);
}

bool SmokeProbe_ReadLastUnfinishedBuilding(unsigned long long* outPtr, float outPos[3], int* outCat)
{
    return ReadLastBuildingByProgress(false, outPtr, outPos, outCat);
}

static unsigned long long FindOwnedVehicleImpl(int stateOwner, unsigned long long excludePtr,
                                               bool reverseScan, bool roadOnly)
{
    if (!s_probeExeBase) return 0ULL;
    uintptr_t beg = 0;
    size_t count = 0;
    if (!ReadPtrVecSeh(s_probeExeBase + VEC_VEHICLES_BEGIN_RVA, &beg, &count) || count == 0u) return 0ULL;
    const bool twoStatesActive = TwoStates_IsActive();
    for (size_t step = 0; step < count; ++step) {
        const size_t idx = reverseScan ? (count - 1u - step) : step;
        uintptr_t veh = 0;
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + idx * sizeof(uintptr_t)), &veh) ||
            !IsPointerLikeX64(veh) || static_cast<unsigned long long>(veh) == excludePtr) {
            continue;
        }
        if (roadOnly) {
            uintptr_t vtype = 0;
            int cat = -1;
            if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(veh + VEH_TYPE_PTR_OFFSET), &vtype) ||
                !IsPointerLikeX64(vtype) ||
                !SafeReadPod(reinterpret_cast<const int*>(vtype + VEH_TYPE_CATEGORY_OFFSET), &cat) ||
                (cat != 1 && cat != 2)) {
                continue;
            }
        }
        if (twoStatesActive && stateOwner != 0) {
            int vehId = 0;
            if (!SafeReadPod(reinterpret_cast<const int*>(veh + VEH_ID_OFFSET), &vehId) ||
                TwoStates_GetVehicleOwner(vehId, reinterpret_cast<const BYTE*>(veh)) != stateOwner) {
                continue;
            }
        }
        return static_cast<unsigned long long>(veh);
    }
    return 0ULL;
}

unsigned long long SmokeProbe_FindOwnedVehiclePtrEx(int stateOwner, unsigned long long excludePtr)
{
    return FindOwnedVehicleImpl(stateOwner, excludePtr, false, false);
}

unsigned long long SmokeProbe_FindNewestOwnedRoadVehiclePtr(int stateOwner, unsigned long long excludePtr)
{
    return FindOwnedVehicleImpl(stateOwner, excludePtr, true, true);
}

unsigned long long SmokeProbe_FindOwnedVehiclePtr(int stateOwner)
{
    return SmokeProbe_FindOwnedVehiclePtrEx(stateOwner, 0ULL);
}

bool SmokeProbe_IsObjectPtrLiveWithId(const unsigned char* exeBase, unsigned beginRva,
                                      unsigned idOffset, unsigned long long ptr, int expectedId)
{
    const unsigned char* base = exeBase ? exeBase : s_probeExeBase;
    if (!base || !ptr || !IsPointerLikeX64(static_cast<uintptr_t>(ptr))) return false;
    uintptr_t beg = 0;
    size_t count = 0;
    if (!ReadPtrVecSeh(base + beginRva, &beg, &count)) return false;
    for (size_t i = 0; i < count; ++i) {
        uintptr_t elem = 0;
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + i * sizeof(uintptr_t)), &elem)) continue;
        if (static_cast<unsigned long long>(elem) != ptr) continue;
        int curId = 0;
        return SafeReadPod(reinterpret_cast<const int*>(elem + idOffset), &curId) && (curId == expectedId);
    }
    return false;
}

bool SmokeProbe_ReadVehiclePtrByIndex(int idx, unsigned long long* outPtr, int* outId)
{
    if (outPtr) *outPtr = 0ULL;
    if (outId) *outId = 0;
    if (!s_probeExeBase || idx < 0) return false;
    uintptr_t beg = 0;
    size_t count = 0;
    if (!ReadPtrVecSeh(s_probeExeBase + VEC_VEHICLES_BEGIN_RVA, &beg, &count) ||
        static_cast<size_t>(idx) >= count) {
        return false;
    }
    uintptr_t veh = 0;
    int vehId = 0;
    if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(beg + static_cast<size_t>(idx) * sizeof(uintptr_t)), &veh) ||
        !IsPointerLikeX64(veh) ||
        !SafeReadPod(reinterpret_cast<const int*>(veh + VEH_ID_OFFSET), &vehId)) {
        return false;
    }
    if (outPtr) *outPtr = static_cast<unsigned long long>(veh);
    if (outId) *outId = vehId;
    return true;
}

bool SmokeProbe_ReadVehicleStopCount(unsigned long long vehPtr, unsigned* outCount)
{
    if (!outCount || !vehPtr || !IsPointerLikeX64(static_cast<uintptr_t>(vehPtr))) return false;
    const long long n = SafeCountStdVector(reinterpret_cast<const void*>(vehPtr + VEH_STOPS_LIST_OFFSET),
                                           VEH_STOP_RECORD_STRIDE, 256);
    if (n < 0) return false;
    *outCount = static_cast<unsigned>(n);
    return true;
}

static float ComputeMinBuildingDistXZ(uintptr_t bldBeg, size_t bldCount, float vx, float vz)
{
    if (bldCount == 0u) return 10000.0f;
    float bestSq = 1e30f;
    bool any = false;
    for (size_t i = 0; i < bldCount; ++i) {
        uintptr_t bld = 0;
        float pos[3] = {};
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(bldBeg + i * sizeof(uintptr_t)), &bld) ||
            !IsPointerLikeX64(bld) ||
            !SafeMemcpyPod(pos, reinterpret_cast<const void*>(bld + OBJ_POS_OFFSET), sizeof(pos)) ||
            !isfinite(pos[0]) || !isfinite(pos[2])) {
            continue;
        }
        const float dx = pos[0] - vx;
        const float dz = pos[2] - vz;
        const float d2 = dx * dx + dz * dz;
        if (!any || d2 < bestSq) {
            bestSq = d2;
            any = true;
        }
    }
    return any ? sqrtf(bestSq) : 10000.0f;
}

static bool IsMovingActivePathVehicleCandidate(const BYTE* world, uintptr_t vehPtr,
                                               unsigned* outId, float outPos[3],
                                               int* outCat, unsigned char* outRoadMode,
                                               float* outSpeed)
{
    if (!world || !IsPointerLikeX64(vehPtr)) return false;
    uintptr_t parentPtr = 0;
    uintptr_t linkPtr = 0;
    uintptr_t bayPtr = 0;
    float speed = 0.0f;
    unsigned vehId = 0u;
    if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(vehPtr + VEH_PARENT_PTR_OFFSET), &parentPtr) ||
        !SafeReadPod(reinterpret_cast<const uintptr_t*>(vehPtr + VEH_LINK_PTR_OFFSET), &linkPtr) ||
        !SafeReadPod(reinterpret_cast<const uintptr_t*>(vehPtr + VEH_BAY_TARGET_BLD_OFFSET), &bayPtr) ||
        !SafeReadPod(reinterpret_cast<const float*>(vehPtr + VEH_SPEED_OFFSET), &speed) ||
        !SafeReadPod(reinterpret_cast<const unsigned*>(vehPtr + VEH_ID_OFFSET), &vehId) ||
        !SafeMemcpyPod(outPos, reinterpret_cast<const void*>(vehPtr + VEH_POS_OFFSET), 12u)) {
        return false;
    }
    if (parentPtr != 0u || linkPtr != 0u || bayPtr != 0u) return false;
    if (!isfinite(speed) || speed <= 1.0f) return false;
    if (!isfinite(outPos[0]) || !isfinite(outPos[2])) return false;

    const BYTE* v = reinterpret_cast<const BYTE*>(vehPtr);
    if (VehicleSoftSync_ResolveEffectiveBld(v) != nullptr) return false;
    if (VehicleSoftSync_IsVehicleInSpaceFlightForTest(world, v)) return false;
    if (VehicleSoftSync_IsRailSplinePositionManaged(v)) return false;
    if (!VehicleSoftSync_HasActiveEnginePathForTest(v)) return false;

    int cat = -1;
    uintptr_t vehTypePtr = 0;
    if (SafeReadPod(reinterpret_cast<const uintptr_t*>(vehPtr + VEH_TYPE_PTR_OFFSET), &vehTypePtr) &&
        IsPointerLikeX64(vehTypePtr)) {
        int readCat = -1;
        if (SafeReadPod(reinterpret_cast<const int*>(vehTypePtr + VEH_TYPE_CATEGORY_OFFSET), &readCat)) {
            cat = readCat;
        }
    }
    unsigned char roadMode = 0u;
    (void)SafeReadPod(reinterpret_cast<const unsigned char*>(vehPtr + VEH_IS_RAIL_FLAG_OFFSET), &roadMode);

    if (outId) *outId = vehId;
    if (outCat) *outCat = cat;
    if (outRoadMode) *outRoadMode = roadMode;
    if (outSpeed) *outSpeed = speed;
    return true;
}

bool SmokeProbe_FindMovingActivePathVehicle(float minBldDistM, unsigned long long* outVehPtr,
                                            unsigned* outVehId, float* outMinBldDist,
                                            int* outCat, float* outSpeed)
{
    if (outVehPtr) *outVehPtr = 0ULL;
    if (outVehId) *outVehId = 0u;
    if (outMinBldDist) *outMinBldDist = 0.0f;
    if (outCat) *outCat = -1;
    if (outSpeed) *outSpeed = 0.0f;
    if (!s_probeExeBase) return false;

    uintptr_t vehBeg = 0;
    size_t vehCount = 0;
    if (!ReadPtrVecSeh(s_probeExeBase + VEC_VEHICLES_BEGIN_RVA, &vehBeg, &vehCount) || vehCount == 0u) {
        return false;
    }
    uintptr_t bldBeg = 0;
    size_t bldCount = 0;
    if (!ReadPtrVecSeh(s_probeExeBase + VEC_BUILDINGS_BEGIN_RVA, &bldBeg, &bldCount)) {
        bldBeg = 0;
        bldCount = 0u;
    }

    const BYTE* world = s_probeExeBase + WORLD_RVA;
    bool found = false;
    bool bestIsRoad = false;
    float bestMinDist = -1.0f;
    uintptr_t bestPtr = 0;
    unsigned bestId = 0u;
    int bestCat = -1;
    float bestSpeed = 0.0f;
    for (size_t i = 0; i < vehCount; ++i) {
        uintptr_t vehPtr = 0;
        unsigned vehId = 0u;
        float pos[3] = {};
        int cat = -1;
        unsigned char roadMode = 0u;
        float speed = 0.0f;
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(vehBeg + i * sizeof(uintptr_t)), &vehPtr) ||
            !IsMovingActivePathVehicleCandidate(world, vehPtr, &vehId, pos, &cat, &roadMode, &speed)) {
            continue;
        }
        const float minDist = ComputeMinBuildingDistXZ(bldBeg, bldCount, pos[0], pos[2]);
        if (minDist <= minBldDistM) continue;
        // Road movement (cat 1/2 or road-mode rail builders) keeps TranslateVehicleNodes across ticks;
        // only fall back to other active-path vehicles (ship/air/heli) if no road vehicle qualifies.
        const bool isRoad = (cat == 1 || cat == 2 || roadMode != 0u);
        const bool isBetter = !found ||
                              (isRoad && !bestIsRoad) ||
                              ((isRoad == bestIsRoad) && (minDist > bestMinDist));
        if (isBetter) {
            found = true;
            bestIsRoad = isRoad;
            bestMinDist = minDist;
            bestPtr = vehPtr;
            bestId = vehId;
            bestCat = cat;
            bestSpeed = speed;
        }
    }
    if (!found) return false;
    if (outVehPtr) *outVehPtr = static_cast<unsigned long long>(bestPtr);
    if (outVehId) *outVehId = bestId;
    if (outMinBldDist) *outMinBldDist = bestMinDist;
    if (outCat) *outCat = bestCat;
    if (outSpeed) *outSpeed = bestSpeed;
    return true;
}

static bool IsUtilityResourceName(const char* name)
{
    if (!name) return false;
    return strcmp(name, "eletric") == 0 ||
           strcmp(name, "water") == 0 ||
           strcmp(name, "usagewater") == 0 ||
           strcmp(name, "heat") == 0;
}

static bool FindUtilityAndCargoEntries(const BYTE* exeBase, float** outUtilAmtPtr, float** outCargoAmtPtr,
                                       char* outUtilName, size_t outUtilCap,
                                       char* outCargoName, size_t outCargoCap)
{
    *outUtilAmtPtr = nullptr;
    *outCargoAmtPtr = nullptr;
    uintptr_t bldBeg = 0;
    size_t bldCount = 0;
    if (!ReadPtrVecSeh(exeBase + VEC_BUILDINGS_BEGIN_RVA, &bldBeg, &bldCount) || bldCount == 0u) {
        return false;
    }
    for (size_t bi = 0; bi < bldCount; ++bi) {
        uintptr_t bld = 0;
        if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(bldBeg + bi * sizeof(uintptr_t)), &bld) ||
            !IsPointerLikeX64(bld)) {
            continue;
        }
        uintptr_t slotRange[2] = {};
        if (!SafeMemcpyPod(slotRange, reinterpret_cast<const void*>(bld + BLD_STORAGE_OFFSET), sizeof(slotRange)) ||
            !IsPointerLikeX64(slotRange[0]) || slotRange[1] <= slotRange[0] ||
            ((slotRange[1] - slotRange[0]) % BLD_STORAGE_SLOT_SIZE) != 0u) {
            continue;
        }
        size_t slotCount = static_cast<size_t>((slotRange[1] - slotRange[0]) / BLD_STORAGE_SLOT_SIZE);
        if (slotCount > 64u) slotCount = 64u;
        for (size_t si = 0; si < slotCount; ++si) {
            const uintptr_t slot = slotRange[0] + si * BLD_STORAGE_SLOT_SIZE;
            uintptr_t entRange[2] = {};
            if (!SafeMemcpyPod(entRange, reinterpret_cast<const void*>(slot), sizeof(entRange)) ||
                !IsPointerLikeX64(entRange[0]) || entRange[1] <= entRange[0] ||
                ((entRange[1] - entRange[0]) % 0x10u) != 0u) {
                continue;
            }
            size_t entCount = static_cast<size_t>((entRange[1] - entRange[0]) / 0x10u);
            if (entCount > 64u) entCount = 64u;
            for (size_t ei = 0; ei < entCount; ++ei) {
                const uintptr_t ent = entRange[0] + ei * 0x10u;
                uintptr_t resPtr = 0;
                float amount = 0.0f;
                char resName[64] = {};
                if (!SafeReadPod(reinterpret_cast<const uintptr_t*>(ent), &resPtr) ||
                    !SafeReadPod(reinterpret_cast<const float*>(ent + 0x08u), &amount) ||
                    !isfinite(amount) || fabsf(amount) >= 1e6f ||
                    !SafeReadStr(reinterpret_cast<const void*>(resPtr), resName, sizeof(resName))) {
                    continue;
                }
                if (IsUtilityResourceName(resName)) {
                    if (!*outUtilAmtPtr) {
                        *outUtilAmtPtr = reinterpret_cast<float*>(ent + 0x08u);
                        if (outUtilName && outUtilCap > 0u) strncpy_s(outUtilName, outUtilCap, resName, _TRUNCATE);
                    }
                } else if (!*outCargoAmtPtr) {
                    *outCargoAmtPtr = reinterpret_cast<float*>(ent + 0x08u);
                    if (outCargoName && outCargoCap > 0u) strncpy_s(outCargoName, outCargoCap, resName, _TRUNCATE);
                }
                if (*outUtilAmtPtr && *outCargoAmtPtr) return true;
            }
        }
    }
    return false;
}

static bool RunUtilityHashMutationInner(float* utilAmtPtr, float* cargoAmtPtr,
                                        StateSummary* s0, StateSummary* sUtil,
                                        StateSummary* sCargo, StateSummary* sRestored)
{
    volatile uint32_t* uBits = reinterpret_cast<volatile uint32_t*>(utilAmtPtr);
    volatile uint32_t* cBits = reinterpret_cast<volatile uint32_t*>(cargoAmtPtr);
    uint32_t origUtilBits = 0;
    uint32_t origCargoBits = 0;
    bool utilMutated = false;
    bool cargoMutated = false;
    bool ok = false;
    __try {
        origUtilBits = *uBits;
        origCargoBits = *cBits;
        if (!StateHash_Compute(s0)) __leave;

        float utilVal = 0.0f;
        memcpy(&utilVal, &origUtilBits, sizeof(utilVal));
        if (!isfinite(utilVal)) __leave;
        const float utilMut = utilVal + 0.05f;
        uint32_t utilMutBits = 0;
        memcpy(&utilMutBits, &utilMut, sizeof(utilMutBits));
        utilMutated = true;
        *uBits = utilMutBits;
        const bool okUtil = StateHash_Compute(sUtil);
        *uBits = origUtilBits;
        utilMutated = false;
        if (!okUtil) __leave;

        float cargoVal = 0.0f;
        memcpy(&cargoVal, &origCargoBits, sizeof(cargoVal));
        if (!isfinite(cargoVal)) __leave;
        const float cargoMut = cargoVal + 1.0f;
        uint32_t cargoMutBits = 0;
        memcpy(&cargoMutBits, &cargoMut, sizeof(cargoMutBits));
        cargoMutated = true;
        *cBits = cargoMutBits;
        const bool okCargo = StateHash_Compute(sCargo);
        *cBits = origCargoBits;
        cargoMutated = false;
        if (!okCargo) __leave;

        ok = StateHash_Compute(sRestored);
    } __finally {
        if (utilMutated) *uBits = origUtilBits;
        if (cargoMutated) *cBits = origCargoBits;
    }
    return ok;
}

bool SmokeProbe_RunUtilityHashInvarianceCheck(char* outUtilName, size_t outUtilCap,
                                              char* outCargoName, size_t outCargoCap)
{
    if (outUtilName && outUtilCap > 0u) outUtilName[0] = '\0';
    if (outCargoName && outCargoCap > 0u) outCargoName[0] = '\0';
    if (!s_probeExeBase) return false;

    float* utilAmtPtr = nullptr;
    float* cargoAmtPtr = nullptr;
    if (!FindUtilityAndCargoEntries(s_probeExeBase, &utilAmtPtr, &cargoAmtPtr,
                                     outUtilName, outUtilCap, outCargoName, outCargoCap)) {
        return false;
    }

    StateSummary s0 = {};
    StateSummary sUtil = {};
    StateSummary sCargo = {};
    StateSummary sRestored = {};
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        ok = RunUtilityHashMutationInner(utilAmtPtr, cargoAmtPtr, &s0, &sUtil, &sCargo, &sRestored);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    if (!ok) return false;

    return sUtil.hashBuildings == s0.hashBuildings &&
           fabs(sUtil.storageTotal - s0.storageTotal) < 1e-9 &&
           StateHash_All(sUtil) == StateHash_All(s0) &&
           sCargo.hashBuildings != s0.hashBuildings &&
           StateHash_All(sRestored) == StateHash_All(s0);
}

bool SmokeProbe_SampleTerrainGrid(float centerX, float centerZ, float stepMeters,
                                  SmokeTerrainGridSample* outSample,
                                  SmokeTerrainSampleFn customFn)
{
    if (!outSample) return false;
    memset(outSample, 0, sizeof(*outSample));
    if (!isfinite(centerX) || !isfinite(centerZ)) return false;

    const float step = (isfinite(stepMeters) && stepMeters > 0.25f) ? stepMeters : 4.0f;
    const SmokeTerrainSampleFn fn = customFn ? customFn : &TwoStates_SampleTerrainHeight;

    unsigned int hHash = 2166136261u;
    float minH = 1e9f;
    float maxH = -1e9f;
    int valid = 0;
    int idx = 0;
    for (int dz = -2; dz <= 2; ++dz) {
        for (int dx = -2; dx <= 2; ++dx, ++idx) {
            float h = 0.0f;
            if (!fn(centerX + static_cast<float>(dx) * step,
                    centerZ + static_cast<float>(dz) * step, &h) ||
                !isfinite(h)) {
                return false;
            }
            outSample->heights[idx] = h;
            if (dx == 0 && dz == 0) outSample->centerH = h;
            if (h < minH) minH = h;
            if (h > maxH) maxH = h;
            const int32_t qCm5 = static_cast<int32_t>(llround(static_cast<double>(h) * 20.0));
            const uint32_t qBits = static_cast<uint32_t>(qCm5);
            for (unsigned b = 0; b < 4u; ++b) {
                hHash ^= (qBits >> (b * 8u)) & 0xFFu;
                hHash *= 16777619u;
            }
            ++valid;
        }
    }
    outSample->minH = minH;
    outSample->maxH = maxH;
    outSample->hashQ = hHash ? hHash : 1u;
    outSample->validCount = valid;
    return valid == 25;
}

float SmokeProbe_ComputeTerrainGridMaxDelta(const SmokeTerrainGridSample& before,
                                            const SmokeTerrainGridSample& after,
                                            int* outChangedPoints)
{
    if (outChangedPoints) *outChangedPoints = 0;
    if (before.validCount != 25 || after.validCount != 25) return 0.0f;
    float maxDelta = 0.0f;
    int changed = 0;
    for (int i = 0; i < 25; ++i) {
        const float d = fabsf(after.heights[i] - before.heights[i]);
        if (isfinite(d)) {
            if (d > maxDelta) maxDelta = d;
            if (d >= 0.02f) ++changed;
        }
    }
    if (outChangedPoints) *outChangedPoints = changed;
    return maxDelta;
}
