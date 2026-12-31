// SPDX-License-Identifier: GPL-3.0-only
// See state_hash.h.
#include "state_hash.h"
#include "determinism.h"
#include "../lockstep/world_refs.h"
#include "../session/coop_plugin_sync.h"
#include "../session/two_states.h"
#include "../core/diag_log.h"
#include "../core/engine_rva.h"
#include "../core/safe_mem.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

#define BLD_INDEX_OFFSET 0x00
#define VEH_INDEX_OFFSET VEH_ID_OFFSET
#ifndef BLD_GET_CITIZENS_OFFSET
#define BLD_GET_CITIZENS_OFFSET 0x11B8u
#endif
#ifndef BLD_MOVEIN_RESTRICTIONS_OFFSET
#define BLD_MOVEIN_RESTRICTIONS_OFFSET 0x1414u
#endif

#define CIT_PLACED_AGE 1.0f // a citizen in their first year may not be placed yet

#define ENTRY_SIZE 0x10        // {Resource*, float amount, float}
#define ENTRY_AMOUNT_OFFSET 0x08
#define MAX_OBJECTS 2000000    // sanity bound on any container
#define MAX_ENTRIES 4096
#define MAX_NAME 64

void StateHash_Bind(const TsmHost* host)
{
    TsmBind(host);
}

// FNV-1a, 64 bit.
static inline void Mix(unsigned long long& h, const void* data, size_t n)
{
    const unsigned char* p = (const unsigned char*)data;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
}
static inline void MixInt(unsigned long long& h, int v) { Mix(h, &v, sizeof(v)); }
static inline void MixFloat(unsigned long long& h, float v) { Mix(h, &v, sizeof(v)); }

static inline void MixName(unsigned long long& h, const char* s)
{
    uintptr_t addr = (uintptr_t)s;
    if (addr < 0x10000ull || addr >= 0x800000000000ull) return;
    for (int i = 0; i < MAX_NAME && s[i]; i++) Mix(h, &s[i], 1);
    Mix(h, "", 1);
}

static inline long long Count(BYTE* vec, long long elemSize)
{
    if (!vec || elemSize <= 0) return 0;
    BYTE* b = *(BYTE**)vec;
    BYTE* e = *(BYTE**)(vec + 8);
    if (!b || (uintptr_t)e <= (uintptr_t)b) return 0;
    const uintptr_t diff = (uintptr_t)e - (uintptr_t)b;
    const unsigned long long n = (unsigned long long)(diff / (uintptr_t)elemSize);
    return (n > (unsigned long long)MAX_OBJECTS) ? 0 : (long long)n;
}

static inline unsigned long long Mix64Finalizer(unsigned long long x)
{
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

static void MixQuantizedFloatScale(unsigned long long& h, float v, double scale, float deadband)
{
    if (!isfinite(v) || (deadband > 0.0f && fabsf(v) <= deadband)) {
        long long q = 0;
        Mix(h, &q, sizeof(q));
        return;
    }
    double scaled = (double)v * scale;
    if (scaled > 9.0e15) scaled = 9.0e15;
    else if (scaled < -9.0e15) scaled = -9.0e15;
    long long q = llround(scaled);
    Mix(h, &q, sizeof(q));
}

static inline void MixQuantizedFloat(unsigned long long& h, float v)
{
    MixQuantizedFloatScale(h, v, 10000.0, 1e-6f);
}

static inline void MixQuantizedCoord01(unsigned long long& h, float v)
{
    MixQuantizedFloatScale(h, v, 10.0, 0.0f);
}

struct TransientUtilCache {
    const BYTE* resBeg;
    const BYTE* resEnd;
    unsigned long long stepCount;
    const char* utilPtrs[4];
    bool hasTable;
    bool trustRangeNegative;
};

static const char* const kTransientUtilNames[4] = {
    "eletric", "water", "usagewater", "heat"
};

static TransientUtilCache g_transientUtilCache = {};

static bool IsTransientUtilityResource(const char* name)
{
    const uintptr_t addr = (uintptr_t)name;
    // Engine Resource* is 8-byte aligned; mask alignment bits so unaligned test string literals
    // are still safely validated through IsPointerLikeX64 before strcmp.
    if (!name || !IsPointerLikeX64(addr & ~7ULL)) return false;
    for (const char* utilName : kTransientUtilNames) {
        if (strcmp(name, utilName) == 0) return true;
    }
    return false;
}

static void InitTransientUtilCache(const BYTE* w, TransientUtilCache* outCache)
{
    if (!w || !outCache) return;
    const BYTE* rb = *(const BYTE* const*)(w + WORLD_RESOURCES_OFFSET);
    const BYTE* re = *(const BYTE* const*)(w + WORLD_RESOURCES_OFFSET + 8);
    const unsigned long long curStep = Determinism_StepCount();
    if (!rb || re <= rb || !IsPointerLikeX64((uint64_t)(uintptr_t)rb)) {
        memset(outCache, 0, sizeof(*outCache));
        return;
    }
    const uintptr_t diff = (uintptr_t)re - (uintptr_t)rb;
    if ((diff % WORLD_RESOURCE_STRIDE) != 0) {
        memset(outCache, 0, sizeof(*outCache));
        return;
    }
    const size_t nRes = (size_t)(diff / WORLD_RESOURCE_STRIDE);
    if (nRes == 0 || nRes > MAX_WORLD_RESOURCE_ENTRIES) {
        memset(outCache, 0, sizeof(*outCache));
        return;
    }

    // Reuse cached Resource* pointers across ticks of the same world epoch once verified.
    if (g_transientUtilCache.hasTable &&
        g_transientUtilCache.resBeg == rb &&
        g_transientUtilCache.resEnd == re &&
        curStep > 1ULL &&
        curStep >= g_transientUtilCache.stepCount &&
        (nRes > 16u || g_transientUtilCache.trustRangeNegative)) {
        bool valid = true;
        for (int k = 0; k < 4; ++k) {
            const char* p = g_transientUtilCache.utilPtrs[k];
            if (p && strcmp(p, kTransientUtilNames[k]) != 0) {
                valid = false;
                break;
            }
        }
        if (valid) {
            g_transientUtilCache.stepCount = curStep;
            *outCache = g_transientUtilCache;
            return;
        }
    }

    TransientUtilCache fresh = {};
    fresh.resBeg = rb;
    fresh.resEnd = re;
    fresh.stepCount = curStep;
    fresh.hasTable = true;
    int foundCount = 0;
    for (size_t i = 0; i < nRes; ++i) {
        const char* name = (const char*)(rb + i * WORLD_RESOURCE_STRIDE);
        for (int k = 0; k < 4; ++k) {
            if (!fresh.utilPtrs[k] && strcmp(name, kTransientUtilNames[k]) == 0) {
                fresh.utilPtrs[k] = name;
                ++foundCount;
                break;
            }
        }
        if (foundCount == 4) break;
    }
    fresh.trustRangeNegative = (foundCount == 4) || (nRes > 16u);
    g_transientUtilCache = fresh;
    *outCache = fresh;
}

static bool IsTransientUtilityResourceCached(const char* name, const TransientUtilCache* cache)
{
    if (!name) return false;
    if (cache && cache->hasTable) {
        for (int k = 0; k < 4; ++k) {
            if (name == cache->utilPtrs[k]) return true;
        }
        if (cache->trustRangeNegative &&
            (const BYTE*)name >= cache->resBeg &&
            (const BYTE*)name < cache->resEnd) {
            return false;
        }
    }
    return IsTransientUtilityResource(name);
}

// Resource entries {Resource*, amount, x} of one vector: order-independent,
// zero-slot-invariant, quantized names and amounts (eliminates -0.0f / 1 ULP noise).
static int MixEntries(unsigned long long& h, BYTE* vec, double& total,
                      bool skipTransientUtilities = false, int* outUtilSkipped = nullptr,
                      double quantScale = 10000.0, float deadband = 1e-4f,
                      const TransientUtilCache* utilCache = nullptr)
{
    long long n = Count(vec, ENTRY_SIZE);
    if (n > MAX_ENTRIES) n = MAX_ENTRIES;
    BYTE* e = *(BYTE**)vec;
    int activeCount = 0;
    unsigned long long accSum = 0;
    unsigned long long accXor = 0;
    for (long long i = 0; i < n; i++, e += ENTRY_SIZE) {
        const char* res = *(const char**)e;
        if (skipTransientUtilities && IsTransientUtilityResourceCached(res, utilCache)) {
            if (outUtilSkipped) ++(*outUtilSkipped);
            continue;
        }
        float amount = *(float*)(e + ENTRY_AMOUNT_OFFSET);
        if (!isfinite(amount)) continue;
        total += amount;
        if (fabsf(amount) <= deadband) continue;
        double scaled = (double)amount * quantScale;
        if (scaled > 9.0e15) scaled = 9.0e15;
        else if (scaled < -9.0e15) scaled = -9.0e15;
        long long qAmt = llround(scaled);
        if (qAmt == 0) continue;
        unsigned long long eh = 0xcbf29ce484222325ull;
        if (res) MixName(eh, res);
        Mix(eh, &qAmt, sizeof(qAmt));
        eh = Mix64Finalizer(eh);
        accSum += eh;
        accXor ^= eh;
        ++activeCount;
    }
    MixInt(h, activeCount);
    Mix(h, &accSum, sizeof(accSum));
    Mix(h, &accXor, sizeof(accXor));
    return activeCount;
}

static void MixBuildingProgress(unsigned long long& h, float prog)
{
    MixInt(h, (isfinite(prog) && prog >= 1.0f) ? 1 : 0);
    MixQuantizedFloatScale(h, prog, 100.0, 1e-4f);
}

static void HashConstructions(BYTE* w, StateSummary* out, int* ioUtilSkipped,
                              const TransientUtilCache* utilCache)
{
    long long nc = Count(w + WORLD_CONSTRUCTIONS_OFFSET, 8);
    out->constructions = (int)nc;
    if (nc <= 0) return;
    BYTE** cl = *(BYTE***)(w + WORLD_CONSTRUCTIONS_OFFSET);
    if (!cl) return;
    long long limit = (nc > 1024) ? 1024 : nc;
    for (long long i = 0; i < limit; i++) {
        BYTE* b = cl[i];
        if (!b) { MixInt(out->hashConstructions, -1); continue; }
        MixInt(out->hashConstructions, *(int*)(b + BLD_INDEX_OFFSET));
        MixBuildingProgress(out->hashConstructions, *(float*)(b + BLD_PROGRESS_OFFSET));
        BYTE* slots = *(BYTE**)(b + BLD_STORAGE_OFFSET);
        long long ns = Count(b + BLD_STORAGE_OFFSET, BLD_STORAGE_SLOT_SIZE);
        if (ns > 64) ns = 64;
        for (long long s = 0; s < ns; s++) {
            double dummy = 0;
            MixEntries(out->hashConstructions, slots + s * BLD_STORAGE_SLOT_SIZE, dummy,
                       true, ioUtilSkipped, 100.0, 1e-3f, utilCache);
        }
    }
}

struct NetworkHashDesc {
    unsigned int worldOff;
    const char*  name;
};

static const NetworkHashDesc kNetworkDescs[14] = {
    { 0xF840u, "ROAD"        },
    { 0xF848u, "SECOND_ROAD" },
    { 0xF8A0u, "CONVEYOR"    },
    { 0xF8F8u, "PIPE"        },
    { 0xF950u, "FENCE"       },
    { 0xF9A8u, "RAIL"        },
    { 0xFA08u, "PEDESTRIAN"  },
    { 0xFA60u, "FACTORYCONN" },
    { 0xFAB8u, "POWER_HIGH"  },
    { 0xFAC0u, "POWER_LOW"   },
    { 0xFAD0u, "AIRROAD"     },
    { 0xFAE0u, "CABLEWAY"    },
    { 0xFB38u, "HEATPIPE"    },
    { 0xFB90u, "WATERPIPE"   }
};

static void HashNetworkMgrNodeRange(BYTE** nodeList, long long start, long long end, unsigned long long& h)
{
    for (long long i = start; i < end; ++i) {
        BYTE* node = nodeList[i];
        if (!IsCanonicalAlignedPtrX64(node, 4u)) {
            MixInt(h, -1);
            continue;
        }
        const float* pos = (const float*)(node + 4);
        MixQuantizedCoord01(h, pos[0]);
        MixQuantizedCoord01(h, pos[1]);
        MixQuantizedCoord01(h, pos[2]);
    }
}

static void HashNetworkMgrNodes(BYTE* mgr, long long outNodes, unsigned long long& h)
{
    if (outNodes <= 0) return;
    BYTE** nodeList = *reinterpret_cast<BYTE***>(mgr + NET_NODES_OFFSET);
    if (!IsCanonicalAlignedPtrX64(nodeList)) {
        return;
    }
    if (outNodes <= 8192) {
        HashNetworkMgrNodeRange(nodeList, 0, outNodes, h);
        return;
    }
    HashNetworkMgrNodeRange(nodeList, 0, 4096, h);
    HashNetworkMgrNodeRange(nodeList, outNodes - 4096, outNodes, h);
}

static bool TryGetSegmentSnowSliceRaw(const BYTE* seg, const uint8_t** outBytes, int* outLen)
{
    if (outBytes) *outBytes = nullptr;
    if (outLen) *outLen = 0;
    if (!IsCanonicalAlignedPtrX64(seg)) return false;
    const uintptr_t snowB = *reinterpret_cast<const uintptr_t*>(seg + SEG_SNOW_BEGIN_OFFSET);
    const uintptr_t snowE = *reinterpret_cast<const uintptr_t*>(seg + SEG_SNOW_END_OFFSET);
    if (!snowB || snowE <= snowB || (snowE - snowB) > 4096u ||
        !IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(snowB), 1u) ||
        !IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(snowE - 1u), 1u)) {
        return false;
    }
    if (outBytes) *outBytes = reinterpret_cast<const uint8_t*>(snowB);
    if (outLen) *outLen = static_cast<int>(snowE - snowB);
    return true;
}

static void MixSegmentSnowTopology(const BYTE* seg, unsigned long long& h)
{
    int snowLen = 0;
    (void)TryGetSegmentSnowSliceRaw(seg, nullptr, &snowLen);
    MixInt(h, snowLen);
}

static void HashSegSlice(BYTE** segList, long long start, long long end, unsigned long long& h)
{
    for (long long s = start; s < end; ++s) {
        BYTE* seg = segList[s];
        if (!seg) { MixInt(h, -1); continue; }
        MixInt(h, *(int*)(seg + SEG_TYPE_OFFSET));
        MixInt(h, *(int*)(seg + SEG_DIRECTION_OFFSET));
        MixSegmentSnowTopology(seg, h);
    }
}

static void HashSingleNetworkMgr(BYTE* mgr, unsigned long long& h, long long& outNodes, long long& outSegs,
                                 int& outLastType, int& outLastDir)
{
    outNodes = -1;
    outSegs = -1;
    outLastType = -1;
    outLastDir = -1;
    if (!mgr) { MixInt(h, -1); return; }
    outNodes = Count(mgr + NET_NODES_OFFSET, 8);
    outSegs  = Count(mgr + MGR_SEGMENTS_BEGIN_OFFSET, 8);
    MixInt(h, (int)outNodes);
    MixInt(h, (int)outSegs);
    HashNetworkMgrNodes(mgr, outNodes, h);
    if (outSegs > 0) {
        BYTE** segList = *(BYTE***)(mgr + MGR_SEGMENTS_BEGIN_OFFSET);
        if (segList) {
            const long long headEnd = (outSegs > 256) ? 256 : outSegs;
            HashSegSlice(segList, 0, headEnd, h);
            if (outSegs > 256) {
                const long long tailStart = (outSegs - 256 > headEnd) ? (outSegs - 256) : headEnd;
                HashSegSlice(segList, tailStart, outSegs, h);
            }
            BYTE* lastSeg = segList[outSegs - 1];
            if (lastSeg) {
                outLastType = *(int*)(lastSeg + SEG_TYPE_OFFSET);
                outLastDir = *(int*)(lastSeg + SEG_DIRECTION_OFFSET);
            }
        }
    }
}

static void MixDeterministicWeather(const BYTE* w, unsigned long long& h)
{
    static const unsigned kIntOffs[] = {
        WORLD_WEATHER_SNOW_ACCUM_FLAG_OFFSET,
        WORLD_WEATHER_SEASON_OFFSET,
        WORLD_WEATHER_SNOWING_OFFSET,
        WORLD_WEATHER_SKY_OFFSET,
    };
    static const unsigned kFloatOffs[] = {
        WORLD_WEATHER_SNOW_DAY_TIMER_OFFSET,
        WORLD_WEATHER_SNOW_TIMER_OFFSET,
        WORLD_WEATHER_TEMP_OFFSET,
        WORLD_WEATHER_TEMP_TARGET_OFFSET,
        WORLD_WEATHER_TEMP_TIMER_OFFSET,
        WORLD_WEATHER_WIND_OFFSET,
        WORLD_WEATHER_WIND_TARGET_OFFSET,
        WORLD_WEATHER_WIND_TIMER_OFFSET,
        WORLD_WEATHER_PRECIP_OFFSET,
        WORLD_WEATHER_WETNESS_OFFSET,
    };
    for (unsigned off : kIntOffs) {
        MixInt(h, *reinterpret_cast<const int*>(w + off));
    }
    for (unsigned off : kFloatOffs) {
        MixQuantizedFloatScale(h, *reinterpret_cast<const float*>(w + off), 100.0, 1e-4f);
    }
}

static void HashAllNetworkManagers(BYTE* w, unsigned long long& h)
{
    long long nNodes = 0, nSegs = 0;
    int lastType = 0, lastDir = 0;
    for (const NetworkHashDesc& desc : kNetworkDescs) {
        BYTE* mgr = *(BYTE**)(w + desc.worldOff);
        if (mgr != nullptr && !IsCanonicalAlignedPtrX64(mgr)) {
            MixInt(h, -1);
            continue;
        }
        HashSingleNetworkMgr(mgr, h, nNodes, nSegs, lastType, lastDir);
    }
}

static void HashNetworks(BYTE* w, StateSummary* out)
{
    HashAllNetworkManagers(w, out->hashNetworks);
    MixDeterministicWeather(w, out->hashNetworks);
}

static void HashLines(BYTE* w, StateSummary* out)
{
    BYTE* linesMgr = *(BYTE**)(w + WORLD_LINES_OFFSET);
    if (!linesMgr) { MixInt(out->hashLines, -1); return; }
    int total = 0;
    for (unsigned k = 0; k < 2; k++) {
        BYTE* vec = linesMgr + k * 0x18;
        long long nl = Count(vec, 8);
        total += (int)nl;
        MixInt(out->hashLines, (int)nl);
        BYTE** ll = *(BYTE***)vec;
        if (ll && nl > 0) {
            long long limit = (nl > 256) ? 256 : nl;
            for (long long i = 0; i < limit; i++) {
                BYTE* l = ll[i];
                if (!l) { MixInt(out->hashLines, -1); continue; }
                MixInt(out->hashLines, *(int*)(l + 4));
                MixInt(out->hashLines, *(int*)(l + 8));
            }
        }
    }
    out->lines = total;
}

static void HashLoans(BYTE* w, StateSummary* out)
{
    SovietLoan* b = *(SovietLoan**)(w + WORLD_LOANS_OFFSET);
    SovietLoan* e = *(SovietLoan**)(w + WORLD_LOANS_OFFSET + 8);
    if (!b || e < b) { out->loans = 0; return; }
    uintptr_t diff = (uintptr_t)e - (uintptr_t)b;
    if ((diff % sizeof(SovietLoan)) != 0) { out->loans = 0; return; }
    long long count = (long long)(diff / sizeof(SovietLoan));
    if (count < 0) count = 0;
    out->loans = (int)count;
    MixInt(out->hashLoans, (int)count);
    long long limit = (count > 256) ? 256 : count;
    for (long long i = 0; i < limit; i++) {
        Mix(out->hashLoans, &b[i], sizeof(SovietLoan));
    }
}

static void HashResearch(BYTE* w, StateSummary* out)
{
    if (TwoStates_HashEngineResearch(&out->hashResearch)) {
        return;
    }
    Mix(out->hashResearch, w + WORLD_RESEARCH_UNLOCKS_OFFSET, WORLD_RESEARCH_UNLOCKS_BYTES);
    Mix(out->hashResearch, w + WORLD_SPACE_CARGO_WEST_UNLOCK_OFF, 2u);
    long long n = Count(w + WORLD_RESEARCH_VEC_BEGIN_OFFSET, RESEARCH_ITEM_STRIDE);
    if (n < 0) n = 0;
    long long limit = (n > 256) ? 256 : n;
    MixInt(out->hashResearch, (int)limit);
    if (limit > 0) {
        BYTE* items = *(BYTE**)(w + WORLD_RESEARCH_VEC_BEGIN_OFFSET);
        if (items) {
            for (long long i = 0; i < limit; i++) {
                BYTE* it = items + i * RESEARCH_ITEM_STRIDE;
                Mix(out->hashResearch, it + RESEARCH_ITEM_AVAILABLE_OFFSET, 1);
                const float prog = *(const float*)(it + RESEARCH_ITEM_PROGRESS_OFFSET);
                const int32_t qProg = isfinite(prog) ? static_cast<int32_t>(floorf(prog * 10.0f + 0.5f)) : 0;
                MixInt(out->hashResearch, qProg);
            }
        }
    }
}

static void HashBalances(BYTE* w, StateSummary* out)
{
    (void)w;
    if (TwoStates_IsActive()) {
        out->rubState[0] = TwoStates_GetRubles(1);
        out->rubState[1] = TwoStates_GetRubles(2);
        out->usdState[0] = TwoStates_GetDollars(1);
        out->usdState[1] = TwoStates_GetDollars(2);
    } else {
        out->rubState[0] = out->rub;
        out->rubState[1] = 0.0;
        out->usdState[0] = out->usd;
        out->usdState[1] = 0.0;
    }
}

struct SpaceTypeCache {
    const BYTE* ptrs[64];
    bool isSpace[64];
};

struct CitizenDomesticClass {
    bool isForeignWorker;
    bool isTourist;
    bool isNonDomestic;
};

static inline CitizenDomesticClass ClassifyCitizenDomesticRaw(const BYTE* home, int32_t f71C, int32_t f748)
{
    const bool isForeignWorker = (f748 > 0);
    const bool isTourist = (home == nullptr && f71C != 0 && f748 <= 0);
    return { isForeignWorker, isTourist, isForeignWorker || isTourist };
}

static bool IsSpaceVehicleTypeCached(const BYTE* vt, SpaceTypeCache* cache)
{
    if (!vt) return false;
    if (cache) {
        const size_t slot = (((uintptr_t)vt) >> 4) & 63u;
        if (cache->ptrs[slot] == vt) {
            return cache->isSpace[slot];
        }
        const bool res = Ref_IsSpaceVehicleType((U64)(uintptr_t)vt);
        cache->ptrs[slot] = vt;
        cache->isSpace[slot] = res;
        return res;
    }
    return Ref_IsSpaceVehicleType((U64)(uintptr_t)vt);
}

static bool HasActiveSpaceVehicleStateCached(const BYTE* v, SpaceTypeCache* cache)
{
    if (!v || !IsPointerLikeX64((uint64_t)(uintptr_t)v)) return false;
    const int flightState = *(const int*)(v + VEH_ROCKET_FLIGHT_STATE_OFFSET);
    const BYTE* dockPartner = *(const BYTE* const*)(v + VEH_SPACE_DOCK_PARTNER_OFFSET);
    if (flightState != 0 || (dockPartner != nullptr && IsPointerLikeX64((uint64_t)(uintptr_t)dockPartner))) {
        return true;
    }
    const int orbitIdx = *(const int*)(v + VEH_ORBIT_INDEX_OFFSET);
    const int targetOrbitIdx = *(const int*)(v + VEH_TARGET_ORBIT_INDEX_OFFSET);
    const float flightProgress = *(const float*)(v + VEH_ROCKET_PROGRESS_OFFSET);
    // CreateVehicle (0x403FBD) sets +0x1A68 = 1.0f for all vehicles; active space transfers count down inside (0, 1).
    const bool activeProgress = isfinite(flightProgress) && flightProgress > 1e-6f && flightProgress < (1.0f - 1e-5f);
    if (!(orbitIdx >= 0 || targetOrbitIdx != -1 || activeProgress)) {
        return false;
    }
    const BYTE* vt = *(const BYTE* const*)(v + VEH_TYPE_PTR_OFFSET);
    return IsSpaceVehicleTypeCached(vt, cache);
}

static bool HasActiveSpaceVehicleState(const BYTE* v)
{
    return HasActiveSpaceVehicleStateCached(v, nullptr);
}

static void MixActiveSpaceVehicle(const BYTE* v, unsigned long long& h)
{
    const BYTE* dockPartner = *(const BYTE* const*)(v + VEH_SPACE_DOCK_PARTNER_OFFSET);
    const int dockPartnerId = (dockPartner && IsPointerLikeX64((uint64_t)(uintptr_t)dockPartner))
                                  ? *(const int*)(dockPartner + VEH_INDEX_OFFSET)
                                  : -1;
    MixInt(h, *(const int*)(v + VEH_INDEX_OFFSET));
    MixInt(h, *(const int*)(v + VEH_ROCKET_FLIGHT_STATE_OFFSET));
    MixInt(h, *(const int*)(v + VEH_ORBIT_INDEX_OFFSET));
    MixInt(h, *(const int*)(v + VEH_TARGET_ORBIT_INDEX_OFFSET));
    MixInt(h, dockPartnerId);
    MixInt(h, *(const int*)(v + VEH_SPACE_DOCK_SLOT_OFFSET));
    MixQuantizedFloat(h, *(const float*)(v + VEH_ROCKET_PROGRESS_OFFSET));
}

static void HashOrbits(BYTE* w, unsigned long long& h)
{
    MixQuantizedFloat(h, *(const float*)(w + WORLD_ORBIT_CLOCK_OFFSET));
    const BYTE* b = *(const BYTE* const*)(w + WORLD_ORBITS_VEC_OFFSET);
    const BYTE* e = *(const BYTE* const*)(w + WORLD_ORBITS_VEC_OFFSET + 8);
    if (!b || e < b || !IsPointerLikeX64((uint64_t)(uintptr_t)b)) {
        MixInt(h, 0);
        return;
    }
    uintptr_t diff = (uintptr_t)e - (uintptr_t)b;
    if ((diff % ORBIT_SLOT_STRIDE) != 0) {
        MixInt(h, 0);
        return;
    }
    long long nOrbits = (long long)(diff / ORBIT_SLOT_STRIDE);
    if (nOrbits > 256) nOrbits = 256;
    MixInt(h, (int)nOrbits);
    for (long long i = 0; i < nOrbits; ++i) {
        const BYTE* slot = b + i * ORBIT_SLOT_STRIDE;
        for (unsigned off = 0; off < ORBIT_SLOT_STRIDE; off += 4u) {
            if (off == ORBIT_SLOT_TYPE_OFFSET) {
                MixInt(h, *(const int*)(slot + off));
            } else {
                MixQuantizedFloat(h, *(const float*)(slot + off));
            }
        }
    }
    TwoStates_HashOrbitOwners(&h);
}

static void HashVehicleTypeMilestones(BYTE* w, unsigned long long& h)
{
    if (TwoStates_HashSpaceMilestones(&h)) return;
    const BYTE* vtBeg = *(const BYTE* const*)(w + WORLD_VEHICLE_TYPES_OFFSET);
    const BYTE* vtEnd = *(const BYTE* const*)(w + WORLD_VEHICLE_TYPES_OFFSET + 8);
    int activeCount = 0;
    unsigned long long accSum = 0;
    unsigned long long accXor = 0;
    if (vtBeg && vtEnd >= vtBeg && IsPointerLikeX64((uint64_t)(uintptr_t)vtBeg)) {
        uintptr_t diff = (uintptr_t)vtEnd - (uintptr_t)vtBeg;
        if ((diff % WORLD_VEHICLE_TYPE_STRIDE) == 0) {
            size_t nTypes = (size_t)(diff / WORLD_VEHICLE_TYPE_STRIDE);
            if (nTypes > MAX_VEHICLE_TYPE_ENTRIES) nTypes = MAX_VEHICLE_TYPE_ENTRIES;
            for (size_t i = 0; i < nTypes; ++i) {
                const BYTE* t = vtBeg + i * WORLD_VEHICLE_TYPE_STRIDE;
                int built = *(const int*)(t + VEH_TYPE_BUILT_IN_PROD_OFFSET);
                int orbit = *(const int*)(t + VEH_TYPE_SPACE_ORBIT_OFFSET);
                int reentry = *(const int*)(t + VEH_TYPE_SPACE_REENTRY_OFFSET);
                if (built == 0 && orbit == 0 && reentry == 0) continue;
                char normName[128] = {};
                Ref_ReadVehicleTypeScriptName((U64)t, normName, sizeof(normName));
                unsigned long long eh = 0xcbf29ce484222325ull;
                MixName(eh, normName);
                MixInt(eh, built);
                MixInt(eh, orbit);
                MixInt(eh, reentry);
                eh = Mix64Finalizer(eh);
                accSum += eh;
                accXor ^= eh;
                ++activeCount;
            }
        }
    }
    MixInt(h, activeCount);
    Mix(h, &accSum, sizeof(accSum));
    Mix(h, &accXor, sizeof(accXor));
}

bool StateHash_Compute(StateSummary* out)
{
    memset(out, 0, sizeof(*out));
    const unsigned long long seed = 0xcbf29ce484222325ull;
    out->hashClock = out->hashBuildings = out->hashConstructions = out->hashVehicles =
        out->hashVehiclesPos = out->hashCitizens = out->hashNetworks = out->hashLines =
        out->hashLoans = out->hashResearch = out->hashSpace = out->hashPlugins = seed;
    BYTE* w = g_exeBase + WORLD_RVA;
    bool ok = false;
    int utilSkipped = 0;
    TransientUtilCache utilCache = {};
    SpaceTypeCache spaceCache = {};
    DiagLog_BeginSafeSeh();
    __try {
        out->day = *(int*)(w + WORLD_DAY_OFFSET);
        out->year = *(int*)(w + WORLD_YEAR_OFFSET);
        out->dayProgress = *(float*)(w + WORLD_PROGRESS_OFFSET);
        out->usd = *(double*)(w + WORLD_USD_OFFSET);
        out->rub = *(double*)(w + WORLD_RUB_OFFSET);
        MixInt(out->hashClock, out->day);
        MixInt(out->hashClock, out->year);
        MixFloat(out->hashClock, out->dayProgress);

        HashBalances(w, out);

        BYTE* bvec = w + WORLD_BUILDINGS_OFFSET;
        long long nb = Count(bvec, 8);
        if (nb > 0 || *(void**)bvec != nullptr) {
            InitTransientUtilCache(w, &utilCache);
            out->buildings = (int)nb;
            BYTE** bl = *(BYTE***)bvec;
            for (long long i = 0; i < nb; i++) {
                BYTE* b = bl[i];
                if (!b) { MixInt(out->hashBuildings, -1); continue; }
                MixInt(out->hashBuildings, *(int*)(b + BLD_INDEX_OFFSET));
                MixBuildingProgress(out->hashBuildings, *(float*)(b + BLD_PROGRESS_OFFSET));
                MixInt(out->hashBuildings, (int)(*(const unsigned char*)(b + BLD_IS_DEMOLITION_SITE_OFFSET)));
                MixInt(out->hashBuildings, *(const int*)(b + BLD_GET_CITIZENS_OFFSET));
                Mix(out->hashBuildings, b + BLD_MOVEIN_RESTRICTIONS_OFFSET, 8u);
                float produced = *(float*)(b + BLD_PRODUCED_OFFSET);
                out->productionTotal += produced;
                BYTE* slots = *(BYTE**)(b + BLD_STORAGE_OFFSET);
                long long ns = Count(b + BLD_STORAGE_OFFSET, BLD_STORAGE_SLOT_SIZE);
                if (ns > 64) ns = 64;
                for (long long s = 0; s < ns; s++)
                    MixEntries(out->hashBuildings, slots + s * BLD_STORAGE_SLOT_SIZE, out->storageTotal, true, &utilSkipped, 100.0, 1e-3f, &utilCache);
            }

            HashConstructions(w, out, &utilSkipped, &utilCache);
            HashOrbits(w, out->hashSpace);

            long long nv = Count(w + WORLD_VEHICLES_OFFSET, 8);
            out->vehicles = (int)nv;
            BYTE** vl = *(BYTE***)(w + WORLD_VEHICLES_OFFSET);
            int activeSpaceCount = 0;
            for (long long i = 0; i < nv; i++) {
                BYTE* v = vl[i];
                if (!v) {
                    MixInt(out->hashVehicles, -1);
                    MixInt(out->hashVehiclesPos, -1);
                    continue;
                }
                int vid = *(int*)(v + VEH_INDEX_OFFSET);
                MixInt(out->hashVehicles, vid);
                const int32_t heliFlightState = *reinterpret_cast<const int32_t*>(v + VEH_HELI_FLIGHT_STATE_OFF);
                const int hashedSched = (heliFlightState != 0)
                    ? -2
                    : *reinterpret_cast<const int*>(v + VEH_SCHED_IDX_OFFSET);
                MixInt(out->hashVehicles, hashedSched);
                MixEntries(out->hashVehicles, v + VEH_CARGO_OFFSET, out->cargoTotal);

                const bool isChild = (*(const void* const*)(v + VEH_PARENT_PTR_OFFSET) != nullptr) ||
                                     (*(const void* const*)(v + VEH_LINK_PTR_OFFSET) != nullptr);
                if (!isChild) {
                    MixInt(out->hashVehiclesPos, vid);
                    const float* pos = (const float*)(v + VEH_POS_OFFSET);
                    MixQuantizedCoord01(out->hashVehiclesPos, pos[0]);
                    MixQuantizedCoord01(out->hashVehiclesPos, pos[1]);
                    MixQuantizedCoord01(out->hashVehiclesPos, pos[2]);
                }
                if (HasActiveSpaceVehicleStateCached(v, &spaceCache)) {
                    MixActiveSpaceVehicle(v, out->hashSpace);
                    ++activeSpaceCount;
                }
            }
            MixInt(out->hashSpace, activeSpaceCount);

            long long nc = Count(w + WORLD_CITIZENS_OFFSET, 8);
            int livingCitizens = 0;
            BYTE** cl = *(BYTE***)(w + WORLD_CITIZENS_OFFSET);
            for (long long i = 0; i < nc; i++) {
                BYTE* c = cl[i];
                if (!c) {
                    ++livingCitizens;
                    MixInt(out->hashCitizens, -1);
                    continue;
                }
                BYTE* home = *(BYTE**)(c + CIT_HOME_BUILDING_OFFSET);
                const int32_t f71C = *reinterpret_cast<const int32_t*>(c + CIT_INFANT_FLAG_OFFSET);
                const int32_t f748 = *reinterpret_cast<const int32_t*>(c + CIT_FOREIGN_NATION_OFFSET);
                if (ClassifyCitizenDomesticRaw(home, f71C, f748).isNonDomestic) {
                    continue;
                }
                ++livingCitizens;
                MixInt(out->hashCitizens, home ? *(int*)(home + BLD_INDEX_OFFSET) : -1);
                float age = *(float*)(c + CIT_AGE_OFFSET);
                MixQuantizedFloatScale(out->hashCitizens, age, 100.0, 1e-4f);
                out->ageTotal += age;
            }
            out->citizens = livingCitizens;

            HashNetworks(w, out);
            HashLines(w, out);
            HashLoans(w, out);
            HashResearch(w, out);
            HashVehicleTypeMilestones(w, out->hashSpace);

            ok = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    if (ok) {
        out->hashPlugins = CoopPluginSync_ComputeCombinedStateHash();
    }
    static bool s_loggedUtilFilter = false;
    static unsigned long long s_prevUtilStep = 0;
    const unsigned long long curStep = Determinism_StepCount();
    if (curStep < s_prevUtilStep) {
        s_loggedUtilFilter = false;
    }
    s_prevUtilStep = curStep;
    if (ok && utilSkipped > 0 && !s_loggedUtilFilter) {
        s_loggedUtilFilter = true;
        DiagLog_Printf("STATE_HASH",
                       "Transient utility filter active (utilSkipped=%d, realStorage=%.2f, blds=%d)",
                       utilSkipped, out->storageTotal, out->buildings);
    }
    return ok;
}

// ---------------------------------------------------------------------------
// Per-object records (probe)
// ---------------------------------------------------------------------------

#define BLD_POS_OFFSET 0x3A0

static long long ListCount(int listOffset)
{
    long long res = -1;
    DiagLog_BeginSafeSeh();
    __try {
        res = Count(g_exeBase + WORLD_RVA + listOffset, 8);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        res = -1;
    }
    DiagLog_EndSafeSeh();
    return res;
}

static bool FillBuildings(BuildingRecord* out, long long n)
{
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        BYTE** bl = *(BYTE***)(g_exeBase + WORLD_RVA + WORLD_BUILDINGS_OFFSET);
        for (long long i = 0; i < n; i++) {
            BuildingRecord& r = out[i];
            memset(&r, 0, sizeof(r));
            BYTE* b = bl[i];
            if (!b) { r.index = -1; r.category = -2; continue; }
            r.index = *(int*)(b + BLD_INDEX_OFFSET);
            BYTE* type = *(BYTE**)(b + BLD_TYPE_OFFSET);
            r.category = type ? *(int*)(type + BLD_TYPE_CAT_OFF) : -1;
            memcpy(r.pos, b + BLD_POS_OFFSET, 12);
            r.progress = *(float*)(b + BLD_PROGRESS_OFFSET);
            r.produced = *(float*)(b + BLD_PRODUCED_OFFSET);
            r.workers = (int)Count(b + BLD_WORKERS_OFFSET, 8);
            unsigned long long h = 0xcbf29ce484222325ull;
            BYTE* slots = *(BYTE**)(b + BLD_STORAGE_OFFSET);
            long long ns = Count(b + BLD_STORAGE_OFFSET, BLD_STORAGE_SLOT_SIZE);
            if (ns > 64) ns = 64;
            for (long long s = 0; s < ns; s++) {
                double amount = 0;
                const int activeEntries = MixEntries(h, slots + s * BLD_STORAGE_SLOT_SIZE, amount, true);
                if (s < RECORD_SLOTS) {
                    r.slotEntries[s] = activeEntries;
                    r.slotAmount[s] = (float)amount;
                }
            }
            r.slots = (int)ns;
            r.storage = h;
        }
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static bool FillCitizens(CitizenRecord* out, long long n)
{
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        BYTE** cl = *(BYTE***)(g_exeBase + WORLD_RVA + WORLD_CITIZENS_OFFSET);
        for (long long i = 0; i < n; i++) {
            CitizenRecord& r = out[i];
            memset(&r, 0, sizeof(r));
            BYTE* c = cl[i];
            if (!c) { r.home = -2; continue; }
            BYTE* home = *(BYTE**)(c + CIT_HOME_BUILDING_OFFSET);
            r.home = home ? *(int*)(home + BLD_INDEX_OFFSET) : -1;
            r.age = *(float*)(c + CIT_AGE_OFFSET);
            if (home && r.age >= CIT_PLACED_AGE) memcpy(r.pos, c + CIT_POS_OFFSET, 12); // not placed yet: left 0
        }
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static bool FillVehicles(VehicleRecord* out, long long n)
{
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        BYTE** vl = *(BYTE***)(g_exeBase + WORLD_RVA + WORLD_VEHICLES_OFFSET);
        for (long long i = 0; i < n; i++) {
            VehicleRecord& r = out[i];
            memset(&r, 0, sizeof(r));
            BYTE* v = vl[i];
            if (!v) { r.index = -1; continue; }
            r.index = *(int*)(v + VEH_INDEX_OFFSET);
            memcpy(r.pos, v + VEH_POS_OFFSET, 12);
            unsigned long long h = 0xcbf29ce484222325ull;
            double unused = 0;
            MixEntries(h, v + VEH_CARGO_OFFSET, unused);
            r.cargo = h;
        }
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

bool StateHash_VehicleRecords(std::vector<VehicleRecord>& out)
{
    long long n = ListCount(WORLD_VEHICLES_OFFSET);
    if (n < 0) return false;
    out.resize((size_t)n);
    return n == 0 || FillVehicles(out.data(), n);
}

bool StateHash_BuildingRecords(std::vector<BuildingRecord>& out)
{
    long long n = ListCount(WORLD_BUILDINGS_OFFSET);
    if (n < 0) return false;
    out.resize((size_t)n);
    return n == 0 || FillBuildings(out.data(), n);
}

bool StateHash_CitizenRecords(std::vector<CitizenRecord>& out)
{
    long long n = ListCount(WORLD_CITIZENS_OFFSET);
    if (n < 0) return false;
    out.resize((size_t)n);
    return n == 0 || FillCitizens(out.data(), n);
}

struct DesyncVehInfo {
    unsigned id;
    int sched;
    int curBld;
    int bayBld;
    int homeBld;
    int depotBld;
    int stopCount;
    const BYTE* vehPtr;
    long long cargoCount;
    unsigned long long cargoHash;
    double cargoSum;
    float pos[3];
    char cargoDetail[128];
};

struct DesyncBldInfo {
    int id;
    int category;
    float progress;
    float produced;
    long long workers;
    int hashedStorageCount;
    int utilSkipped;
    unsigned long long storageHash;
    double storageSum;
    char storDetail[128];
};

struct DesyncCitRow {
    long long idx;
    int homeId;
    int curBldId;
    int destBldId;
    float age;
    int flag71C;
    int flag748;
    unsigned dorm;
    float pos[3];
};

static constexpr int kDesyncCitHeadCap = 8;
static constexpr int kDesyncCitMidCap  = 8;
static constexpr int kDesyncCitTailCap = 24;

struct DesyncCitSnapshot {
    long long total;
    long long living;
    long long foreign;
    long long homeless;
    long long foreignWorkers;
    long long tourists;
    int headCount;
    int midCount;
    int tailCount;
    DesyncCitRow head[kDesyncCitHeadCap];
    DesyncCitRow mid[kDesyncCitMidCap];
    DesyncCitRow tail[kDesyncCitTailCap];
};

static int SafeReadBldIndexPtr(const BYTE* ptr)
{
    return IsCanonicalAlignedPtrX64(ptr) ? *(const int*)(ptr + BLD_INDEX_OFFSET) : -1;
}

static void AppendStorageEntries(BYTE* vec, char* out, size_t outSize,
                                 size_t& pos, int& shown, int maxShown, bool skipZero)
{
    if (!vec || !out || outSize == 0 || shown >= maxShown) return;
    long long n = Count(vec, ENTRY_SIZE);
    if (n <= 0) return;
    if (n > MAX_ENTRIES) n = MAX_ENTRIES;
    BYTE* e = *(BYTE**)vec;
    if (!e || !IsPointerLikeX64((uint64_t)(uintptr_t)e)) return;
    for (long long i = 0; i < n && shown < maxShown; i++, e += ENTRY_SIZE) {
        if (pos + 8 >= outSize) break;
        const char* res = *(const char**)e;
        float amount = *(float*)(e + ENTRY_AMOUNT_OFFSET);
        if (skipZero && (!isfinite(amount) || fabsf(amount) <= 1e-4f)) continue;
        char nameBuf[24] = "?";
        uintptr_t addr = (uintptr_t)res;
        if (addr >= 0x10000ull && addr < 0x800000000000ull) {
            size_t len = 0;
            while (len < 20 && res[len]) {
                unsigned char ch = (unsigned char)res[len];
                nameBuf[len] = (ch >= 0x20u && ch < 0x7Fu) ? (char)ch : '?';
                ++len;
            }
            nameBuf[len] = '\0';
            if (len == 0) strcpy_s(nameBuf, "?");
        }
        float safeAmt = isfinite(amount) ? amount : 0.0f;
        int written = _snprintf_s(out + pos, outSize - pos, _TRUNCATE, "%s%s=%.3f",
                                  shown > 0 ? "," : "", nameBuf, safeAmt);
        if (written <= 0) break;
        pos += (size_t)written;
        ++shown;
    }
}

static void FormatCargoDetail(BYTE* vec, char* out, size_t outSize)
{
    if (!out || outSize == 0) return;
    out[0] = '\0';
    size_t pos = 0;
    int shown = 0;
    AppendStorageEntries(vec, out, outSize, pos, shown, 6, false);
}

static bool ReadDesyncVehRow(BYTE* w, long long idx, DesyncVehInfo* out)
{
    memset(out, 0, sizeof(*out));
    out->curBld = -1;
    out->bayBld = -1;
    out->homeBld = -1;
    out->depotBld = -1;
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        BYTE** vl = *(BYTE***)(w + WORLD_VEHICLES_OFFSET);
        BYTE* v = vl ? vl[idx] : nullptr;
        if (v && IsCanonicalAlignedPtrX64(v)) {
            out->vehPtr = v;
            out->id = *(const unsigned*)(v + VEH_INDEX_OFFSET);
            out->sched = *(const int*)(v + VEH_SCHED_IDX_OFFSET);
            out->curBld = SafeReadBldIndexPtr(*(const BYTE* const*)(v + VEH_CUR_BLD_OFFSET));
            out->bayBld = SafeReadBldIndexPtr(*(const BYTE* const*)(v + VEH_BAY_TARGET_BLD_OFFSET));
            out->homeBld = SafeReadBldIndexPtr(*(const BYTE* const*)(v + VEH_HOME_OFFSET));
            out->depotBld = SafeReadBldIndexPtr(*(const BYTE* const*)(v + VEH_DEPOT_OFFSET));
            out->stopCount = static_cast<int>(Count(v + VEH_STOP_BLD_PTR_VEC_OFF, sizeof(BYTE*)));
            out->cargoCount = Count(v + VEH_CARGO_OFFSET, ENTRY_SIZE);
            out->cargoHash = 0xcbf29ce484222325ull;
            MixEntries(out->cargoHash, v + VEH_CARGO_OFFSET, out->cargoSum);
            memcpy(out->pos, v + VEH_POS_OFFSET, sizeof(out->pos));
            FormatCargoDetail(v + VEH_CARGO_OFFSET, out->cargoDetail, sizeof(out->cargoDetail));
            ok = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static bool ReadDesyncBldRow(BYTE* w, int listOff, long long idx, DesyncBldInfo* out)
{
    memset(out, 0, sizeof(*out));
    out->id = -1;
    out->category = -1;
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        BYTE** bl = *(BYTE***)(w + listOff);
        BYTE* b = bl ? bl[idx] : nullptr;
        if (b && IsPointerLikeX64((uint64_t)(uintptr_t)b)) {
            out->id = *(const int*)(b + BLD_INDEX_OFFSET);
            const BYTE* btype = *(const BYTE* const*)(b + BLD_TYPE_OFFSET);
            if (IsPointerLikeX64((uint64_t)(uintptr_t)btype)) {
                out->category = *(const int*)(btype + BLD_TYPE_CAT_OFF);
            }
            out->progress = *(const float*)(b + BLD_PROGRESS_OFFSET);
            out->produced = *(const float*)(b + BLD_PRODUCED_OFFSET);
            out->workers = Count(b + BLD_WORKERS_OFFSET, 8);
            out->storageHash = 0xcbf29ce484222325ull;
            BYTE* slots = *(BYTE**)(b + BLD_STORAGE_OFFSET);
            long long ns = Count(b + BLD_STORAGE_OFFSET, BLD_STORAGE_SLOT_SIZE);
            if (ns > 64) ns = 64;
            size_t storPos = 0;
            int storShown = 0;
            if (slots && IsPointerLikeX64((uint64_t)(uintptr_t)slots)) {
                for (long long s = 0; s < ns; s++) {
                    BYTE* slotVec = slots + s * BLD_STORAGE_SLOT_SIZE;
                    out->hashedStorageCount += MixEntries(out->storageHash, slotVec, out->storageSum,
                                                          true, &out->utilSkipped, 100.0, 1e-3f);
                    AppendStorageEntries(slotVec, out->storDetail, sizeof(out->storDetail),
                                         storPos, storShown, 8, true);
                }
            }
            ok = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

struct DesyncVehBucketAcc {
    long long startIdx;
    int n;
    unsigned long long posH;
    unsigned long long logicH;
    unsigned long long cargoH;
    double cargoSum;
};

static void MixDesyncVehBucket(DesyncVehBucketAcc* acc, long long idx, bool valid, const DesyncVehInfo& info)
{
    MixInt(acc->posH, static_cast<int>(idx));
    MixInt(acc->logicH, static_cast<int>(idx));
    MixInt(acc->cargoH, static_cast<int>(idx));
    if (!valid) {
        MixInt(acc->posH, -1);
        MixInt(acc->logicH, -1);
        MixInt(acc->cargoH, -1);
        return;
    }
    ++acc->n;
    MixInt(acc->posH, static_cast<int>(info.id));
    MixQuantizedCoord01(acc->posH, info.pos[0]);
    MixQuantizedCoord01(acc->posH, info.pos[1]);
    MixQuantizedCoord01(acc->posH, info.pos[2]);
    MixInt(acc->logicH, static_cast<int>(info.id));
    MixInt(acc->logicH, info.sched);
    MixInt(acc->logicH, info.curBld);
    MixInt(acc->logicH, info.bayBld);
    MixInt(acc->cargoH, static_cast<int>(info.id));
    Mix(acc->cargoH, &info.cargoHash, sizeof(info.cargoHash));
    if (isfinite(info.cargoSum)) {
        acc->cargoSum += info.cargoSum;
    }
}

static void LogDesyncVehRow(unsigned long long tick, long long idx, const DesyncVehInfo& info)
{
    const int owner = (info.vehPtr && TwoStates_IsActive())
        ? TwoStates_GetVehicleOwner(static_cast<int>(info.id), info.vehPtr)
        : 0;
    Logf("republicmp  DESYNC_DUMP[veh] t=%llu i=%lld id=%u own=%d sched=%d bld=(%d,%d) home=(%d,%d) stops=%d cargoN=%lld cargoH=%016llX cargoSum=%.3f pos=(%.2f,%.2f,%.2f) cargo=[%s]",
         tick, idx, info.id, owner, info.sched, info.curBld, info.bayBld,
         info.homeBld, info.depotBld, info.stopCount, info.cargoCount,
         info.cargoHash, info.cargoSum, info.pos[0], info.pos[1], info.pos[2], info.cargoDetail);
}

static void LogDesyncVehicleBuckets(BYTE* w, long long nv, unsigned long long tick)
{
    if (nv <= 0) return;
    static constexpr long long kBucketSize = 128;
    static constexpr int kOverflowCap = 128;
    const unsigned long long seed = 0xcbf29ce484222325ull;
    DesyncVehBucketAcc bucket = { 0, 0, seed, seed, seed, 0.0 };
    int dumped = 0;
    int overflowDumped = 0;
    int omittedOverflow = 0;

    for (long long i = 0; i < nv; ++i) {
        DesyncVehInfo info = {};
        const bool valid = ReadDesyncVehRow(w, i, &info);
        MixDesyncVehBucket(&bucket, i, valid, info);
        if (valid && i < 256) {
            LogDesyncVehRow(tick, i, info);
            ++dumped;
        } else if (valid && i >= 256 && (info.cargoSum > 0.0005 || info.curBld < 0)) {
            if (overflowDumped < kOverflowCap) {
                LogDesyncVehRow(tick, i, info);
                ++dumped;
                ++overflowDumped;
            } else {
                ++omittedOverflow;
            }
        }
        if (i == nv - 1 || (i - bucket.startIdx + 1) >= kBucketSize) {
            Logf("republicmp  DESYNC_DUMP[veh_bucket] t=%llu range=%lld..%lld n=%d posH=%016llX logicH=%016llX cargoH=%016llX cargoSum=%.3f",
                 tick, bucket.startIdx, i, bucket.n, bucket.posH, bucket.logicH, bucket.cargoH, bucket.cargoSum);
            bucket = { i + 1, 0, seed, seed, seed, 0.0 };
        }
    }
    Logf("republicmp  DESYNC_DUMP[veh_sum] t=%llu total=%lld dumped=%d overflow=%d omittedOverflow=%d liveTick=%llu",
         tick, nv, dumped, overflowDumped, omittedOverflow, Determinism_StepCount());
}

static void LogDesyncVehicles(BYTE* w, unsigned long long tick)
{
    long long nv = ListCount(WORLD_VEHICLES_OFFSET);
    if (nv <= 0) return;
    LogDesyncVehicleBuckets(w, nv, tick);
}

struct DesyncBldBucketAcc {
    long long startIdx;
    int count;
    int active;
    long long wrkSum;
    int inProgressCnt;
    double prodSum;
    int omittedInBucket;
    unsigned long long storH;
    unsigned long long progH;
    double storSum;
};

struct DesyncBldTailBucket {
    long long startIdx;
    long long endIdx;
    int omitted;
    int active;
    long long wrkSum;
    int inProgressCnt;
    double prodSum;
    unsigned long long storH;
    unsigned long long progH;
    double storSum;
};

static bool IsInertDesyncBld(const DesyncBldInfo& info)
{
    return info.hashedStorageCount == 0 && info.storageSum <= 0.0005 &&
           info.progress >= 0.9999f && info.produced == 0.0f && info.workers == 0;
}

static void MixDesyncBldBucket(DesyncBldBucketAcc* acc, long long idx, bool valid,
                               const DesyncBldInfo& info, bool isLiveBldList)
{
    MixInt(acc->storH, static_cast<int>(idx));
    MixInt(acc->progH, static_cast<int>(idx));
    if (!valid) {
        MixInt(acc->storH, -1);
        MixInt(acc->progH, -1);
        return;
    }
    ++acc->count;
    acc->wrkSum += info.workers;
    if (isfinite(info.progress) && info.progress < 0.9999f) {
        ++acc->inProgressCnt;
    }
    if (isfinite(info.produced)) {
        acc->prodSum += static_cast<double>(info.produced);
    }
    MixInt(acc->storH, info.id);
    Mix(acc->storH, &info.storageHash, sizeof(info.storageHash));
    if (isfinite(info.storageSum)) {
        acc->storSum += info.storageSum;
    }
    MixInt(acc->progH, info.id);
    MixInt(acc->progH, info.category);
    if (isLiveBldList) {
        MixBuildingProgress(acc->progH, info.progress);
        MixQuantizedFloatScale(acc->progH, info.produced, 100.0, 1e-4f);
    } else {
        MixQuantizedFloat(acc->progH, info.progress);
        MixQuantizedFloat(acc->progH, info.produced);
    }
    MixInt(acc->progH, static_cast<int>(info.workers));
}

static void EmitDesyncBldTailBuckets(const char* tag, unsigned long long tick,
                                     const DesyncBldTailBucket* tails, int tailCount,
                                     int tailTotal, int omittedActive)
{
    if (omittedActive <= 0 || tailCount <= 0) return;
    for (int tb = 0; tb < tailCount; ++tb) {
        const DesyncBldTailBucket& t = tails[tb];
        Logf("republicmp  DESYNC_DUMP[%s_tail] t=%llu range=%lld..%lld omitted=%d active=%d wrkSum=%lld inProgressCnt=%d prodSum=%.2f storH=%016llX progH=%016llX storSum=%.3f",
             tag, tick, t.startIdx, t.endIdx, t.omitted, t.active,
             t.wrkSum, t.inProgressCnt, t.prodSum,
             t.storH, t.progH, t.storSum);
    }
    if (tailTotal > tailCount) {
        Logf("republicmp  DESYNC_DUMP[%s_tail_sum] t=%llu shown=%d totalBuckets=%d omittedActive=%d",
             tag, tick, tailCount, tailTotal, omittedActive);
    }
}

static void LogDesyncBuildingsOrConstructions(BYTE* w, int listOff, const char* tag,
                                              long long cap, bool onlyActive, unsigned long long tick)
{
    long long n = ListCount(listOff);
    if (n <= 0) return;
    static constexpr long long kBucketSize = 128;
    static constexpr int kStorageOverflowCap = 128;
    static constexpr int kTailBucketCap = 24;
    const unsigned long long seed = 0xcbf29ce484222325ull;
    const bool allowSkipInert = onlyActive && (n > kBucketSize);
    const bool emitBuckets = (n > kBucketSize);
    int dumped = 0;
    int storageOverflow = 0;
    int omittedActive = 0;
    int inertSkipped = 0;
    int utilSkipped = 0;
    unsigned long long inertH = seed;
    DesyncBldBucketAcc bucket = { 0, 0, 0, 0, 0, 0.0, 0, seed, seed, 0.0 };
    DesyncBldTailBucket tailBuckets[kTailBucketCap] = {};
    int tailCount = 0;
    int tailTotal = 0;

    for (long long i = 0; i < n; i++) {
        DesyncBldInfo info = {};
        const bool valid = ReadDesyncBldRow(w, listOff, i, &info);
        if (emitBuckets) {
            MixDesyncBldBucket(&bucket, i, valid, info, listOff == WORLD_BUILDINGS_OFFSET);
        }
        if (valid) {
            utilSkipped += info.utilSkipped;
            if (allowSkipInert && IsInertDesyncBld(info)) {
                ++inertSkipped;
                MixInt(inertH, static_cast<int>(i));
                MixInt(inertH, info.id);
                MixInt(inertH, info.category);
            } else {
                ++bucket.active;
                const bool withinCap = (dumped < cap);
                const bool priorityStorage = (!withinCap && info.hashedStorageCount > 0 &&
                                              storageOverflow < kStorageOverflowCap);
                if (withinCap || priorityStorage) {
                    Logf("republicmp  DESYNC_DUMP[%s] t=%llu i=%lld id=%d cat=%d prog=%.4f prod=%.2f wrk=%lld storH=%016llX storSum=%.3f stor=[%s]",
                         tag, tick, i, info.id, info.category, info.progress, info.produced, info.workers,
                         info.storageHash, info.storageSum, info.storDetail);
                    ++dumped;
                    if (priorityStorage) ++storageOverflow;
                } else {
                    ++omittedActive;
                    ++bucket.omittedInBucket;
                }
            }
        }
        if (emitBuckets && (i == n - 1 || (i - bucket.startIdx + 1) >= kBucketSize)) {
            Logf("republicmp  DESYNC_DUMP[%s_bucket] t=%llu range=%lld..%lld n=%d active=%d wrkSum=%lld inProgressCnt=%d prodSum=%.2f storH=%016llX progH=%016llX storSum=%.3f",
                 tag, tick, bucket.startIdx, i, bucket.count, bucket.active,
                 bucket.wrkSum, bucket.inProgressCnt, bucket.prodSum,
                 bucket.storH, bucket.progH, bucket.storSum);
            if (bucket.omittedInBucket > 0) {
                ++tailTotal;
                if (tailCount < kTailBucketCap) {
                    tailBuckets[tailCount++] = {
                        bucket.startIdx, i, bucket.omittedInBucket, bucket.active,
                        bucket.wrkSum, bucket.inProgressCnt, bucket.prodSum,
                        bucket.storH, bucket.progH, bucket.storSum
                    };
                }
            }
            bucket = { i + 1, 0, 0, 0, 0, 0.0, 0, seed, seed, 0.0 };
        }
    }
    Logf("republicmp  DESYNC_DUMP[%s_sum] t=%llu total=%lld dumped=%d inertSkipped=%d inertH=%016llX omittedActive=%d liveTick=%llu utilSkipped=%d",
         tag, tick, n, dumped, inertSkipped, inertH, omittedActive, Determinism_StepCount(), utilSkipped);
    EmitDesyncBldTailBuckets(tag, tick, tailBuckets, tailCount, tailTotal, omittedActive);
}

static void PopulateDesyncCitRowRaw(const BYTE* c, long long idx, int homeId,
                                    int f71C, int f748, DesyncCitRow* outRow)
{
    outRow->idx = idx;
    outRow->homeId = homeId;
    outRow->curBldId = SafeReadBldIndexPtr(*(const BYTE* const*)(c + CIT_CUR_BLD_OFFSET));
    outRow->destBldId = SafeReadBldIndexPtr(*(const BYTE* const*)(c + CIT_DEST_BLD_OFFSET));
    outRow->age = *(const float*)(c + CIT_AGE_OFFSET);
    outRow->flag71C = f71C;
    outRow->flag748 = f748;
    outRow->dorm = *(const BYTE*)(c + CIT_DORM_FLAG_OFFSET);
    memcpy(outRow->pos, c + CIT_POS_OFFSET, sizeof(outRow->pos));
}

static bool ReadDesyncCitizensSnapshot(BYTE* w, DesyncCitSnapshot* out)
{
    if (!w || !out) return false;
    memset(out, 0, sizeof(*out));
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        long long nc = Count(w + WORLD_CITIZENS_OFFSET, 8);
        out->total = nc;
        BYTE** cl = *(BYTE***)(w + WORLD_CITIZENS_OFFSET);
        if (nc > 0 && IsCanonicalAlignedPtrX64(cl)) {
            const long long tailStart = (nc > kDesyncCitTailCap) ? (nc - kDesyncCitTailCap) : 0;
            const long long halfMid = (nc / 2) - (kDesyncCitMidCap / 2);
            const long long midStart = (halfMid > kDesyncCitHeadCap) ? halfMid : kDesyncCitHeadCap;
            for (long long i = 0; i < nc; ++i) {
                BYTE* c = cl[i];
                if (!IsCanonicalAlignedPtrX64(c)) continue;
                BYTE* home = *(BYTE* const*)(c + CIT_HOME_BUILDING_OFFSET);
                int homeId = SafeReadBldIndexPtr(home);
                int f71C = *reinterpret_cast<const int32_t*>(c + CIT_INFANT_FLAG_OFFSET);
                int f748 = *reinterpret_cast<const int32_t*>(c + CIT_FOREIGN_NATION_OFFSET);
                const CitizenDomesticClass cls = ClassifyCitizenDomesticRaw(home, f71C, f748);
                if (cls.isNonDomestic) {
                    ++out->foreign;
                    if (cls.isForeignWorker) ++out->foreignWorkers;
                    else ++out->tourists;
                } else {
                    ++out->living;
                    if (homeId < 0) ++out->homeless;
                }
                if (i >= tailStart && out->tailCount < kDesyncCitTailCap) {
                    PopulateDesyncCitRowRaw(c, i, homeId, f71C, f748, &out->tail[out->tailCount++]);
                } else if (i < kDesyncCitHeadCap && out->headCount < kDesyncCitHeadCap) {
                    PopulateDesyncCitRowRaw(c, i, homeId, f71C, f748, &out->head[out->headCount++]);
                } else if (i >= midStart && out->midCount < kDesyncCitMidCap) {
                    PopulateDesyncCitRowRaw(c, i, homeId, f71C, f748, &out->mid[out->midCount++]);
                }
            }
        }
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

struct DesyncCitBucketAcc {
    long long startIdx;
    long long endIdx;
    long long living;
    long long foreign;
    long long foreignWorkers;
    long long tourists;
    double ageSum;
    unsigned long long citH;
};

static bool ReadDesyncCitizenBucketChunk(BYTE* w, long long start, long long end,
                                         DesyncCitBucketAcc* outBucket,
                                         DesyncCitRow* foreignRing, int* foreignWrite, int* foreignCount)
{
    if (!w || !outBucket || start < 0 || end <= start) return false;
    outBucket->startIdx = start;
    outBucket->endIdx = end - 1;
    outBucket->living = 0;
    outBucket->foreign = 0;
    outBucket->foreignWorkers = 0;
    outBucket->tourists = 0;
    outBucket->ageSum = 0.0;
    outBucket->citH = 0xcbf29ce484222325ull;
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        const long long liveCount = Count(w + WORLD_CITIZENS_OFFSET, 8);
        if (end > liveCount) end = liveCount;
        if (end > start) {
            outBucket->endIdx = end - 1;
            BYTE** cl = *(BYTE***)(w + WORLD_CITIZENS_OFFSET);
            if (cl && IsPointerLikeX64((uint64_t)(uintptr_t)cl)) {
                for (long long i = start; i < end; ++i) {
                    MixInt(outBucket->citH, static_cast<int>(i));
                    BYTE* c = cl[i];
                    if (!c || !IsPointerLikeX64((uint64_t)(uintptr_t)c)) {
                        MixInt(outBucket->citH, -1);
                        continue;
                    }
                    const BYTE* home = *(const BYTE* const*)(c + CIT_HOME_BUILDING_OFFSET);
                    const int homeId = SafeReadBldIndexPtr(home);
                    const int curBldId = SafeReadBldIndexPtr(*(BYTE* const*)(c + CIT_CUR_BLD_OFFSET));
                    const int destBldId = SafeReadBldIndexPtr(*(BYTE* const*)(c + CIT_DEST_BLD_OFFSET));
                    const float age = *(const float*)(c + CIT_AGE_OFFSET);
                    const int f71C = *reinterpret_cast<const int32_t*>(c + CIT_INFANT_FLAG_OFFSET);
                    const int f748 = *reinterpret_cast<const int32_t*>(c + CIT_FOREIGN_NATION_OFFSET);
                    const CitizenDomesticClass cls = ClassifyCitizenDomesticRaw(home, f71C, f748);
                    if (cls.isNonDomestic) {
                        ++outBucket->foreign;
                        if (cls.isForeignWorker) ++outBucket->foreignWorkers;
                        else ++outBucket->tourists;
                        if (foreignRing && foreignWrite && foreignCount) {
                            DesyncCitRow& slot = foreignRing[*foreignWrite];
                            memset(&slot, 0, sizeof(slot));
                            slot.idx = i;
                            slot.homeId = homeId;
                            slot.curBldId = curBldId;
                            slot.destBldId = destBldId;
                            slot.age = age;
                            *foreignWrite = (*foreignWrite + 1) % 16;
                            if (*foreignCount < 16) ++(*foreignCount);
                        }
                    } else {
                        ++outBucket->living;
                    }
                    if (isfinite(age)) {
                        outBucket->ageSum += static_cast<double>(age);
                    }
                    MixInt(outBucket->citH, homeId);
                    MixInt(outBucket->citH, curBldId);
                    MixInt(outBucket->citH, destBldId);
                    MixInt(outBucket->citH, f71C);
                    MixInt(outBucket->citH, f748);
                    MixQuantizedFloat(outBucket->citH, age);
                }
                ok = true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static void LogDesyncCitizenBuckets(BYTE* w, long long nc, unsigned long long tick)
{
    if (nc <= 0) return;
    static constexpr long long kCitBucketSize = 512;
    DesyncCitRow foreignRing[16] = {};
    int foreignWrite = 0;
    int foreignCount = 0;

    for (long long start = 0; start < nc; start += kCitBucketSize) {
        long long end = start + kCitBucketSize;
        if (end > nc) end = nc;
        DesyncCitBucketAcc bucket = {};
        if (!ReadDesyncCitizenBucketChunk(w, start, end, &bucket, foreignRing, &foreignWrite, &foreignCount)) {
            break;
        }
        Logf("republicmp  DESYNC_DUMP[cit_bucket] t=%llu range=%lld..%lld living=%lld foreign=%lld foreignWorkers=%lld tourists=%lld ageSum=%.2f citH=%016llX",
             tick, bucket.startIdx, bucket.endIdx, bucket.living, bucket.foreign,
             bucket.foreignWorkers, bucket.tourists, bucket.ageSum, bucket.citH);
    }

    if (foreignCount > 0) {
        const int first = (foreignCount < 16) ? 0 : foreignWrite;
        for (int k = 0; k < foreignCount; ++k) {
            const DesyncCitRow& r = foreignRing[(first + k) % 16];
            Logf("republicmp  DESYNC_DUMP[cit_foreign] t=%llu i=%lld home=%d bld=%d dst=%d age=%.2f",
                 tick, r.idx, r.homeId, r.curBldId, r.destBldId, r.age);
        }
    }
}

static void EmitDesyncCitSampleZone(unsigned long long tick, const char* zone,
                                    const DesyncCitRow* rows, int count)
{
    for (int i = 0; i < count; ++i) {
        const DesyncCitRow& r = rows[i];
        Logf("republicmp  DESYNC_DUMP[cit_sample] t=%llu zone=%s i=%lld home=%d bld=%d dst=%d age=%.2f flags=(%d,%d,%u) pos=(%.2f,%.2f,%.2f)",
             tick, zone, r.idx, r.homeId, r.curBldId, r.destBldId, r.age,
             r.flag71C, r.flag748, r.dorm, r.pos[0], r.pos[1], r.pos[2]);
    }
}

static void LogDesyncCitizens(BYTE* w, unsigned long long tick)
{
    DesyncCitSnapshot snap = {};
    if (!ReadDesyncCitizensSnapshot(w, &snap)) return;
    Logf("republicmp  DESYNC_DUMP[cit_sum] t=%llu total=%lld living=%lld foreign=%lld homeless=%lld foreignWorkers=%lld tourists=%lld liveTick=%llu",
         tick, snap.total, snap.living, snap.foreign, snap.homeless,
         snap.foreignWorkers, snap.tourists, Determinism_StepCount());
    LogDesyncCitizenBuckets(w, snap.total, tick);
    EmitDesyncCitSampleZone(tick, "head", snap.head, snap.headCount);
    EmitDesyncCitSampleZone(tick, "mid", snap.mid, snap.midCount);
    for (int i = 0; i < snap.tailCount; ++i) {
        const DesyncCitRow& r = snap.tail[i];
        Logf("republicmp  DESYNC_DUMP[cit] t=%llu i=%lld home=%d bld=%d dst=%d age=%.2f flags=(%d,%d,%u) pos=(%.2f,%.2f,%.2f)",
             tick, r.idx, r.homeId, r.curBldId, r.destBldId, r.age, r.flag71C, r.flag748, r.dorm, r.pos[0], r.pos[1], r.pos[2]);
    }
}

static void LogDesyncSpace(BYTE* w, unsigned long long tick)
{
    float orbitClock = 0.0f;
    long long nOrbits = 0;
    const BYTE* ob = nullptr;
    const BYTE* oe = nullptr;
    DiagLog_BeginSafeSeh();
    __try {
        orbitClock = *(const float*)(w + WORLD_ORBIT_CLOCK_OFFSET);
        ob = *(const BYTE* const*)(w + WORLD_ORBITS_VEC_OFFSET);
        oe = *(const BYTE* const*)(w + WORLD_ORBITS_VEC_OFFSET + 8);
        if (ob && oe >= ob && ((uintptr_t)(oe - ob) % ORBIT_SLOT_STRIDE) == 0) {
            nOrbits = (long long)((oe - ob) / ORBIT_SLOT_STRIDE);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        nOrbits = 0;
    }
    DiagLog_EndSafeSeh();
    Logf("republicmp  DESYNC_DUMP[space] t=%llu orbitClock=%.4f orbitCount=%lld", tick, orbitClock, nOrbits);

    long long orbLimit = (nOrbits > 16) ? 16 : nOrbits;
    for (long long i = 0; i < orbLimit; ++i) {
        int orbType = 0;
        float f0 = 0.0f, startClock = 0.0f;
        DiagLog_BeginSafeSeh();
        __try {
            const BYTE* slot = ob + i * ORBIT_SLOT_STRIDE;
            f0 = *(const float*)slot;
            orbType = *(const int*)(slot + ORBIT_SLOT_TYPE_OFFSET);
            startClock = *(const float*)(slot + ORBIT_SLOT_START_CLOCK_OFFSET);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        DiagLog_EndSafeSeh();
        Logf("republicmp  DESYNC_DUMP[orbit] t=%llu i=%lld type=%d f0=%.3f start=%.3f",
             tick, i, orbType, f0, startClock);
    }

    long long nv = ListCount(WORLD_VEHICLES_OFFSET);
    long long vehLimit = (nv > 256) ? 256 : nv;
    for (long long i = 0; i < vehLimit; ++i) {
        bool active = false;
        unsigned id = 0;
        int orbIdx = -1, tgtIdx = -1, flState = 0, dockSlot = -1;
        float prog = 0.0f;
        DiagLog_BeginSafeSeh();
        __try {
            BYTE** vl = *(BYTE***)(w + WORLD_VEHICLES_OFFSET);
            BYTE* v = vl ? vl[i] : nullptr;
            if (v && IsPointerLikeX64((uint64_t)(uintptr_t)v) && HasActiveSpaceVehicleState(v)) {
                active = true;
                id = *(const unsigned*)(v + VEH_INDEX_OFFSET);
                flState = *(const int*)(v + VEH_ROCKET_FLIGHT_STATE_OFFSET);
                orbIdx = *(const int*)(v + VEH_ORBIT_INDEX_OFFSET);
                tgtIdx = *(const int*)(v + VEH_TARGET_ORBIT_INDEX_OFFSET);
                dockSlot = *(const int*)(v + VEH_SPACE_DOCK_SLOT_OFFSET);
                prog = *(const float*)(v + VEH_ROCKET_PROGRESS_OFFSET);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            active = false;
        }
        DiagLog_EndSafeSeh();
        if (active) {
            Logf("republicmp  DESYNC_DUMP[space_veh] t=%llu i=%lld id=%u state=%d orb=%d tgt=%d dock=%d prog=%.4f",
                 tick, i, id, flState, orbIdx, tgtIdx, dockSlot, prog);
        }
    }
    if (TwoStates_IsActive()) {
        TwoStates_LogSpaceDesyncDetails();
    }
}

static void MixNetworkEndpointPos(const BYTE* seg, unsigned nodeOff, unsigned long long& h)
{
    const BYTE* node = nullptr;
    if (!SafeReadPod(seg + nodeOff, &node) || !node || !IsPointerLikeX64((uint64_t)(uintptr_t)node)) {
        MixInt(h, -1);
        return;
    }
    float pos[3] = {};
    if (!SafeMemcpyPod(pos, node + 4, sizeof(pos))) {
        MixInt(h, -1);
        return;
    }
    MixQuantizedCoord01(h, pos[0]);
    MixQuantizedCoord01(h, pos[1]);
    MixQuantizedCoord01(h, pos[2]);
}

static void HashNetworkMgrSegRange(BYTE** segList, long long start, long long end, unsigned long long& h)
{
    for (long long s = start; s < end; ++s) {
        MixInt(h, static_cast<int>(s));
        BYTE* seg = nullptr;
        if (!SafeReadPod(segList + s, &seg) || !seg ||
            !IsPointerLikeX64((uint64_t)(uintptr_t)seg)) {
            MixInt(h, -1);
            continue;
        }
        int segType = -1;
        int segDir = -1;
        (void)SafeReadPod(seg + SEG_TYPE_OFFSET, &segType);
        (void)SafeReadPod(seg + SEG_DIRECTION_OFFSET, &segDir);
        MixInt(h, segType);
        MixInt(h, segDir);
        MixSegmentSnowTopology(seg, h);
        MixNetworkEndpointPos(seg, 0x20u, h);
        MixNetworkEndpointPos(seg, 0x28u, h);
    }
}

static bool ReadNetworkBucketHash(BYTE* mgr, bool isSeg, long long start, long long end,
                                  unsigned long long* outH, int* outCount)
{
    if (!mgr || !outH || !outCount || start < 0 || end <= start) return false;
    *outH = 0xcbf29ce484222325ull;
    *outCount = static_cast<int>(end - start);
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        const unsigned vecOff = isSeg ? MGR_SEGMENTS_BEGIN_OFFSET : NET_NODES_OFFSET;
        BYTE** list = nullptr;
        if (SafeReadPod(mgr + vecOff, &list) && list && IsPointerLikeX64((uint64_t)(uintptr_t)list)) {
            if (isSeg) {
                HashNetworkMgrSegRange(list, start, end, *outH);
            } else {
                HashNetworkMgrNodeRange(list, start, end, *outH);
            }
            ok = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static void EmitNetworkKindBuckets(BYTE* mgr, const char* netName, bool isSeg, long long total,
                                   unsigned long long tick)
{
    if (!mgr || total <= 0) return;
    static constexpr long long kNetBucketSize = 64;
    static constexpr long long kMaxBucketsPerKind = 16;
    const long long totalBuckets = (total + kNetBucketSize - 1) / kNetBucketSize;
    const char* kind = isSeg ? "seg" : "node";

    for (long long b = 0; b < totalBuckets; ++b) {
        if (totalBuckets > kMaxBucketsPerKind && b >= 8 && b < totalBuckets - 8) {
            if (b == 8) {
                Logf("republicmp  DESYNC_DUMP[net_bucket_skip] t=%llu net=%s kind=%s skippedBuckets=%lld total=%lld",
                     tick, netName, kind, totalBuckets - kMaxBucketsPerKind, total);
            }
            continue;
        }
        const long long start = b * kNetBucketSize;
        long long end = start + kNetBucketSize;
        if (end > total) end = total;
        unsigned long long h = 0;
        int n = 0;
        if (ReadNetworkBucketHash(mgr, isSeg, start, end, &h, &n)) {
            Logf("republicmp  DESYNC_DUMP[net_bucket] t=%llu net=%s kind=%s range=%lld..%lld n=%d h=%016llX",
                 tick, netName, kind, start, end - 1, n, h);
        }
    }
}

struct DesyncWeatherSnapshot {
    float temp;
    float tempTarget;
    float tempTimer;
    float snowTimer;
    float precip;
    float wetness;
    float wind;
    float windTarget;
    float windTimer;
    int   snowing;
    int   season;
    int   sky;
    unsigned long long weatherH;
};

static void ReadDesyncWeatherSnapshotSeh(const BYTE* w, DesyncWeatherSnapshot* out)
{
    memset(out, 0, sizeof(*out));
    if (!IsCanonicalAlignedPtrX64(w, 1u)) return;
    unsigned long long wh = 0xcbf29ce484222325ull;
    DiagLog_BeginSafeSeh();
    __try {
        out->temp = *reinterpret_cast<const float*>(w + WORLD_WEATHER_TEMP_OFFSET);
        out->tempTarget = *reinterpret_cast<const float*>(w + WORLD_WEATHER_TEMP_TARGET_OFFSET);
        out->tempTimer = *reinterpret_cast<const float*>(w + WORLD_WEATHER_TEMP_TIMER_OFFSET);
        out->snowing = *reinterpret_cast<const int*>(w + WORLD_WEATHER_SNOWING_OFFSET);
        out->snowTimer = *reinterpret_cast<const float*>(w + WORLD_WEATHER_SNOW_TIMER_OFFSET);
        out->season = *reinterpret_cast<const int*>(w + WORLD_WEATHER_SEASON_OFFSET);
        out->sky = *reinterpret_cast<const int*>(w + WORLD_WEATHER_SKY_OFFSET);
        out->precip = *reinterpret_cast<const float*>(w + WORLD_WEATHER_PRECIP_OFFSET);
        out->wetness = *reinterpret_cast<const float*>(w + WORLD_WEATHER_WETNESS_OFFSET);
        out->wind = *reinterpret_cast<const float*>(w + WORLD_WEATHER_WIND_OFFSET);
        out->windTarget = *reinterpret_cast<const float*>(w + WORLD_WEATHER_WIND_TARGET_OFFSET);
        out->windTimer = *reinterpret_cast<const float*>(w + WORLD_WEATHER_WIND_TIMER_OFFSET);
        MixDeterministicWeather(w, wh);
        out->weatherH = wh;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out->weatherH = 0ULL;
    }
    DiagLog_EndSafeSeh();
}

static unsigned long long ComputeNetSegSubHashSeh(BYTE* w)
{
    if (!IsCanonicalAlignedPtrX64(w, 1u)) return 0ULL;
    unsigned long long h = 0xcbf29ce484222325ull;
    DiagLog_BeginSafeSeh();
    __try {
        HashAllNetworkManagers(w, h);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        h = 0ULL;
    }
    DiagLog_EndSafeSeh();
    return h;
}

static void ReadEngineBlendSkyIniNameSeh(const BYTE* exeBase, char* outBuf, size_t outCap)
{
    if (!outBuf || outCap == 0u) return;
    strncpy_s(outBuf, outCap, "<none>", _TRUNCATE);
    if (!IsCanonicalAlignedPtrX64(exeBase, 1u)) return;
    char localBuf[64] = {};
    bool haveStr = false;
    bool hasSkyPtr = false;
    DiagLog_BeginSafeSeh();
    __try {
        const BYTE* engine = *reinterpret_cast<const BYTE* const*>(exeBase + ENGINE_RVA);
        if (IsCanonicalAlignedPtrX64(engine)) {
            const BYTE* skyLight = *reinterpret_cast<const BYTE* const*>(
                engine + C3D_ENGINE_BLEND_FROM_SKY_OFF);
            if (IsCanonicalAlignedPtrX64(skyLight)) {
                hasSkyPtr = true;
                const char* iniStr = reinterpret_cast<const char*>(
                    skyLight + C3D_LIGHTING_INI_NAME_OFF);
                size_t len = 0u;
                while (len + 1u < sizeof(localBuf)) {
                    const unsigned char ch = static_cast<unsigned char>(iniStr[len]);
                    if (ch == 0u) break;
                    if (ch < 0x20u || ch >= 0x7Fu) {
                        len = 0u;
                        break;
                    }
                    localBuf[len++] = static_cast<char>(ch);
                }
                localBuf[len] = '\0';
                haveStr = (len > 0u);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        haveStr = false;
        hasSkyPtr = false;
    }
    DiagLog_EndSafeSeh();
    if (haveStr) {
        strncpy_s(outBuf, outCap, localBuf, _TRUNCATE);
    } else if (hasSkyPtr) {
        strncpy_s(outBuf, outCap, "<empty>", _TRUNCATE);
    }
}

static void LogDesyncWeather(BYTE* w, unsigned long long tick)
{
    DesyncWeatherSnapshot snap = {};
    ReadDesyncWeatherSnapshotSeh(w, &snap);
    const unsigned long long netSegH = ComputeNetSegSubHashSeh(w);
    char skyIni[64] = {};
    ReadEngineBlendSkyIniNameSeh(g_exeBase, skyIni, sizeof(skyIni));
    Logf("republicmp  DESYNC_DUMP[weather] t=%llu temp=%.2f target=%.2f tempT=%.2f snow=%d snowT=%.2f season=%d sky=%d precip=%.4f wet=%.3f wind=(%.2f,%.2f,%.2f) weatherH=%016llX netSegH=%016llX skyIni=%s",
         tick, snap.temp, snap.tempTarget, snap.tempTimer, snap.snowing, snap.snowTimer, snap.season,
         snap.sky, snap.precip, snap.wetness, snap.wind, snap.windTarget, snap.windTimer,
         snap.weatherH, netSegH, skyIni);
}

struct RoadSegSnowInfo {
    int type;
    int dir;
    int snowLen;
    int snowNZ;
    int snowMax;
    unsigned long long snowH;
};

static void AccumulateSnowByteStatsRaw(const uint8_t* bytes, int len, RoadSegSnowInfo* out)
{
    out->snowLen = len;
    for (int k = 0; k < len; ++k) {
        const uint8_t v = bytes[k];
        if (v != 0u) ++out->snowNZ;
        if (static_cast<int>(v) > out->snowMax) out->snowMax = static_cast<int>(v);
    }
    Mix(out->snowH, bytes, static_cast<size_t>(len));
}

static bool ReadRoadSegSnowRowSeh(BYTE* mgr, long long idx, RoadSegSnowInfo* out)
{
    memset(out, 0, sizeof(*out));
    out->type = -1;
    out->dir = -1;
    out->snowH = 0xcbf29ce484222325ull;
    if (!IsCanonicalAlignedPtrX64(mgr) || idx < 0) return false;
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        BYTE** listBeg = *reinterpret_cast<BYTE***>(mgr + MGR_SEGMENTS_BEGIN_OFFSET);
        BYTE** listEnd = *reinterpret_cast<BYTE***>(mgr + MGR_SEGMENTS_BEGIN_OFFSET + 8u);
        if (IsCanonicalAlignedPtrX64(listBeg) && listEnd > listBeg &&
            static_cast<size_t>(idx) < static_cast<size_t>(listEnd - listBeg)) {
            BYTE* seg = listBeg[idx];
            if (IsCanonicalAlignedPtrX64(seg)) {
                out->type = *reinterpret_cast<const int*>(seg + SEG_TYPE_OFFSET);
                out->dir = *reinterpret_cast<const int*>(seg + SEG_DIRECTION_OFFSET);
                const uint8_t* bytes = nullptr;
                int len = 0;
                if (TryGetSegmentSnowSliceRaw(seg, &bytes, &len)) {
                    AccumulateSnowByteStatsRaw(bytes, len, out);
                }
                ok = true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static void EmitRoadSegmentSnowSummary(BYTE* mgr, const char* netName, long long segs,
                                       unsigned long long tick)
{
    if (!mgr || segs <= 0) return;
    const long long start = (segs > 16) ? (segs - 16) : 0;
    for (long long s = start; s < segs; ++s) {
        RoadSegSnowInfo info = {};
        if (ReadRoadSegSnowRowSeh(mgr, s, &info)) {
            Logf("republicmp  DESYNC_DUMP[net_seg] t=%llu net=%s s=%lld type=%d dir=%d snowLen=%d snowNZ=%d snowMax=%d snowH=%016llX",
                 tick, netName, s, info.type, info.dir, info.snowLen, info.snowNZ, info.snowMax, info.snowH);
        }
    }
}

static void LogDesyncNetworks(BYTE* w, unsigned long long tick)
{
    LogDesyncWeather(w, tick);
    for (int i = 0; i < (int)(sizeof(kNetworkDescs) / sizeof(kNetworkDescs[0])); ++i) {
        const NetworkHashDesc& desc = kNetworkDescs[i];
        unsigned long long netH = 0xcbf29ce484222325ull;
        long long nodes = -1, segs = -1;
        int lastType = -1, lastDir = -1;
        bool ok = false;
        BYTE* mgr = nullptr;
        DiagLog_BeginSafeSeh();
        __try {
            mgr = *(BYTE**)(w + desc.worldOff);
            if (!mgr || IsPointerLikeX64((uint64_t)(uintptr_t)mgr)) {
                HashSingleNetworkMgr(mgr, netH, nodes, segs, lastType, lastDir);
                ok = true;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ok = false;
        }
        DiagLog_EndSafeSeh();
        if (ok) {
            Logf("republicmp  DESYNC_DUMP[net] t=%llu i=%d off=0x%X name=%s nodes=%lld segs=%lld h=%016llX last=(%d,%d)",
                 tick, i, desc.worldOff, desc.name, nodes, segs, netH, lastType, lastDir);
            if (mgr) {
                EmitNetworkKindBuckets(mgr, desc.name, false, nodes, tick);
                EmitNetworkKindBuckets(mgr, desc.name, true, segs, tick);
                if ((desc.worldOff == 0xF840u || desc.worldOff == 0xF848u) && segs > 0) {
                    EmitRoadSegmentSnowSummary(mgr, desc.name, segs, tick);
                }
            }
        } else {
            Logf("republicmp  DESYNC_DUMP[net] t=%llu i=%d off=0x%X name=%s fault=1",
                 tick, i, desc.worldOff, desc.name);
        }
    }
}

static void LogDesyncMoneyPrices(BYTE* w, unsigned long long tick)
{
    float midTimer = 0.0f;
    (void)SafeReadPod(g_exeBase + MIDDAY_PRICE_TIMER_RVA, &midTimer);
    double prices[10] = {};
    int count = 0;
    long long totalRes = 0;
    unsigned long long allPricesH = 0xcbf29ce484222325ull;
    char customTail[256] = {};
    size_t tailPos = 0;
    int tailShown = 0;
    DiagLog_BeginSafeSeh();
    __try {
        const BYTE* rb = *(const BYTE* const*)(w + WORLD_RESOURCES_OFFSET);
        const BYTE* re = *(const BYTE* const*)(w + WORLD_RESOURCES_OFFSET + 8);
        if (rb && re > rb && IsPointerLikeX64((uint64_t)(uintptr_t)rb) &&
            ((uintptr_t)(re - rb) % WORLD_RESOURCE_STRIDE) == 0) {
            totalRes = (long long)((re - rb) / WORLD_RESOURCE_STRIDE);
            if (totalRes > static_cast<long long>(MAX_WORLD_RESOURCE_ENTRIES)) {
                totalRes = static_cast<long long>(MAX_WORLD_RESOURCE_ENTRIES);
            }
            for (long long i = 0; i < totalRes; ++i) {
                const BYTE* resRec = rb + (size_t)i * WORLD_RESOURCE_STRIDE;
                constexpr unsigned kWorldResourceUsdPriceOff = 0x58u; // USD price right before +0x5C RUB price
                float pUsd = *(const float*)(resRec + kWorldResourceUsdPriceOff);
                float pRub = *(const float*)(resRec + WORLD_RESOURCE_RUB_PRICE_OFF);
                if (i < 10) {
                    prices[count++] = isfinite(pRub) ? (double)pRub : -1.0;
                }
                MixInt(allPricesH, static_cast<int>(i));
                MixName(allPricesH, reinterpret_cast<const char*>(resRec));
                MixQuantizedFloat(allPricesH, pRub);
                MixQuantizedFloat(allPricesH, pUsd);
                if (i >= 51 && tailShown < 8 && resRec[0] >= 0x20u && resRec[0] < 0x7Fu &&
                    tailPos + 16 < sizeof(customTail)) {
                    char nameBuf[32] = {};
                    size_t nLen = 0;
                    while (nLen + 1 < sizeof(nameBuf) && resRec[nLen] >= 0x20u && resRec[nLen] < 0x7Fu) {
                        nameBuf[nLen] = static_cast<char>(resRec[nLen]);
                        ++nLen;
                    }
                    nameBuf[nLen] = '\0';
                    const double safeRub = isfinite(pRub) ? static_cast<double>(pRub) : -1.0;
                    const double safeUsd = isfinite(pUsd) ? static_cast<double>(pUsd) : -1.0;
                    int wr = _snprintf_s(customTail + tailPos, sizeof(customTail) - tailPos, _TRUNCATE,
                                         "%s#%lld:%s=%.3f/%.3f", tailShown > 0 ? "," : "",
                                         i, nameBuf, safeRub, safeUsd);
                    if (wr > 0) {
                        tailPos += static_cast<size_t>(wr);
                        ++tailShown;
                    }
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        count = 0;
        totalRes = 0;
    }
    DiagLog_EndSafeSeh();
    char buf[256] = {};
    size_t pos = 0;
    for (int i = 0; i < count && pos + 16 < sizeof(buf); ++i) {
        int written = _snprintf_s(buf + pos, sizeof(buf) - pos, _TRUNCATE, "%s%.5f", i > 0 ? "," : "", prices[i]);
        if (written <= 0) break;
        pos += (size_t)written;
    }
    Logf("republicmp  DESYNC_DUMP[money] t=%llu midDayTimer=%.6f rubPrices(%d)=[%s]", tick, midTimer, count, buf);
    if (totalRes > 10) {
        Logf("republicmp  DESYNC_DUMP[res_prices] t=%llu totalRes=%lld priceH=%016llX customTail=[%s]",
             tick, totalRes, allPricesH, customTail);
    }
}

void StateHash_LogDesyncBreakdown(const char* what, unsigned long long tick)
{
    if ((H && H->log) &&
        (!what || strstr(what, "plugins") != nullptr || CoopPluginSync_GetActiveRegisteredCount() > 0u)) {
        CoopPluginSync_LogDesyncBreakdown(tick);
    }
    if (!g_exeBase || !H || !H->log) return;
    BYTE* w = g_exeBase + WORLD_RVA;
    if (!what || strstr(what, "money") != nullptr) {
        LogDesyncMoneyPrices(w, tick);
    }
    if (!what || strstr(what, "veh") != nullptr) {
        LogDesyncVehicles(w, tick);
    }
    if (!what || strstr(what, "networks") != nullptr) {
        LogDesyncNetworks(w, tick);
    } else if (strstr(what, "weather") != nullptr) {
        LogDesyncWeather(w, tick);
    }
    if (what && (strstr(what, "bld") != nullptr || strstr(what, "buildings") != nullptr)) {
        LogDesyncBuildingsOrConstructions(w, WORLD_BUILDINGS_OFFSET, "bld", 256, true, tick);
    }
    if (what && (strstr(what, "con-progress") != nullptr || strstr(what, "constructions") != nullptr)) {
        LogDesyncBuildingsOrConstructions(w, WORLD_CONSTRUCTIONS_OFFSET, "con", 128, false, tick);
    }
    if (!what || strstr(what, "cit") != nullptr) {
        LogDesyncCitizens(w, tick);
    }
    if (!what || strstr(what, "space") != nullptr) {
        LogDesyncSpace(w, tick);
    }
}

unsigned long long StateHash_All(const StateSummary& s)
{
    unsigned long long h = 0xcbf29ce484222325ull;
    Mix(h, &s.hashClock, 8);
    Mix(h, &s.hashBuildings, 8);
    Mix(h, &s.hashConstructions, 8);
    Mix(h, &s.hashVehicles, 8);
    Mix(h, &s.hashVehiclesPos, 8);
    Mix(h, &s.hashCitizens, 8);
    Mix(h, &s.hashNetworks, 8);
    Mix(h, &s.hashLines, 8);
    Mix(h, &s.hashLoans, 8);
    Mix(h, &s.hashResearch, 8);
    Mix(h, &s.hashSpace, 8);
    Mix(h, &s.hashPlugins, 8);
    return h;
}
