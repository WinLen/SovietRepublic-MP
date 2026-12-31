// SPDX-License-Identifier: GPL-3.0-only
// See vehicle_soft_sync.h.
#include "vehicle_soft_sync.h"
#include "../../lockstep/commands.h"
#include "../../lockstep/lockstep_net.h"
#include "../../lockstep/world_refs.h"
#include "../../determinism/determinism.h"
#include "../../determinism/held_frame.h"
#include "../../determinism/state_hash.h"
#include "../../session/two_states.h"
#include "../../core/engine_rva.h"
#include "../../core/diag_log.h"
#include "../../core/safe_mem.h"
#include <algorithm>
#include <cmath>
#include <math.h>
#include <memory>
#include <string.h>
#include <vector>

#define VEH_CUR_BLD_OFFSET 0x4F0
#ifndef VEH_SPEED_OFFSET
#define VEH_SPEED_OFFSET 0xD44
#endif
#define VEH_NODE0_OFFSET 0xD98
#define VEH_WEAR0_OFFSET 0x1880
#define VEH_WEAR1_OFFSET 0x1BAC
#define VEH_WEAR2_OFFSET 0x1BD4

#define CARGO_ENTRY_SIZE 0x10
#define CARGO_AMOUNT_OFFSET 0x08

#define SOFT_SYNC_BATCH_MAX 20
#define SOFT_SYNC_BLD_BATCH_MAX 16
#define SOFT_SYNC_BLD_NORMAL_MAX SOFT_SYNC_BLD_BATCH_MAX
#define SOFT_SYNC_BLD_ACTIVE_PRIO_MAX 12
#define SOFT_SYNC_BLD_SLOTS_MAX 16
#define SOFT_SYNC_BLD_SLOT_ENTRIES_MAX 12
#define SOFT_SYNC_INTERVAL_TICKS 180 // base cadence (6s); scales down to 15 ticks on large cities (>256 blds)
#define SOFT_SYNC_MIN_PERIODIC_TICKS 15
#define SOFT_SYNC_POST_SWEEP_QUIET_TICKS 15ULL
#define MAX_VEHICLES_SCAN 65536
#define MAX_BUILDINGS_SCAN 131072
// Upper bound for per-slot / per-vehicle cargo vectors (vanilla 61 + custom DLL resources >= 65+).
static constexpr size_t kMaxLocalCargoEntries = 256u;

#pragma pack(push, 1)
struct VehicleSoftSyncEntry {
    int place;
    unsigned vehicleId;
    int currentBldId;
    int scheduleIdx;
    float fuel;
    float speed;
    float wear[3];
    float pos[3];
    unsigned short cargoCount;
    unsigned short flags;
    unsigned cargoResHash[SOFT_SYNC_VEH_CARGO_MAX];
    float cargoAmount[SOFT_SYNC_VEH_CARGO_MAX];
    float passengers;
    float workers;
    float students;
    float tourists;
    float currentBldPosX;
    float currentBldPosZ;
};

struct VehicleSoftSyncTreasury {
    unsigned magic; // 0x54525359 ('TRSY')
    unsigned flags; // bit 0: treasury valid, bit 1: TwoStates active
    double worldRub;
    double worldUsd;
    double stateRub[2];
    double stateUsd[2];
};

struct VehicleSoftSyncBldEntry {
    int place;
    int bldId;
    float progress;
    float produced;
    unsigned char slotCount;
    unsigned char slotEntryCount[SOFT_SYNC_BLD_SLOTS_MAX];
    unsigned char reserved;
    unsigned resHash[SOFT_SYNC_BLD_SLOTS_MAX][SOFT_SYNC_BLD_SLOT_ENTRIES_MAX];
    float amount[SOFT_SYNC_BLD_SLOTS_MAX][SOFT_SYNC_BLD_SLOT_ENTRIES_MAX];
    float posX;
    float posY;
    float posZ;
    int16_t category;
};

struct VehicleSoftSyncBldBatch {
    unsigned magic; // 0x42535447 ('BSTG')
    unsigned count;
    VehicleSoftSyncBldEntry entries[SOFT_SYNC_BLD_BATCH_MAX];
};

struct VehicleSoftSyncBldRolloverEntry {
    float utilRatio; // BLD_UTILIZATION_RATIO_OFFSET (+0xDE0)
    float prodTimer; // BLD_PRODUCED_TIMER_OFFSET (+0xDE8)
};

struct VehicleSoftSyncBldRolloverBatch {
    unsigned magic; // 0x42524C56 ('BRLV')
    unsigned count;
    VehicleSoftSyncBldRolloverEntry entries[SOFT_SYNC_BLD_BATCH_MAX];
};

struct VehicleSoftSyncMsg {
    unsigned count;
    VehicleSoftSyncEntry entries[SOFT_SYNC_BATCH_MAX];
};

struct VehicleSoftSyncResearchBatch {
    unsigned magic; // VSS_RESEARCH_PROGRESS_MAGIC (0x52534831u)
    unsigned count;
    VehicleSoftSyncResearchEntry entries[SOFT_SYNC_RESEARCH_ITEMS_MAX];
};
#pragma pack(pop)

static_assert(sizeof(VehicleSoftSyncEntry) == 156,
              "VehicleSoftSyncEntry wire size must be 156 bytes");
static_assert(sizeof(VehicleSoftSyncBldRolloverEntry) == 8u,
              "VehicleSoftSyncBldRolloverEntry wire size must be 8 bytes");
static_assert(sizeof(VehicleSoftSyncMsg) + sizeof(VehicleSoftSyncTreasury) + sizeof(VehicleSoftSyncBldBatch) +
                  sizeof(VehicleSoftSyncBldRolloverBatch) + sizeof(VehicleSoftSyncResearchBatch) <= LS_MAX_PAYLOAD,
              "SoftSync wire packet must fit in LS_MAX_PAYLOAD");

#define VSS_TREASURY_MAGIC 0x54525359u
#define VSS_BLD_STORAGE_MAGIC 0x42535447u
#define VSS_BLD_ROLLOVER_MAGIC 0x42524C56u
#define VSS_ENTRY_FLAG_EXACT_CARGO 1u
#define VSS_ENTRY_FLAG_HAS_STOP_COUNT 2u
#define VSS_ENTRY_FLAG_EMPTY_STOPS 4u
#define BLD_PRODUCED_TIMER_OFFSET (BLD_PRODUCED_OFFSET + 4)

static const unsigned kVehicleNodeOffsets[6] = { 0xD98, 0xE54, 0xF10, 0xFCC, 0x10B8, VEH_SIXTH_NODE_OFFSET };

struct SoftSyncHostSweepState {
    bool active;
    bool urgent;
    bool needsUrgentTopUp;
    bool researchSent;
    unsigned blds;
    unsigned vehs;
    int sentBatches;
    int maxPerTick;
    int ticks;
    bool hitCap;
    unsigned bldSent;
    unsigned vehSent;
    size_t bldRemaining;
    size_t conRemaining;
    size_t vehPass1Remaining;
    size_t vehPass2Remaining;
};

static volatile LONG g_immediateRequested = 0;
static volatile LONG g_urgentSweepRequested = 0;
static int g_immediateSweepLeft = 0;
static size_t g_rollingCursor = 0;
static size_t g_parkedRollingCursor = 0;
static size_t g_bldRollingCursor = 0;
static size_t g_activeBldRollingCursor = 0;
static size_t g_conRollingCursor = 0;
static unsigned long long g_lastImmediateTick = 0;
static unsigned long long g_lastSweepDoneTick = 0;
static unsigned g_schedDiffLogs = 0;
static unsigned g_catchupLogs = 0;
static ULONGLONG g_lastCatchupLogMs = 0;
static unsigned g_healSamplesInWindow = 0;
static ULONGLONG g_lastHealSampleMs = 0;
static SoftSyncHostSweepState g_hostSweep = {};
static VehicleSoftSyncDiagStats g_vssDiag = {};
static unsigned g_lastSweepBldSent = 0;
static unsigned g_lastSweepVehSent = 0;
static unsigned long long g_researchUpdatedCount = 0;

struct SoftSyncHostScratch {
    VehicleSoftSyncMsg msg;
    VehicleSoftSyncTreasury tr;
    VehicleSoftSyncBldBatch bldBatch;
    VehicleSoftSyncBldRolloverBatch rollBatch;
    VehicleSoftSyncResearchBatch researchBatch;
    BYTE wireBuf[sizeof(VehicleSoftSyncMsg) + sizeof(VehicleSoftSyncTreasury) +
                 sizeof(VehicleSoftSyncBldBatch) + sizeof(VehicleSoftSyncBldRolloverBatch) +
                 sizeof(VehicleSoftSyncResearchBatch)];
};
static SoftSyncHostScratch g_hostTickScratch = {};

struct MissIdSlot {
    uint32_t id;
    int place;
    BYTE* ptr;
    uint32_t stamp;
};
struct MissIdTable {
    std::vector<MissIdSlot> slots;
    uint32_t stamp;
};
static MissIdTable g_vehMissTable;

struct ResHashCacheSlot {
    unsigned hash;
    const char* ptr;
    uint32_t stamp;
};
static constexpr size_t kResHashCacheSize = 1024u;
static ResHashCacheSlot g_resHashCache[kResHashCacheSize] = {};
static uint32_t g_resHashCacheStamp = 0;
static const BYTE* g_resCacheBegin = nullptr;
static const BYTE* g_resCacheEnd = nullptr;
static const char* const* g_resCacheWasteBegin = nullptr;
static const char* const* g_resCacheWasteEnd = nullptr;

static constexpr int16_t  kBldCatFarmField               = static_cast<int16_t>(BLD_CAT_FARM_FIELD);
static constexpr int32_t  kVehCatHelicopter              = 10; // VEHICLETYPE_HELICOPTER (0x68B19D)
static constexpr unsigned kParkedBatchReserveMax         = 4u;
static constexpr unsigned kCoPackedParkedBldReserveMax   = 4u;
static constexpr unsigned kCoIdleHomeReconcileMinStreak  = 2u;
static constexpr unsigned kVehSelfRefPtrOffset           = 0x390u;
static constexpr unsigned kVehApproachAuxBldOffset       = 0x538u;
static constexpr unsigned kVehPrevStopBldOffset          = 0x5E8u;
static constexpr unsigned kVehRepathFlagOffset           = 0x668u;
static constexpr unsigned kVehRepathTimerOffset          = 0x66Cu;
static constexpr unsigned kVehTaskNodesBeginOffset       = 0x6A0u;
static constexpr unsigned kVehTaskNodesEndOffset         = 0x6A8u;
static constexpr unsigned kVehPathSegsBeginOffset        = 0x6B8u;
static constexpr unsigned kVehPathSegsEndOffset          = 0x6C0u;
static constexpr unsigned kVehPathNodeIdxOffset          = 0x700u;
static constexpr unsigned kVehWaypointsAuxBeginOffset    = 0x750u;
static constexpr unsigned kVehWaypointsAuxEndOffset      = 0x758u;
static constexpr unsigned kVehOccNodesBeginOffset        = 0x7B8u;
static constexpr unsigned kVehOccNodesEndOffset          = 0x7C0u;
static constexpr unsigned kBldParkingVecBeginOffset      = 0xB78u;
static constexpr unsigned kBldParkingVecEndOffset        = 0xB80u;
static constexpr unsigned kBldParkingOccBeginOffset      = 0xB90u;
static constexpr unsigned kBldParkedVehiclesBeginOffset  = 0xC70u;
static constexpr unsigned kBldParkedVehiclesEndOffset    = 0xC78u;
static constexpr unsigned kBldParkedVehiclesCapOffset    = 0xC80u;
static constexpr unsigned long long kDockedMismatchForceTicks = 90ULL;
static constexpr unsigned long long kDockedMismatchStaleGapTicks = 600ULL;

struct CoIdleHomeStreakEntry {
    unsigned vehicleId;
    uint16_t count;
    uint16_t active;
};
static constexpr size_t kCoIdleStreakBuckets = 256u;
static CoIdleHomeStreakEntry g_coIdleHomeStreaks[kCoIdleStreakBuckets] = {};

static unsigned AdvanceOrClearCoIdleHomeStreak(unsigned vehicleId, bool isMatchingIdle)
{
    const size_t idx = (static_cast<size_t>(vehicleId) * 2166136261u) & (kCoIdleStreakBuckets - 1u);
    CoIdleHomeStreakEntry& bucket = g_coIdleHomeStreaks[idx];
    if (!isMatchingIdle) {
        if (bucket.active != 0u && bucket.vehicleId == vehicleId) {
            bucket.count = 0u;
            bucket.active = 0u;
        }
        return 0u;
    }
    if (bucket.active != 0u && bucket.vehicleId == vehicleId) {
        if (bucket.count < 0xFFFEu) ++bucket.count;
        return bucket.count;
    }
    bucket.vehicleId = vehicleId;
    bucket.count = 1u;
    bucket.active = 1u;
    return 1u;
}

unsigned VehicleSoftSync_GetCoIdleHomeStreakForTest(unsigned vehicleId)
{
    const size_t idx = (static_cast<size_t>(vehicleId) * 2166136261u) & (kCoIdleStreakBuckets - 1u);
    const CoIdleHomeStreakEntry& bucket = g_coIdleHomeStreaks[idx];
    return (bucket.active != 0u && bucket.vehicleId == vehicleId) ? bucket.count : 0u;
}

struct DockedMismatchStreakSlot {
    unsigned vehicleId;
    unsigned long long firstStep;
    unsigned long long lastStep;
    uint32_t stamp;
};
static constexpr size_t kDockedMismatchTableSize = 256u;
static DockedMismatchStreakSlot g_dockedMismatchSlots[kDockedMismatchTableSize] = {};
static uint32_t g_dockedMismatchStamp = 1u;

static DockedMismatchStreakSlot* FindDockedMismatchSlot(unsigned vehicleId)
{
    const size_t base = (static_cast<size_t>(vehicleId) * 2654435761u) & (kDockedMismatchTableSize - 1u);
    for (size_t probe = 0; probe < 4u; ++probe) {
        DockedMismatchStreakSlot& slot = g_dockedMismatchSlots[(base + probe) & (kDockedMismatchTableSize - 1u)];
        if (slot.stamp == g_dockedMismatchStamp && slot.vehicleId == vehicleId) {
            return &slot;
        }
    }
    return nullptr;
}

static unsigned long long PeekDockedMismatchStreakTicks(unsigned vehicleId)
{
    const DockedMismatchStreakSlot* slot = FindDockedMismatchSlot(vehicleId);
    if (!slot) return 0ULL;
    const unsigned long long curStep = Determinism_StepCount();
    if (curStep < slot->lastStep || (curStep - slot->lastStep) > kDockedMismatchStaleGapTicks ||
        curStep < slot->firstStep) {
        return 0ULL;
    }
    return curStep - slot->firstStep;
}

unsigned long long VehicleSoftSync_GetDockedMismatchStreakTicksForTest(unsigned vehicleId)
{
    return PeekDockedMismatchStreakTicks(vehicleId);
}

static void UpdateDockedMismatchStreakTicks(unsigned vehicleId, bool hasMismatch)
{
    DockedMismatchStreakSlot* existing = FindDockedMismatchSlot(vehicleId);
    if (!hasMismatch) {
        if (existing) existing->stamp = 0u;
        return;
    }
    const unsigned long long curStep = Determinism_StepCount();
    if (existing) {
        if (curStep >= existing->lastStep && (curStep - existing->lastStep) <= kDockedMismatchStaleGapTicks &&
            curStep >= existing->firstStep) {
            existing->lastStep = curStep;
            return;
        }
        existing->firstStep = curStep;
        existing->lastStep = curStep;
        return;
    }
    const size_t base = (static_cast<size_t>(vehicleId) * 2654435761u) & (kDockedMismatchTableSize - 1u);
    DockedMismatchStreakSlot* target = &g_dockedMismatchSlots[base];
    for (size_t probe = 0; probe < 4u; ++probe) {
        DockedMismatchStreakSlot& slot = g_dockedMismatchSlots[(base + probe) & (kDockedMismatchTableSize - 1u)];
        if (slot.stamp != g_dockedMismatchStamp) {
            target = &slot;
            break;
        }
        if (slot.lastStep < target->lastStep) {
            target = &slot;
        }
    }
    target->vehicleId = vehicleId;
    target->firstStep = curStep;
    target->lastStep = curStep;
    target->stamp = g_dockedMismatchStamp;
}

void VehicleSoftSync_Bind(const TsmHost* host)
{
    TsmBind(host);
}

void VehicleSoftSync_Reset()
{
    InterlockedExchange(&g_immediateRequested, 0);
    InterlockedExchange(&g_urgentSweepRequested, 0);
    g_immediateSweepLeft = 0;
    g_rollingCursor = 0;
    g_parkedRollingCursor = 0;
    g_bldRollingCursor = 0;
    g_activeBldRollingCursor = 0;
    g_conRollingCursor = 0;
    g_lastImmediateTick = 0;
    g_lastSweepDoneTick = 0;
    g_schedDiffLogs = 0;
    g_catchupLogs = 0;
    g_lastCatchupLogMs = 0;
    g_healSamplesInWindow = 0;
    g_lastHealSampleMs = 0;
    memset(&g_hostSweep, 0, sizeof(g_hostSweep));
    memset(&g_vssDiag, 0, sizeof(g_vssDiag));
    g_lastSweepBldSent = 0;
    g_lastSweepVehSent = 0;
    g_researchUpdatedCount = 0;
    g_vehMissTable.slots.clear();
    g_vehMissTable.stamp = 0;
    memset(g_resHashCache, 0, sizeof(g_resHashCache));
    g_resHashCacheStamp = 0;
    g_resCacheBegin = nullptr;
    g_resCacheEnd = nullptr;
    g_resCacheWasteBegin = nullptr;
    g_resCacheWasteEnd = nullptr;
    memset(g_dockedMismatchSlots, 0, sizeof(g_dockedMismatchSlots));
    g_dockedMismatchStamp = 1u;
    memset(g_coIdleHomeStreaks, 0, sizeof(g_coIdleHomeStreaks));
}

unsigned VehicleSoftSync_LastSweepBldSentForTest()
{
    return g_lastSweepBldSent;
}

unsigned VehicleSoftSync_LastSweepVehSentForTest()
{
    return g_lastSweepVehSent;
}

void VehicleSoftSync_GetDiagStats(VehicleSoftSyncDiagStats* out)
{
    if (!out) return;
    *out = g_vssDiag;
}

void VehicleSoftSync_RequestImmediate()
{
    InterlockedExchange(&g_immediateRequested, 1);
}

void VehicleSoftSync_RequestImmediateSweep()
{
    if (g_hostSweep.active && g_immediateSweepLeft > 0) {
        if (!g_hostSweep.urgent) {
            g_hostSweep.urgent = true;
            g_hostSweep.needsUrgentTopUp = true;
            g_hostSweep.researchSent = false;
        }
        return;
    }
    InterlockedExchange(&g_urgentSweepRequested, 1);
    g_lastImmediateTick = 0;
    VehicleSoftSync_RequestImmediate();
}

unsigned long long VehicleSoftSync_LastSweepDoneTick()
{
    return g_lastSweepDoneTick;
}

bool VehicleSoftSync_ConsumeImmediateRequestedForTest()
{
    (void)InterlockedExchange(&g_urgentSweepRequested, 0);
    return InterlockedCompareExchange(&g_immediateRequested, 0, 1) == 1;
}

bool VehicleSoftSync_IsUrgentSweepPendingOrActiveForTest()
{
    if (InterlockedCompareExchange(&g_urgentSweepRequested, 0, 0) != 0) return true;
    return g_hostSweep.active && g_hostSweep.urgent && g_immediateSweepLeft > 0;
}

unsigned long long VehicleSoftSync_GetResearchUpdatedForTest()
{
    return g_researchUpdatedCount;
}

static BYTE* ResolveVehicleDirectBld(const BYTE* v)
{
    if (!v) return nullptr;
    BYTE* b = *(BYTE* const*)(v + VEH_CUR_BLD_OFFSET);
    if (b) return b;
    return *(BYTE* const*)(v + VEH_STOPPED_BLD_OFFSET);
}

BYTE* VehicleSoftSync_ResolveEffectiveBld(const BYTE* v)
{
    BYTE* b = ResolveVehicleDirectBld(v);
    if (b || !v) return b;
    const BYTE* parent = *(const BYTE* const*)(v + VEH_LINK_PTR_OFFSET);
    if (!parent) parent = *(const BYTE* const*)(v + VEH_PARENT_PTR_OFFSET);
    if (parent && parent != v) return ResolveVehicleDirectBld(parent);
    return nullptr;
}

// Caller MUST invoke inside an active __try block.
static bool HasValidWorldOrbitsRaw(const BYTE* w)
{
    if (!w || !IsPointerLikeX64((uint64_t)(uintptr_t)w)) return false;
    const BYTE* ob = *(const BYTE* const*)(w + WORLD_ORBITS_VEC_OFFSET);
    const BYTE* oe = *(const BYTE* const*)(w + WORLD_ORBITS_VEC_OFFSET + 8);
    return ob && oe > ob && IsPointerLikeX64((uint64_t)(uintptr_t)ob) &&
           ((uintptr_t)(oe - ob) % ORBIT_SLOT_STRIDE) == 0;
}

static bool IsSpaceVehicleTypeRaw(const BYTE* vt)
{
    if (!vt || !IsPointerLikeX64((uint64_t)(uintptr_t)vt)) return false;
    return *(const BYTE*)(vt + VEH_TYPE_ROCKET_FLAG_OFFSET) != 0 ||
           *(const BYTE*)(vt + VEH_TYPE_SPACECRAFT_FLAG_OFFSET) != 0 ||
           *(const BYTE*)(vt + VEH_TYPE_SPACE_REENTRY_FLAG_OFFSET) != 0;
}

static bool IsSpaceLaunchPadBuildingRaw(const BYTE* b)
{
    if (!b || !IsPointerLikeX64((uint64_t)(uintptr_t)b)) return false;
    const BYTE* bldType = *(const BYTE* const*)(b + BLD_TYPE_OFFSET);
    if (!bldType || !IsPointerLikeX64((uint64_t)(uintptr_t)bldType)) return false;
    const int category = *(const int*)(bldType + BLD_TYPE_CAT_OFF);
    if (category != (int)BLD_CAT_SPACE_LAUNCH_PAD) return false;
    const int subtype = *(const int*)(bldType + BLD_TYPE_SUBTYPE_OFF);
    return subtype == (int)BLD_SUBTYPE_SPACE_LAUNCH_PAD_SMALL ||
           subtype == (int)BLD_SUBTYPE_SPACE_LAUNCH_PAD_BIG;
}

static bool IsVehicleInSpaceFlightRawImpl(const BYTE* w, const BYTE* v, int depth)
{
    if (!v || !IsPointerLikeX64((uint64_t)(uintptr_t)v) || depth > 4) return false;
    if (*(const int32_t*)(v + VEH_ROCKET_FLIGHT_STATE_OFFSET) != 0) return true;
    const void* dockPartner = *(const void* const*)(v + VEH_SPACE_DOCK_PARTNER_OFFSET);
    if (dockPartner && IsPointerLikeX64((uint64_t)(uintptr_t)dockPartner)) {
        return true;
    }

    const BYTE* linkVeh = *(const BYTE* const*)(v + VEH_LINK_PTR_OFFSET);
    if (linkVeh && linkVeh != v && IsVehicleInSpaceFlightRawImpl(w, linkVeh, depth + 1)) return true;
    const BYTE* parentVeh = *(const BYTE* const*)(v + VEH_PARENT_PTR_OFFSET);
    if (parentVeh && parentVeh != v && IsVehicleInSpaceFlightRawImpl(w, parentVeh, depth + 1)) return true;

    const int32_t orbitIdx = *(const int32_t*)(v + VEH_ORBIT_INDEX_OFFSET);
    const int32_t targetOrbitIdx = *(const int32_t*)(v + VEH_TARGET_ORBIT_INDEX_OFFSET);
    const float flightProgress = *(const float*)(v + VEH_ROCKET_PROGRESS_OFFSET);
    // CreateVehicle (0x403FBD) initializes +0x1A68 = 1.0f for EVERY vehicle (trucks, trains, ships, planes).
    // Active space transfer/deorbit/reentry counts down from 0.999f strictly inside (0.0f, 1.0f).
    const bool activeFlightProgress = isfinite(flightProgress) && flightProgress > 1e-6f && flightProgress < (1.0f - 1e-5f);

    const BYTE* vt = *(const BYTE* const*)(v + VEH_TYPE_PTR_OFFSET);
    if (IsSpaceVehicleTypeRaw(vt)) {
        if (orbitIdx >= 0 || targetOrbitIdx != -1 || activeFlightProgress) return true;
        const BYTE* curBld = *(const BYTE* const*)(v + VEH_CUR_BLD_OFFSET);
        if (IsSpaceLaunchPadBuildingRaw(curBld)) return true;
        // Ground transport of $SPACE_SHIP container on a truck (parentVeh != 0) or $SPACE_ROCKET
        // rail wagon behind a locomotive (linkVeh != 0): carrier already verified NOT in space flight.
        if (parentVeh != nullptr || linkVeh != nullptr) return false;
        // Standalone pad rocket or landed reentry capsule: protect from SoftSync mutation.
        return true;
    }

    if ((targetOrbitIdx == -2 || activeFlightProgress) && HasValidWorldOrbitsRaw(w)) {
        return true;
    }
    return false;
}

// Caller MUST invoke inside an active __try block.
static bool IsVehicleInSpaceFlightRaw(const BYTE* w, const BYTE* v)
{
    return IsVehicleInSpaceFlightRawImpl(w, v, 0);
}

static bool IsVehicleInSpaceFlight(const BYTE* w, const BYTE* v)
{
    bool res = false;
    DiagLog_BeginSafeSeh();
    __try {
        res = IsVehicleInSpaceFlightRawImpl(w, v, 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        res = false;
    }
    DiagLog_EndSafeSeh();
    return res;
}

bool VehicleSoftSync_IsVehicleInSpaceFlightForTest(const BYTE* w, const BYTE* v)
{
    return IsVehicleInSpaceFlight(w, v);
}

static unsigned HashResourceName(const char* s)
{
    uintptr_t addr = (uintptr_t)s;
    if (addr < 0x10000ull || addr >= 0x800000000000ull) return 0;
    unsigned h = 2166136261u;
    for (int i = 0; i < 64 && s[i]; i++) {
        h ^= (unsigned char)s[i];
        h *= 16777619u;
    }
    return h ? h : 1u;
}

static void InsertResHashCache(unsigned h, const char* ptr, uint32_t stamp)
{
    if (!h || !ptr) return;
    size_t idx = ((size_t)h * 2654435761u) & (kResHashCacheSize - 1u);
    for (size_t step = 0; step < kResHashCacheSize; ++step) {
        ResHashCacheSlot& slot = g_resHashCache[(idx + step) & (kResHashCacheSize - 1u)];
        if (slot.stamp != stamp) {
            slot.hash = h;
            slot.ptr = ptr;
            slot.stamp = stamp;
            return;
        }
        if (slot.hash == h) return;
    }
}

static void RebuildResHashCache(const BYTE* w, const BYTE* resBegin, const BYTE* resEnd,
                                const char* const* wBeg, const char* const* wEnd)
{
    ++g_resHashCacheStamp;
    if (g_resHashCacheStamp == 0) {
        memset(g_resHashCache, 0, sizeof(g_resHashCache));
        g_resHashCacheStamp = 1u;
    }
    const uint32_t stamp = g_resHashCacheStamp;
    g_resCacheBegin = resBegin;
    g_resCacheEnd = resEnd;
    g_resCacheWasteBegin = wBeg;
    g_resCacheWasteEnd = wEnd;

    if (resBegin && resEnd > resBegin) {
        size_t count = (size_t)((resEnd - resBegin) / WORLD_RESOURCE_STRIDE);
        if (count > 512) count = 512;
        for (size_t i = 0; i < count; i++) {
            const char* candidate = (const char*)(resBegin + i * WORLD_RESOURCE_STRIDE);
            InsertResHashCache(HashResourceName(candidate), candidate, stamp);
        }
    }
    for (unsigned off = WORLD_RES_PTR_SLOTS_BEGIN_OFF; off < WORLD_RES_PTR_SLOTS_END_OFF; off += 8) {
        const char* candidate = *(const char* const*)(w + off);
        if (candidate) InsertResHashCache(HashResourceName(candidate), candidate, stamp);
    }
    if (wBeg && wEnd > wBeg) {
        size_t wCount = (size_t)(wEnd - wBeg);
        if (wCount > 32) wCount = 32;
        for (size_t i = 0; i < wCount; i++) {
            const char* candidate = wBeg[i];
            if (candidate) InsertResHashCache(HashResourceName(candidate), candidate, stamp);
        }
    }
}

static const char* FindResourceByHash(const BYTE* w, unsigned resHash)
{
    if (!w || !resHash) return nullptr;
    const BYTE* resBegin = *(const BYTE* const*)(w + WORLD_RESOURCES_OFFSET);
    const BYTE* resEnd = *(const BYTE* const*)(w + WORLD_RESOURCES_OFFSET + 8);
    const char* const* wBeg = *(const char* const* const*)(w + WORLD_WASTE_RESOURCES_OFFSET);
    const char* const* wEnd = *(const char* const* const*)(w + WORLD_WASTE_RESOURCES_OFFSET + 8);
    if (g_resHashCacheStamp == 0 ||
        g_resCacheBegin != resBegin || g_resCacheEnd != resEnd ||
        g_resCacheWasteBegin != wBeg || g_resCacheWasteEnd != wEnd) {
        RebuildResHashCache(w, resBegin, resEnd, wBeg, wEnd);
    }
    bool rebuilt = false;
    for (int attempt = 0; attempt < 2; ++attempt) {
        const uint32_t stamp = g_resHashCacheStamp;
        const size_t idx = ((size_t)resHash * 2654435761u) & (kResHashCacheSize - 1u);
        for (size_t step = 0; step < kResHashCacheSize; ++step) {
            const ResHashCacheSlot& slot = g_resHashCache[(idx + step) & (kResHashCacheSize - 1u)];
            if (slot.stamp != stamp) break;
            if (slot.hash == resHash) {
                if (HashResourceName(slot.ptr) == resHash) return slot.ptr;
                // Table entry changed in place; rebuild once and retry lookup.
                if (!rebuilt) {
                    RebuildResHashCache(w, resBegin, resEnd, wBeg, wEnd);
                    rebuilt = true;
                    break;
                }
            }
        }
        if (!rebuilt) break;
    }
    // Check dynamic pointer slots in case a slot was populated after initial epoch scan.
    for (unsigned off = WORLD_RES_PTR_SLOTS_BEGIN_OFF; off < WORLD_RES_PTR_SLOTS_END_OFF; off += 8) {
        const char* candidate = *(const char* const*)(w + off);
        if (candidate && HashResourceName(candidate) == resHash) {
            InsertResHashCache(resHash, candidate, g_resHashCacheStamp);
            return candidate;
        }
    }
    return nullptr;
}

static void TranslateNode(BYTE* node, float dx, float dy, float dz)
{
    float* m = (float*)node;
    float* minv = (float*)(node + 0x40);
    float* pos = (float*)(node + 0x80);
    if (!isfinite(pos[0]) || !isfinite(pos[1]) || !isfinite(pos[2])) return;
    pos[0] += dx;
    pos[1] += dy;
    pos[2] += dz;
    m[12] += dx;
    m[13] += dy;
    m[14] += dz;
    minv[12] -= dx * minv[0] + dy * minv[4] + dz * minv[8];
    minv[13] -= dx * minv[1] + dy * minv[5] + dz * minv[9];
    minv[14] -= dx * minv[2] + dy * minv[6] + dz * minv[10];
}

static void TranslateVehicleNodes(BYTE* v, float dx, float dy, float dz)
{
    int nNodes = (*(const int32_t*)(v + VEH_SIXTH_NODE_ACTIVE_OFFSET) >= 0) ? 6 : 5;
    for (int k = 0; k < nNodes; k++) {
        TranslateNode(v + kVehicleNodeOffsets[k], dx, dy, dz);
    }
    for (int i = 0; i < VEH_TRAIL_ENTRY_COUNT; ++i) {
        float* entry = (float*)(v + VEH_TRAIL_BUFFER_OFFSET + (size_t)i * VEH_TRAIL_ENTRY_STRIDE);
        if (entry[0] != 0.0f || entry[1] != 0.0f || entry[2] != 0.0f || entry[3] != 0.0f) {
            entry[0] += dx;
            entry[1] += dy;
            entry[2] += dz;
        }
    }
    float* frontAxle = (float*)(v + VEH_AXLE_FRONT_POS_OFFSET);
    if (frontAxle[0] != 0.0f || frontAxle[1] != 0.0f || frontAxle[2] != 0.0f) {
        frontAxle[0] += dx;
        frontAxle[1] += dy;
        frontAxle[2] += dz;
    }
    float* rearAxle = (float*)(v + VEH_AXLE_REAR_POS_OFFSET);
    if (rearAxle[0] != 0.0f || rearAxle[1] != 0.0f || rearAxle[2] != 0.0f) {
        rearAxle[0] += dx;
        rearAxle[1] += dy;
        rearAxle[2] += dz;
    }
}

static void ReadVehiclePassengers(const BYTE* v, float& passengers, float& workers, float& students, float& tourists)
{
    passengers = 0.0f;
    workers = 0.0f;
    students = 0.0f;
    tourists = 0.0f;
    const BYTE* cBeg = *(const BYTE**)(v + 0x458);
    const BYTE* cEnd = *(const BYTE**)(v + 0x460);
    if (!cBeg || cEnd < cBeg || (cEnd - cBeg) % 16 != 0) return;
    for (const BYTE* p = cBeg; p + 16 <= cEnd; p += 16) {
        const char* name = *(const char**)p;
        if (!name) continue;
        float amt = *(const float*)(p + 8);
        if (!isfinite(amt) || amt < 0.0f) amt = 0.0f;
        if (strcmp(name, "passengers") == 0) passengers = amt;
        else if (strcmp(name, "workers") == 0) workers = amt;
        else if (strcmp(name, "students") == 0) students = amt;
        else if (strcmp(name, "tourists") == 0) tourists = amt;
    }
}

static bool WriteVehiclePassengers(BYTE* v, float passengers, float workers, float students, float tourists)
{
    BYTE* cBeg = *(BYTE**)(v + 0x458);
    BYTE* cEnd = *(BYTE**)(v + 0x460);
    if (!cBeg || cEnd < cBeg || (cEnd - cBeg) % 16 != 0) return false;
    bool changed = false;
    for (BYTE* p = cBeg; p + 16 <= cEnd; p += 16) {
        const char* name = *(const char**)p;
        if (!name) continue;
        float* pAmt = (float*)(p + 8);
        float target = -1.0f;
        if (strcmp(name, "passengers") == 0) target = passengers;
        else if (strcmp(name, "workers") == 0) target = workers;
        else if (strcmp(name, "students") == 0) target = students;
        else if (strcmp(name, "tourists") == 0) target = tourists;
        if (target >= 0.0f && isfinite(target)) {
            if (!isfinite(*pAmt) || fabsf(*pAmt - target) > 1e-4f) changed = true;
            *pAmt = target;
        }
    }
    return changed;
}

static bool IsDemolishingOrCollapsingBldRaw(const BYTE* b)
{
    return *(const uint8_t*)(b + BLD_IS_DEMOLITION_SITE_OFFSET) != 0 ||
           *(const uint8_t*)(b + BLD_COLLAPSE_ACTIVE_OFFSET) != 0;
}

static bool TryReadParkedBuildingPosRaw(const BYTE* b, float& outX, float& outZ)
{
    outX = 0.0f;
    outZ = 0.0f;
    if (!b || !IsPointerLikeX64((uint64_t)(uintptr_t)b)) return false;
    if (IsDemolishingOrCollapsingBldRaw(b)) return false;
    if (!Ref_SafeReadEffectiveStructureWorldPos(b, &outX, nullptr, &outZ)) return false;
    return true;
}

static bool TryReadValidSoftSyncBuildingIdentity(const BYTE* b,
                                                 float& outX, float& outY, float& outZ,
                                                 int16_t& outCat)
{
    outX = 0.0f;
    outY = 0.0f;
    outZ = 0.0f;
    outCat = -2;
    if (!b || !IsPointerLikeX64((uint64_t)(uintptr_t)b)) return false;
    if (IsDemolishingOrCollapsingBldRaw(b)) return false;
    const BYTE* typePtr = *(const BYTE* const*)(b + BLD_TYPE_OFFSET);
    if (typePtr == nullptr) {
        outCat = -1;
    } else {
        if (!IsPointerLikeX64((uint64_t)(uintptr_t)typePtr)) return false;
        const int32_t cat = *(const int32_t*)(typePtr + BLD_TYPE_CAT_OFF);
        if (cat < 0 || cat > 32767) return false;
        outCat = static_cast<int16_t>(cat);
    }
    return Ref_SafeReadEffectiveStructureWorldPos(b, &outX, &outY, &outZ);
}

static int ReadValidatedVehicleStops(const BYTE* v, BYTE* const** outStopBlds = nullptr,
                                     int* outStopBldCount = nullptr);
static bool TryReadVehTypeCategoryLeafSeh(const BYTE* vehType, int32_t* outCat);
static bool IsReadableBayBuildingPtr(const void* ptr);
static bool IsVehicleActivelyBayDockedRaw(const BYTE* v, bool stoppedAtBld);

static bool FillEntrySafe(BYTE* v, int place, bool exactCargo, VehicleSoftSyncEntry& out)
{
    bool ok = false;
    __try {
        memset(&out, 0, sizeof(out));
        out.place = place;
        out.vehicleId = *(unsigned*)(v + VEH_ID_OFFSET);
        BYTE* effBld = VehicleSoftSync_ResolveEffectiveBld(v);
        float bldPosX = 0.0f;
        float bldPosZ = 0.0f;
        if (TryReadParkedBuildingPosRaw(effBld, bldPosX, bldPosZ)) {
            const int rawBldId = *(const int*)effBld;
            out.currentBldId = (rawBldId >= 0) ? rawBldId : 0;
            out.currentBldPosX = bldPosX;
            out.currentBldPosZ = bldPosZ;
        } else {
            out.currentBldId = -1;
            out.currentBldPosX = 0.0f;
            out.currentBldPosZ = 0.0f;
        }
        out.scheduleIdx = *(int*)(v + VEH_SCHED_IDX_OFFSET);
        out.fuel = *(float*)(v + VEH_FUEL_OFFSET);
        out.speed = *(float*)(v + VEH_SPEED_OFFSET);
        out.wear[0] = *(float*)(v + VEH_WEAR0_OFFSET);
        out.wear[1] = *(float*)(v + VEH_WEAR1_OFFSET);
        out.wear[2] = *(float*)(v + VEH_WEAR2_OFFSET);
        memcpy(out.pos, v + VEH_POS_OFFSET, 12);
        ReadVehiclePassengers(v, out.passengers, out.workers, out.students, out.tourists);
        if (exactCargo) out.flags |= VSS_ENTRY_FLAG_EXACT_CARGO;
        out.flags |= VSS_ENTRY_FLAG_HAS_STOP_COUNT;
        if (ReadValidatedVehicleStops(v) == 0) {
            out.flags |= VSS_ENTRY_FLAG_EMPTY_STOPS;
        }

        BYTE* cBegin = *(BYTE**)(v + VEH_CARGO_OFFSET);
        BYTE* cEnd = *(BYTE**)(v + VEH_CARGO_OFFSET + 8);
        if (cBegin && cEnd >= cBegin && (cEnd - cBegin) % CARGO_ENTRY_SIZE == 0) {
            size_t cn = (size_t)((cEnd - cBegin) / CARGO_ENTRY_SIZE);
            if (cn <= SOFT_SYNC_VEH_CARGO_MAX) {
                out.cargoCount = (unsigned short)cn;
                for (size_t k = 0; k < cn; k++) {
                    BYTE* entry = cBegin + k * CARGO_ENTRY_SIZE;
                    const char* resName = *(const char**)entry;
                    out.cargoResHash[k] = HashResourceName(resName);
                    out.cargoAmount[k] = *(float*)(entry + CARGO_AMOUNT_OFFSET);
                }
            } else if (cn <= kMaxLocalCargoEntries) {
                size_t nonZero = 0;
                for (size_t k = 0; k < cn; k++) {
                    BYTE* entry = cBegin + k * CARGO_ENTRY_SIZE;
                    float amt = *(const float*)(entry + CARGO_AMOUNT_OFFSET);
                    if (!isfinite(amt) || amt <= 1e-4f) continue;
                    if (nonZero < SOFT_SYNC_VEH_CARGO_MAX) {
                        out.cargoResHash[nonZero] = HashResourceName(*(const char**)entry);
                        out.cargoAmount[nonZero] = amt;
                    }
                    ++nonZero;
                }
                out.cargoCount = (unsigned short)nonZero;
            }
        }
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    return ok;
}

static bool TryReadFarmFieldRolloverLeafSeh(const BYTE* b,
                                            VehicleSoftSyncBldRolloverEntry* outRoll)
{
    if (!IsCanonicalAlignedPtrX64(b) || !outRoll) return false;
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        outRoll->utilRatio = *reinterpret_cast<const float*>(b + FIELD_CROP_GROWTH_OFFSET);
        outRoll->prodTimer = *reinterpret_cast<const float*>(b + FIELD_YIELDED_ROT_OFFSET);
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
        outRoll->utilRatio = 0.0f;
        outRoll->prodTimer = 0.0f;
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static bool FillBldEntrySafe(BYTE* b, int place, unsigned char list, VehicleSoftSyncBldEntry& out,
                             VehicleSoftSyncBldRolloverEntry* outRoll = nullptr, bool skipEmpty = true)
{
    bool ok = false;
    __try {
        float posX = 0.0f;
        float posY = 0.0f;
        float posZ = 0.0f;
        int16_t category = -2;
        if (!TryReadValidSoftSyncBuildingIdentity(b, posX, posY, posZ, category)) return false;

        const bool isFarmField = (category == kBldCatFarmField);
        BYTE* sBeg = *(BYTE**)(b + BLD_STORAGE_OFFSET);
        BYTE* sEnd = *(BYTE**)(b + BLD_STORAGE_OFFSET + 8);
        float produced = isFarmField ? 0.0f : *(float*)(b + BLD_PRODUCED_OFFSET);
        float progress = *(float*)(b + BLD_PROGRESS_OFFSET);
        size_t ns = 0;
        if (sBeg && sEnd >= sBeg && (sEnd - sBeg) % BLD_STORAGE_SLOT_SIZE == 0) {
            ns = (size_t)((sEnd - sBeg) / BLD_STORAGE_SLOT_SIZE);
        }
        if (skipEmpty && !isFarmField && ns == 0 && produced == 0.0f && progress >= 1.0f) return false;
        if (ns > SOFT_SYNC_BLD_SLOTS_MAX) ns = SOFT_SYNC_BLD_SLOTS_MAX;

        memset(&out, 0, sizeof(out));
        out.place = place;
        out.bldId = *(int*)b;
        out.progress = progress;
        out.produced = produced;
        out.slotCount = (unsigned char)ns;
        out.reserved = list;
        out.posX = posX;
        out.posY = posY;
        out.posZ = posZ;
        out.category = category;
        if (outRoll) {
            if (isFarmField) {
                (void)TryReadFarmFieldRolloverLeafSeh(b, outRoll);
            } else {
                outRoll->utilRatio = *(const float*)(b + BLD_UTILIZATION_RATIO_OFFSET);
                outRoll->prodTimer = *(const float*)(b + BLD_PRODUCED_TIMER_OFFSET);
            }
        }
        for (size_t s = 0; s < ns; s++) {
            BYTE* slot = sBeg + s * BLD_STORAGE_SLOT_SIZE;
            BYTE* eBeg = *(BYTE**)slot;
            BYTE* eEnd = *(BYTE**)(slot + 8);
            if (!eBeg || eEnd < eBeg || (eEnd - eBeg) % CARGO_ENTRY_SIZE != 0) continue;
            const size_t rawEn = (size_t)((eEnd - eBeg) / CARGO_ENTRY_SIZE);
            if (rawEn <= SOFT_SYNC_BLD_SLOT_ENTRIES_MAX) {
                out.slotEntryCount[s] = (unsigned char)rawEn;
                for (size_t k = 0; k < rawEn; k++) {
                    BYTE* entry = eBeg + k * CARGO_ENTRY_SIZE;
                    out.resHash[s][k] = HashResourceName(*(const char**)entry);
                    out.amount[s][k] = *(float*)(entry + CARGO_AMOUNT_OFFSET);
                }
            } else {
                const size_t scanLimit = (rawEn <= kMaxLocalCargoEntries) ? rawEn : kMaxLocalCargoEntries;
                size_t packed = 0;
                for (size_t k = 0; k < scanLimit && packed < SOFT_SYNC_BLD_SLOT_ENTRIES_MAX; k++) {
                    BYTE* entry = eBeg + k * CARGO_ENTRY_SIZE;
                    float amt = *(const float*)(entry + CARGO_AMOUNT_OFFSET);
                    if (!isfinite(amt) || fabsf(amt) <= 1e-4f) continue;
                    out.resHash[s][packed] = HashResourceName(*(const char**)entry);
                    out.amount[s][packed] = amt;
                    ++packed;
                }
                out.slotEntryCount[s] = (unsigned char)packed;
            }
        }
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    return ok;
}

// Caller MUST invoke inside an active __try block.
static bool IsActivelyOperatingBuildingRaw(const BYTE* b)
{
    if (!b) return false;
    const float progress = *(const float*)(b + BLD_PROGRESS_OFFSET);
    if (isfinite(progress) && progress < 1.0f) return true;
    const BYTE* typePtr = *(const BYTE* const*)(b + BLD_TYPE_OFFSET);
    const bool isFarmField = IsCanonicalAlignedPtrX64(typePtr) &&
                             *(const int32_t*)(typePtr + BLD_TYPE_CAT_OFF) == (int32_t)kBldCatFarmField;
    if (!isFarmField) {
        const float produced = *(const float*)(b + BLD_PRODUCED_OFFSET);
        if (isfinite(produced) && produced > 0.0f) return true;
        const float utilRatio = *(const float*)(b + BLD_UTILIZATION_RATIO_OFFSET);
        if (isfinite(utilRatio) && utilRatio > 0.0f) return true;
        const float prodTimer = *(const float*)(b + BLD_PRODUCED_TIMER_OFFSET);
        if (isfinite(prodTimer) && prodTimer > 0.0f) return true;
    }
    const BYTE* wBeg = *(const BYTE* const*)(b + BLD_WORKERS_OFFSET);
    const BYTE* wEnd = *(const BYTE* const*)(b + BLD_WORKERS_OFFSET + 8);
    return wBeg && wEnd > wBeg && (((uintptr_t)(wEnd - wBeg)) & 7u) == 0u;
}

static bool TryLocateBuildingInWorldListRaw(BYTE* const* listBegin, size_t listTotal,
                                            const BYTE* targetBld, int* outPlace)
{
    if (!listBegin || listTotal == 0 || !targetBld || !outPlace) return false;
    int hint = -1;
    if (SafeReadPod(reinterpret_cast<const int*>(targetBld), &hint) &&
        hint >= 0 && static_cast<size_t>(hint) < listTotal && listBegin[hint] == targetBld) {
        *outPlace = hint;
        return true;
    }
    for (size_t i = 0; i < listTotal; ++i) {
        if (listBegin[i] == targetBld) {
            *outPlace = static_cast<int>(i);
            return true;
        }
    }
    return false;
}

static bool IsFarmFieldListedInBuildingsRaw(const BYTE* b, BYTE* const* beginBld, size_t totalBld)
{
    if (!b || !beginBld || totalBld == 0u) return false;
    float posX = 0.0f, posY = 0.0f, posZ = 0.0f;
    int16_t category = -2;
    if (!TryReadValidSoftSyncBuildingIdentity(b, posX, posY, posZ, category) ||
        category != kBldCatFarmField) {
        return false;
    }
    int bldPlace = -1;
    return TryLocateBuildingInWorldListRaw(beginBld, totalBld, b, &bldPlace);
}

static bool BatchContainsBuilding(const VehicleSoftSyncBldBatch& bldBatch,
                                  unsigned char listKind, int place, const BYTE* b = nullptr)
{
    for (unsigned i = 0; i < bldBatch.count; ++i) {
        if (bldBatch.entries[i].reserved == listKind && bldBatch.entries[i].place == place) {
            return true;
        }
    }
    if (!b) return false;
    float posX = 0.0f, posY = 0.0f, posZ = 0.0f;
    int16_t category = -2;
    if (!TryReadValidSoftSyncBuildingIdentity(b, posX, posY, posZ, category) ||
        category != kBldCatFarmField) {
        return false;
    }
    const int bldId = *reinterpret_cast<const int*>(b);
    for (unsigned i = 0; i < bldBatch.count; ++i) {
        const VehicleSoftSyncBldEntry& existing = bldBatch.entries[i];
        if (existing.category == kBldCatFarmField &&
            existing.bldId == bldId &&
            fabsf(existing.posX - posX) <= 0.5f &&
            fabsf(existing.posZ - posZ) <= 0.5f) {
            return true;
        }
    }
    return false;
}

static size_t ScanSoftSyncBuildingList(BYTE* const* begin, BYTE* const* end, unsigned char listKind,
                                       size_t& cursor, VehicleSoftSyncBldBatch& bldBatch,
                                       VehicleSoftSyncBldRolloverBatch* rollBatch,
                                       unsigned maxTotal, size_t maxScanLimit,
                                       bool requireActivelyOperating = false,
                                       BYTE* const* beginBld = nullptr, size_t totalBld = 0u)
{
    if (!begin || end <= begin || bldBatch.count >= maxTotal) return 0;
    size_t total = (size_t)(end - begin);
    if (total == 0 || total > MAX_BUILDINGS_SCAN) return 0;
    if (cursor >= total) cursor = 0;
    size_t startCursor = cursor;
    size_t scanned = 0;
    size_t limit = total < maxScanLimit ? total : maxScanLimit;
    while (scanned < limit && bldBatch.count < maxTotal) {
        size_t idx = (startCursor + scanned) % total;
        scanned++;
        cursor = (idx + 1) % total;
        BYTE* b = begin[idx];
        if (!b) continue;
        if (listKind == 1u && totalBld > 0u && IsFarmFieldListedInBuildingsRaw(b, beginBld, totalBld)) {
            continue;
        }
        if (BatchContainsBuilding(bldBatch, listKind, (int)idx, b)) continue;
        if (requireActivelyOperating && !IsActivelyOperatingBuildingRaw(b)) continue;
        VehicleSoftSyncBldRolloverEntry* rollPtr = rollBatch ? &rollBatch->entries[bldBatch.count] : nullptr;
        if (FillBldEntrySafe(b, (int)idx, listKind, bldBatch.entries[bldBatch.count], rollPtr, true)) {
            bldBatch.count++;
        }
    }
    return scanned;
}

static unsigned ComputeImmediateConCap(size_t totalCon)
{
    if (totalCon == 0u) return 0u;
    if (totalCon <= 40u) return totalCon < 2u ? (unsigned)totalCon : 2u;
    unsigned scaled = (unsigned)((totalCon + 39u) / 40u);
    if (scaled < 2u) scaled = 2u;
    if (scaled > 6u) scaled = 6u;
    return scaled;
}

static unsigned ComputeEffectiveConCap(size_t totalCon, bool immediate, bool urgentSweep)
{
    if (totalCon == 0u) return 0u;
    if (immediate) {
        unsigned cap = ComputeImmediateConCap(totalCon);
        if (urgentSweep && totalCon > 160u && cap < 8u) cap = 8u;
        return cap;
    }
    if (totalCon <= 32u) return 1u;
    const unsigned scaled = static_cast<unsigned>((totalCon + 31u) / 32u);
    return (scaled > 4u) ? 4u : scaled;
}

static void CaptureSoftSyncBuildings(const BYTE* w, VehicleSoftSyncBldBatch& bldBatch,
                                     VehicleSoftSyncBldRolloverBatch* rollBatch, bool immediate)
{
    if (!w) return;

    BYTE* const* beginCon = *(BYTE* const* const*)(w + WORLD_CONSTRUCTIONS_OFFSET);
    BYTE* const* endCon = *(BYTE* const* const*)(w + WORLD_CONSTRUCTIONS_OFFSET + 8);
    size_t totalCon = (beginCon && endCon > beginCon) ? (size_t)(endCon - beginCon) : 0;
    if (totalCon > MAX_BUILDINGS_SCAN) totalCon = 0;

    BYTE* const* beginBld = *(BYTE* const* const*)(w + WORLD_BUILDINGS_OFFSET);
    BYTE* const* endBld = *(BYTE* const* const*)(w + WORLD_BUILDINGS_OFFSET + 8);
    size_t totalBld = (beginBld && endBld > beginBld) ? (size_t)(endBld - beginBld) : 0;
    if (totalBld > MAX_BUILDINGS_SCAN) totalBld = 0;

    const unsigned maxTotal = immediate ? SOFT_SYNC_BLD_BATCH_MAX : SOFT_SYNC_BLD_NORMAL_MAX;
    const unsigned baseCount = (bldBatch.count < maxTotal) ? bldBatch.count : maxTotal;
    const bool boundedSweep = immediate && g_hostSweep.active;
    const unsigned rawConCap = ComputeEffectiveConCap(totalCon, immediate, boundedSweep && g_hostSweep.urgent);
    const unsigned conCap = (rawConCap == 0u)
        ? 0u
        : ((baseCount + rawConCap < maxTotal) ? (baseCount + rawConCap) : maxTotal);
    size_t conLimit = boundedSweep ? (g_hostSweep.conRemaining < totalCon ? g_hostSweep.conRemaining : totalCon) : MAX_BUILDINGS_SCAN;
    size_t bldLimit = boundedSweep ? (g_hostSweep.bldRemaining < totalBld ? g_hostSweep.bldRemaining : totalBld) : MAX_BUILDINGS_SCAN;

    size_t conScanned = (conCap > baseCount && conLimit > 0u)
        ? ScanSoftSyncBuildingList(beginCon, endCon, 1, g_conRollingCursor,
                                   bldBatch, rollBatch, conCap, conLimit,
                                   false, beginBld, totalBld)
        : 0;
    if (boundedSweep) {
        g_hostSweep.conRemaining = (conLimit > conScanned) ? (conLimit - conScanned) : 0u;
    }

    // On large maps (>16 buildings) during periodic sweeps, reserve up to SOFT_SYNC_BLD_ACTIVE_PRIO_MAX
    // slots for staffed/producing/operating buildings so water/worker storage drifts heal proactively.
    if (!immediate && totalBld > SOFT_SYNC_BLD_BATCH_MAX && bldLimit > 0u) {
        const unsigned prioAdd = (SOFT_SYNC_BLD_ACTIVE_PRIO_MAX > baseCount)
            ? (SOFT_SYNC_BLD_ACTIVE_PRIO_MAX - baseCount)
            : 0u;
        const unsigned prioCap = (bldBatch.count + prioAdd < maxTotal)
            ? (bldBatch.count + prioAdd)
            : maxTotal;
        const size_t activeScanBudget = totalBld < 512u ? totalBld : 512u;
        (void)ScanSoftSyncBuildingList(beginBld, endBld, 0, g_activeBldRollingCursor,
                                       bldBatch, rollBatch, prioCap, activeScanBudget, true);
    }

    size_t bldScanned = (bldLimit > 0u)
        ? ScanSoftSyncBuildingList(beginBld, endBld, 0, g_bldRollingCursor,
                                   bldBatch, rollBatch, maxTotal, bldLimit)
        : 0u;
    if (boundedSweep) {
        g_hostSweep.bldRemaining = (bldLimit > bldScanned) ? (bldLimit - bldScanned) : 0u;
    }

    size_t conExtraLimit = boundedSweep ? g_hostSweep.conRemaining : (totalCon > conScanned ? totalCon - conScanned : 0u);
    if (bldBatch.count < maxTotal && conExtraLimit > 0u) {
        size_t conScanned2 = ScanSoftSyncBuildingList(beginCon, endCon, 1, g_conRollingCursor,
                                                      bldBatch, rollBatch, maxTotal, conExtraLimit,
                                                      false, beginBld, totalBld);
        if (boundedSweep) {
            g_hostSweep.conRemaining = (g_hostSweep.conRemaining > conScanned2) ? (g_hostSweep.conRemaining - conScanned2) : 0u;
        }
    }
    if (bldBatch.count > 0) {
        bldBatch.magic = VSS_BLD_STORAGE_MAGIC;
        if (rollBatch) {
            rollBatch->magic = VSS_BLD_ROLLOVER_MAGIC;
            rollBatch->count = bldBatch.count;
        }
    }
}

static void CaptureSoftSyncTreasury(const BYTE* w, VehicleSoftSyncTreasury& tr)
{
    memset(&tr, 0, sizeof(tr));
    if (!w || *(const int*)(w + WORLD_UNLIMITED_MONEY_OFFSET) != 0) return;
    tr.magic = VSS_TREASURY_MAGIC;
    tr.flags = 1u;
    tr.worldRub = *(const double*)(w + WORLD_RUB_OFFSET);
    tr.worldUsd = *(const double*)(w + WORLD_USD_OFFSET);
    if (TwoStates_IsActive()) {
        tr.flags |= 2u;
        tr.stateRub[0] = TwoStates_GetRubles(1);
        tr.stateRub[1] = TwoStates_GetRubles(2);
        tr.stateUsd[0] = TwoStates_GetDollars(1);
        tr.stateUsd[1] = TwoStates_GetDollars(2);
    }
}

static bool IsActiveConstructionOrWorkerVehicle(const BYTE* v, const BYTE* effBld)
{
    if (!effBld) return true;
    float bldProg = *(const float*)(effBld + BLD_PROGRESS_OFFSET);
    unsigned char workerSim = *(const unsigned char*)(v + VEH_WORKER_SIM_FLAG_OFFSET);
    return bldProg < 1.0f || workerSim != 0;
}

static bool IsVehicleCategoryRaw(const BYTE* v, int32_t targetCat)
{
    if (!v) return false;
    const BYTE* vehType = *reinterpret_cast<const BYTE* const*>(v + VEH_TYPE_PTR_OFFSET);
    int32_t cat = -1;
    return TryReadVehTypeCategoryLeafSeh(vehType, &cat) && cat == targetCat;
}

static bool IsStationaryWorldContainerRaw(const BYTE* v, const BYTE* effBld, float speed)
{
    return effBld == nullptr && fabsf(speed) <= 1e-4f && IsVehicleCategoryRaw(v, 9);
}

static bool IsParkedOrStationaryContainerRaw(const BYTE* v, const BYTE* effBld, float speed)
{
    if (fabsf(speed) > 1e-4f) return false;
    if (IsVehicleCategoryRaw(v, 9)) return true; // stationary VEHICLETYPE_CONTAINER
    return effBld != nullptr && !IsActiveConstructionOrWorkerVehicle(v, effBld);
}

static bool ShouldIncludeInPass2BatchRaw(const BYTE* v, const BYTE* effBld, float speed, bool immediate)
{
    return immediate
        ? IsParkedOrStationaryContainerRaw(v, effBld, speed)
        : IsStationaryWorldContainerRaw(v, effBld, speed);
}

static void CoPackParkedVehicleBuildingsRaw(const BYTE* w, BYTE* const* beginVeh, size_t totalVeh,
                                            const VehicleSoftSyncMsg& msg,
                                            VehicleSoftSyncBldBatch& bldBatch,
                                            VehicleSoftSyncBldRolloverBatch* rollBatch,
                                            unsigned maxCoPacked)
{
    if (!w || !beginVeh || msg.count == 0 ||
        bldBatch.count >= maxCoPacked || bldBatch.count >= SOFT_SYNC_BLD_BATCH_MAX) {
        return;
    }
    BYTE* const* beginBld = *reinterpret_cast<BYTE* const* const*>(w + WORLD_BUILDINGS_OFFSET);
    BYTE* const* endBld = *reinterpret_cast<BYTE* const* const*>(w + WORLD_BUILDINGS_OFFSET + 8);
    size_t totalBld = (beginBld && endBld > beginBld) ? static_cast<size_t>(endBld - beginBld) : 0u;
    if (totalBld > MAX_BUILDINGS_SCAN) totalBld = 0u;

    BYTE* const* beginCon = *reinterpret_cast<BYTE* const* const*>(w + WORLD_CONSTRUCTIONS_OFFSET);
    BYTE* const* endCon = *reinterpret_cast<BYTE* const* const*>(w + WORLD_CONSTRUCTIONS_OFFSET + 8);
    size_t totalCon = (beginCon && endCon > beginCon) ? static_cast<size_t>(endCon - beginCon) : 0u;
    if (totalCon > MAX_BUILDINGS_SCAN) totalCon = 0u;
    if (totalBld == 0u && totalCon == 0u) return;

    for (unsigned i = 0;
         i < msg.count && bldBatch.count < maxCoPacked && bldBatch.count < SOFT_SYNC_BLD_BATCH_MAX;
         ++i) {
        const int vPlace = msg.entries[i].place;
        if (vPlace < 0 || static_cast<size_t>(vPlace) >= totalVeh) continue;
        const BYTE* v = beginVeh[vPlace];
        if (!v) continue;
        BYTE* b = VehicleSoftSync_ResolveEffectiveBld(v);
        if (!b && IsVehicleActivelyBayDockedRaw(v, false)) {
            b = *reinterpret_cast<BYTE* const*>(v + VEH_BAY_TARGET_BLD_OFFSET);
        }
        if (!b || !IsReadableBayBuildingPtr(b)) continue;

        int bPlace = -1;
        unsigned char listKind = 0u;
        if (!TryLocateBuildingInWorldListRaw(beginBld, totalBld, b, &bPlace)) {
            listKind = 1u;
            if (!TryLocateBuildingInWorldListRaw(beginCon, totalCon, b, &bPlace)) continue;
        }
        if (BatchContainsBuilding(bldBatch, listKind, bPlace, b)) continue;
        VehicleSoftSyncBldRolloverEntry* rollPtr = rollBatch ? &rollBatch->entries[bldBatch.count] : nullptr;
        if (FillBldEntrySafe(b, bPlace, listKind, bldBatch.entries[bldBatch.count], rollPtr, false)) {
            bldBatch.count++;
        }
    }
    if (bldBatch.count > 0) {
        bldBatch.magic = VSS_BLD_STORAGE_MAGIC;
        if (rollBatch) {
            rollBatch->magic = VSS_BLD_ROLLOVER_MAGIC;
            rollBatch->count = bldBatch.count;
        }
    }
}

static void PackPass1VehiclesRangeRaw(const BYTE* w, BYTE* const* begin, size_t total,
                                      size_t startCursor, size_t& ioScanned, size_t p1Limit,
                                      unsigned maxBatchCount, bool exactCargo,
                                      VehicleSoftSyncMsg& msg, size_t& ioPacked)
{
    while (ioScanned < p1Limit && msg.count < maxBatchCount) {
        const size_t idx = (startCursor + ioScanned) % total;
        ioScanned++;
        g_rollingCursor = (idx + 1) % total;
        BYTE* v = begin[idx];
        if (!v || IsVehicleInSpaceFlightRaw(w, v)) continue;
        const float speed = *(const float*)(v + VEH_SPEED_OFFSET);
        BYTE* effBld = VehicleSoftSync_ResolveEffectiveBld(v);
        if (IsParkedOrStationaryContainerRaw(v, effBld, speed)) continue;
        if (FillEntrySafe(v, (int)idx, exactCargo, msg.entries[msg.count])) {
            msg.count++;
            ioPacked++;
        }
    }
}

static void ScanSoftSyncVehiclesForBatchRaw(const BYTE* w, BYTE* const* begin, size_t total,
                                            bool immediate, bool exactCargo,
                                            VehicleSoftSyncMsg& msg)
{
    const bool boundedSweep = immediate && g_hostSweep.active;
    if (g_rollingCursor >= total) g_rollingCursor = 0;
    if (g_parkedRollingCursor >= total) g_parkedRollingCursor = 0;
    const size_t startCursor = g_rollingCursor;
    const size_t p1Limit = boundedSweep
        ? (g_hostSweep.vehPass1Remaining < total ? g_hostSweep.vehPass1Remaining : total)
        : total;

    // Pass 1: reserve up to kParkedBatchReserveMax (4) slots for Pass-2 parked/container vehicles.
    const unsigned p1InitialCap = SOFT_SYNC_BATCH_MAX - kParkedBatchReserveMax;
    size_t scanned = 0;
    size_t p1Packed = 0;
    PackPass1VehiclesRangeRaw(w, begin, total, startCursor, scanned, p1Limit,
                              p1InitialCap, exactCargo, msg, p1Packed);

    // Pass 2: advance g_parkedRollingCursor across stationary parked & cat==9 container vehicles.
    if (msg.count < SOFT_SYNC_BATCH_MAX) {
        const size_t parkStart = g_parkedRollingCursor;
        const size_t p2Limit = boundedSweep
            ? (g_hostSweep.vehPass2Remaining < total ? g_hostSweep.vehPass2Remaining : total)
            : total;
        size_t p2Scanned = 0;
        size_t p2Packed = 0;
        while (p2Scanned < p2Limit && msg.count < SOFT_SYNC_BATCH_MAX) {
            const size_t idx = (parkStart + p2Scanned) % total;
            p2Scanned++;
            g_parkedRollingCursor = (idx + 1) % total;
            BYTE* v = begin[idx];
            if (!v || IsVehicleInSpaceFlightRaw(w, v)) continue;
            const float speed = *(const float*)(v + VEH_SPEED_OFFSET);
            BYTE* effBld = VehicleSoftSync_ResolveEffectiveBld(v);
            if (!ShouldIncludeInPass2BatchRaw(v, effBld, speed, immediate)) continue;
            if (FillEntrySafe(v, (int)idx, exactCargo, msg.entries[msg.count])) {
                msg.count++;
                p2Packed++;
            }
        }
        if (boundedSweep) {
            if (p2Scanned == total && p2Packed == 0u) {
                g_hostSweep.vehPass2Remaining = 0u;
            } else {
                g_hostSweep.vehPass2Remaining = (p2Limit > p2Scanned) ? (p2Limit - p2Scanned) : 0u;
            }
        }
    }

    // Reclaim any unused Pass-2 reservation slots when fewer than 4 parked/container vehicles exist.
    if (msg.count < SOFT_SYNC_BATCH_MAX && scanned < p1Limit) {
        PackPass1VehiclesRangeRaw(w, begin, total, startCursor, scanned, p1Limit,
                                  SOFT_SYNC_BATCH_MAX, exactCargo, msg, p1Packed);
    }
    if (boundedSweep) {
        if (scanned == total && p1Packed == 0u) {
            g_hostSweep.vehPass1Remaining = 0u;
        } else {
            g_hostSweep.vehPass1Remaining = (g_hostSweep.vehPass1Remaining > scanned)
                ? (g_hostSweep.vehPass1Remaining - scanned)
                : 0u;
        }
    }
}

static bool BuildBatch(VehicleSoftSyncMsg& msg, VehicleSoftSyncTreasury& tr,
                       VehicleSoftSyncBldBatch& bldBatch, VehicleSoftSyncBldRolloverBatch* rollBatch,
                       bool immediate, bool exactCargo,
                       VehicleSoftSyncResearchBatch* researchBatch = nullptr,
                       bool captureResearch = true)
{
    msg.count = 0;
    memset(&tr, 0, sizeof(tr));
    memset(&bldBatch, 0, sizeof(bldBatch));
    if (rollBatch) memset(rollBatch, 0, sizeof(*rollBatch));
    if (researchBatch) memset(researchBatch, 0, sizeof(*researchBatch));
    bool sehOk = false;
    DiagLog_BeginSafeSeh();
    __try {
        BYTE* w = g_exeBase + WORLD_RVA;
        CaptureSoftSyncTreasury(w, tr);
        BYTE** begin = *(BYTE***)(w + WORLD_VEHICLES_OFFSET);
        BYTE** end = *(BYTE***)(w + WORLD_VEHICLES_OFFSET + 8);
        if (begin && end > begin) {
            const size_t total = (size_t)(end - begin);
            if (total <= MAX_VEHICLES_SCAN) {
                ScanSoftSyncVehiclesForBatchRaw(w, begin, total, immediate, exactCargo, msg);
                if (msg.count > 0u) {
                    CoPackParkedVehicleBuildingsRaw(w, begin, total, msg, bldBatch, rollBatch,
                                                    kCoPackedParkedBldReserveMax);
                }
            }
        }
        CaptureSoftSyncBuildings(w, bldBatch, rollBatch, immediate);
        sehOk = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        msg.count = 0;
        tr.magic = 0;
        bldBatch.magic = 0;
        bldBatch.count = 0;
        if (rollBatch) {
            rollBatch->magic = 0;
            rollBatch->count = 0;
        }
        if (researchBatch) {
            researchBatch->magic = 0;
            researchBatch->count = 0;
        }
    }
    DiagLog_EndSafeSeh();
    // Capture research progress outside __try (TwoStates_CaptureSoftSyncResearch has its own
    // internal SafeReadResearchVecHeader + ReadWorldResearchRawSeh leaf-SEH guards).
    if (sehOk && researchBatch && captureResearch && g_exeBase) {
        const unsigned resCnt = TwoStates_CaptureSoftSyncResearch(
            g_exeBase + WORLD_RVA, researchBatch->entries, SOFT_SYNC_RESEARCH_ITEMS_MAX);
        if (resCnt > 0u) {
            researchBatch->magic = VSS_RESEARCH_PROGRESS_MAGIC;
            researchBatch->count = resCnt;
        }
    }
    return msg.count > 0 || tr.magic == VSS_TREASURY_MAGIC ||
           bldBatch.magic == VSS_BLD_STORAGE_MAGIC ||
           (researchBatch && researchBatch->magic == VSS_RESEARCH_PROGRESS_MAGIC);
}

static size_t PackSoftSyncWire(const VehicleSoftSyncMsg& msg, const VehicleSoftSyncTreasury& tr,
                               const VehicleSoftSyncBldBatch& bldBatch,
                               const VehicleSoftSyncBldRolloverBatch* rollBatch, BYTE* wireBuf,
                               const VehicleSoftSyncResearchBatch* researchBatch = nullptr)
{
    size_t wireBytes = sizeof(unsigned) + msg.count * sizeof(VehicleSoftSyncEntry);
    memcpy(wireBuf, &msg, wireBytes);
    if (tr.magic == VSS_TREASURY_MAGIC) {
        memcpy(wireBuf + wireBytes, &tr, sizeof(tr));
        wireBytes += sizeof(tr);
    }
    if (bldBatch.magic == VSS_BLD_STORAGE_MAGIC && bldBatch.count > 0 && bldBatch.count <= SOFT_SYNC_BLD_BATCH_MAX) {
        size_t bldBytes = sizeof(unsigned) * 2 + bldBatch.count * sizeof(VehicleSoftSyncBldEntry);
        memcpy(wireBuf + wireBytes, &bldBatch, bldBytes);
        wireBytes += bldBytes;
        if (rollBatch && rollBatch->magic == VSS_BLD_ROLLOVER_MAGIC && rollBatch->count == bldBatch.count) {
            size_t rollBytes = sizeof(unsigned) * 2 + rollBatch->count * sizeof(VehicleSoftSyncBldRolloverEntry);
            memcpy(wireBuf + wireBytes, rollBatch, rollBytes);
            wireBytes += rollBytes;
        }
    }
    if (researchBatch && researchBatch->magic == VSS_RESEARCH_PROGRESS_MAGIC &&
        researchBatch->count > 0u && researchBatch->count <= SOFT_SYNC_RESEARCH_ITEMS_MAX) {
        const size_t resBytes = sizeof(unsigned) * 2 +
                                researchBatch->count * sizeof(VehicleSoftSyncResearchEntry);
        memcpy(wireBuf + wireBytes, researchBatch, resBytes);
        wireBytes += resBytes;
    }
    return wireBytes;
}

static bool BuildWirePacketForTest(void* outBuf, size_t maxBytes, size_t* outSize, bool immediate, bool exactCargo)
{
    if (outSize) *outSize = 0;
    if (!outBuf) return false;
    VehicleSoftSyncMsg msg = {};
    VehicleSoftSyncTreasury tr = {};
    std::unique_ptr<VehicleSoftSyncBldBatch> bldBatch(new VehicleSoftSyncBldBatch());
    std::unique_ptr<VehicleSoftSyncBldRolloverBatch> rollBatch(new VehicleSoftSyncBldRolloverBatch());
    std::unique_ptr<VehicleSoftSyncResearchBatch> researchBatch(new VehicleSoftSyncResearchBatch());
    if (!BuildBatch(msg, tr, *bldBatch, rollBatch.get(), immediate, exactCargo,
                    researchBatch.get(), true)) {
        return false;
    }
    std::vector<BYTE> wireBuf(sizeof(VehicleSoftSyncMsg) + sizeof(VehicleSoftSyncTreasury) +
                              sizeof(VehicleSoftSyncBldBatch) + sizeof(VehicleSoftSyncBldRolloverBatch) +
                              sizeof(VehicleSoftSyncResearchBatch));
    size_t wireBytes = PackSoftSyncWire(msg, tr, *bldBatch, rollBatch.get(), wireBuf.data(),
                                        researchBatch.get());
    if (wireBytes == 0 || wireBytes > maxBytes) return false;
    memcpy(outBuf, wireBuf.data(), wireBytes);
    if (outSize) *outSize = wireBytes;
    return true;
}

bool VehicleSoftSync_BuildPacketForTest(void* outBuf, size_t maxBytes, size_t* outSize, bool immediate)
{
    return BuildWirePacketForTest(outBuf, maxBytes, outSize, immediate, false);
}

bool VehicleSoftSync_BuildExactPacketForTest(void* outBuf, size_t maxBytes, size_t* outSize)
{
    return BuildWirePacketForTest(outBuf, maxBytes, outSize, true, true);
}

static int ComputeImmediateSweepBatchesForCounts(unsigned totalBld, unsigned totalCon,
                                                  unsigned totalVeh, bool* outHitCap = nullptr)
{
    const unsigned conCap = ComputeImmediateConCap(totalCon);
    const unsigned coPackReserve = (totalBld > 0u && totalVeh > 0u) ? kCoPackedParkedBldReserveMax : 0u;
    const unsigned usedReserve = conCap + coPackReserve;
    const unsigned bldPerBatch = (usedReserve + 4u <= SOFT_SYNC_BLD_BATCH_MAX)
        ? (SOFT_SYNC_BLD_BATCH_MAX - usedReserve)
        : 4u;
    const unsigned bldBatches = (totalBld > 0u) ? ((totalBld + bldPerBatch - 1u) / bldPerBatch) : 0u;
    const unsigned conBatches = (conCap > 0u) ? ((totalCon + conCap - 1u) / conCap) : 0u;
    const unsigned vehBatches = (totalVeh + SOFT_SYNC_BATCH_MAX - 1u) / SOFT_SYNC_BATCH_MAX;
    unsigned needed = (bldBatches > vehBatches) ? bldBatches : vehBatches;
    if (conBatches > needed) needed = conBatches;
    if (outHitCap) *outHitCap = (needed > 2048u);
    if (needed < 8u) return 8;
    if (needed > 2048u) return 2048;
    return (int)needed;
}

static int ComputeImmediateSweepBatches(const BYTE* w, unsigned* outTotalBld, unsigned* outTotalVeh,
                                        bool* outHitCap = nullptr)
{
    unsigned totalBld = 0u;
    unsigned totalCon = 0u;
    unsigned totalVeh = 0u;
    if (w) {
        totalBld = (unsigned)SafeCountStdVector(w + WORLD_BUILDINGS_OFFSET, sizeof(BYTE*), MAX_BUILDINGS_SCAN);
        totalCon = (unsigned)SafeCountStdVector(w + WORLD_CONSTRUCTIONS_OFFSET, sizeof(BYTE*), MAX_BUILDINGS_SCAN);
        totalVeh = (unsigned)SafeCountStdVector(w + WORLD_VEHICLES_OFFSET, sizeof(BYTE*), MAX_VEHICLES_SCAN);
    }
    if (outTotalBld) *outTotalBld = totalBld;
    if (outTotalVeh) *outTotalVeh = totalVeh;
    return ComputeImmediateSweepBatchesForCounts(totalBld, totalCon, totalVeh, outHitCap);
}

static unsigned ComputePeriodicIntervalTicks(unsigned totalBld)
{
    if (totalBld <= 256u) return SOFT_SYNC_INTERVAL_TICKS;
    unsigned scaled = (SOFT_SYNC_INTERVAL_TICKS * 256u) / totalBld;
    if (scaled < SOFT_SYNC_MIN_PERIODIC_TICKS) scaled = SOFT_SYNC_MIN_PERIODIC_TICKS;
    if (scaled > SOFT_SYNC_INTERVAL_TICKS) scaled = SOFT_SYNC_INTERVAL_TICKS;
    return scaled;
}

static int ScaleImmediatePerTickByActivePeers(int perTick)
{
    if (perTick <= 1) return perTick;
    const int activePeers = LockstepNet_ActivePeerCount();
    if (activePeers > 1) {
        const int peerCap = std::max(2, 12 / activePeers);
        if (perTick > peerCap) perTick = peerCap;
    }
    return perTick;
}

static int ComputeImmediateBatchesPerTick(bool fastSweep, int sweepBatches)
{
    if (!fastSweep || sweepBatches <= 20) return 1;
    if (sweepBatches > 105) {
        // Large cities (1721+ buildings, >105 batches): finish full sweep in <= 18..29 ticks
        // so transient bld-storage drifts heal well inside a single 60-tick StateHash window.
        int perTick = (sweepBatches + 17) / 18;
        if (perTick < 5) perTick = 5;
        if (perTick > 10) perTick = 10;
        return ScaleImmediatePerTickByActivePeers(perTick);
    }
    int perTick = (sweepBatches > 80) ? ((sweepBatches + 39) / 40) : ((sweepBatches + 15) / 16);
    if (perTick < 2) perTick = 2;
    if (perTick > 4) perTick = 4;
    return ScaleImmediatePerTickByActivePeers(perTick);
}

static int ComputeUrgentImmediateBatchesPerTick(bool fastSweep, int sweepBatches)
{
    const int base = ComputeImmediateBatchesPerTick(fastSweep, sweepBatches);
    int urgent = (sweepBatches + 24) / 25;
    if (urgent < 2) urgent = 2;
    if (urgent > 14) urgent = 14;
    urgent = ScaleImmediatePerTickByActivePeers(urgent);
    return (urgent > base) ? urgent : base;
}

unsigned VehicleSoftSync_ComputePeriodicIntervalTicksForTest(unsigned totalBld)
{
    return ComputePeriodicIntervalTicks(totalBld);
}

int VehicleSoftSync_ComputeImmediateBatchesPerTickForTest(unsigned totalBld, unsigned totalCon, unsigned totalVeh)
{
    const bool fastSweep = (totalBld > 256u || totalVeh > 320u);
    const int sweepBatches = ComputeImmediateSweepBatchesForCounts(totalBld, totalCon, totalVeh, nullptr);
    return ComputeImmediateBatchesPerTick(fastSweep, sweepBatches);
}

int VehicleSoftSync_ComputeUrgentImmediateBatchesPerTickForTest(unsigned totalBld, unsigned totalCon, unsigned totalVeh)
{
    const bool fastSweep = (totalBld > 256u || totalVeh > 320u);
    const int sweepBatches = ComputeImmediateSweepBatchesForCounts(totalBld, totalCon, totalVeh, nullptr);
    return ComputeUrgentImmediateBatchesPerTick(fastSweep, sweepBatches);
}

static void EmitHostSweepDoneIfFinished(unsigned long long tick)
{
    if (!g_hostSweep.active || g_immediateSweepLeft > 0) return;
    g_lastSweepDoneTick = tick;
    g_vssDiag.sweepsCompleted++;
    g_vssDiag.lastSweepBatches = g_hostSweep.sentBatches;
    g_vssDiag.lastSweepPerTick = g_hostSweep.maxPerTick;
    g_vssDiag.lastSweepTicks = g_hostSweep.ticks;
    g_vssDiag.lastSweepHitCap = g_hostSweep.hitCap;
    g_lastSweepBldSent = g_hostSweep.bldSent;
    g_lastSweepVehSent = g_hostSweep.vehSent;
    if (H && H->log) {
        Logf("republicmp  [SOFT_SYNC] sweep_done blds=%u vehs=%u batches=%d perTick=%d ticks=%d bldUpdated=%llu vehUpdated=%llu hitCap=%d bldSent=%u vehSent=%u",
             g_hostSweep.blds, g_hostSweep.vehs, g_hostSweep.sentBatches,
             g_hostSweep.maxPerTick, g_hostSweep.ticks,
             g_vssDiag.bldUpdated, g_vssDiag.vehUpdated,
             g_hostSweep.hitCap ? 1 : 0,
             g_hostSweep.bldSent, g_hostSweep.vehSent);
    }
    memset(&g_hostSweep, 0, sizeof(g_hostSweep));
}

static void RefreshHostSweepBudgets(const BYTE* w, unsigned totalBld, unsigned totalVeh,
                                    int sweepBatches, bool hitCap)
{
    int targetBatches = sweepBatches;
    if (g_hostSweep.urgent && totalVeh > 0u) {
        const int urgentVehBatches =
            static_cast<int>((totalVeh + kParkedBatchReserveMax - 1u) / kParkedBatchReserveMax);
        if (urgentVehBatches > targetBatches) {
            targetBatches = (urgentVehBatches > 2048) ? 2048 : urgentVehBatches;
        }
    }
    if (targetBatches > g_immediateSweepLeft) {
        g_immediateSweepLeft = targetBatches;
    }
    const size_t totalCon = w
        ? (size_t)SafeCountStdVector(w + WORLD_CONSTRUCTIONS_OFFSET, sizeof(BYTE*), MAX_BUILDINGS_SCAN)
        : 0u;
    g_hostSweep.blds = totalBld;
    g_hostSweep.vehs = totalVeh;
    g_hostSweep.hitCap = g_hostSweep.hitCap || hitCap;
    if (totalBld > g_hostSweep.bldRemaining) g_hostSweep.bldRemaining = totalBld;
    if (totalCon > g_hostSweep.conRemaining) g_hostSweep.conRemaining = totalCon;
    const size_t desiredPass1Budget = static_cast<size_t>(totalVeh) * 6u;
    if (desiredPass1Budget > g_hostSweep.vehPass1Remaining) {
        g_hostSweep.vehPass1Remaining = desiredPass1Budget;
    }
    if (totalVeh > g_hostSweep.vehPass2Remaining) g_hostSweep.vehPass2Remaining = totalVeh;
}

static bool TryConsumeImmediateSweepRequest(unsigned long long tick, bool* outUrgentPending)
{
    const bool urgentPending = (InterlockedCompareExchange(&g_urgentSweepRequested, 0, 1) == 1);
    *outUrgentPending = urgentPending;
    if (!urgentPending && tick < g_lastImmediateTick + 12) return false;

    const bool immPending = (InterlockedCompareExchange(&g_immediateRequested, 0, 1) == 1);
    if (!urgentPending && !immPending) return false;

    if (g_hostSweep.active && g_immediateSweepLeft > 0) {
        if (urgentPending) {
            g_hostSweep.urgent = true;
            g_hostSweep.needsUrgentTopUp = true;
            g_hostSweep.researchSent = false;
        }
        return false;
    }
    g_lastImmediateTick = tick;
    g_vssDiag.immediateSweeps++;
    return true;
}

static int PrepareAndComputeHostTickBatchBudget(unsigned long long tick, bool immediateTriggered,
                                                bool urgentPending, bool* outImmediate)
{
    *outImmediate = false;
    unsigned totalBld = 0u;
    unsigned totalVeh = 0u;
    bool fastSweep = false;
    bool hitCap = false;
    int sweepBatches = 0;
    const BYTE* w = g_exeBase ? (g_exeBase + WORLD_RVA) : nullptr;
    if (immediateTriggered || g_immediateSweepLeft > 0) {
        sweepBatches = ComputeImmediateSweepBatches(w, &totalBld, &totalVeh, &hitCap);
        fastSweep = (totalBld > 256u || totalVeh > 320u);
        if (immediateTriggered) {
            memset(&g_hostSweep, 0, sizeof(g_hostSweep));
            g_hostSweep.active = true;
            g_hostSweep.urgent = urgentPending;
            RefreshHostSweepBudgets(w, totalBld, totalVeh, sweepBatches, hitCap);
            if (H && H->log) {
                Logf("republicmp  SOFT_SYNC: immediate sweep start (blds=%u, vehs=%u, batches=%d, fast=%d)",
                     totalBld, totalVeh, sweepBatches, fastSweep ? 1 : 0);
            }
        } else if (g_hostSweep.active && g_hostSweep.needsUrgentTopUp) {
            g_hostSweep.needsUrgentTopUp = false;
            RefreshHostSweepBudgets(w, totalBld, totalVeh, sweepBatches, hitCap);
        }
    }

    if (g_immediateSweepLeft > 0 && (g_hostSweep.urgent || fastSweep || (tick % 2) == 0)) {
        *outImmediate = true;
        int perTick = g_hostSweep.urgent
            ? ComputeUrgentImmediateBatchesPerTick(fastSweep, sweepBatches)
            : ComputeImmediateBatchesPerTick(fastSweep, sweepBatches);
        return (perTick > g_immediateSweepLeft) ? g_immediateSweepLeft : perTick;
    }
    if (g_immediateSweepLeft <= 0 &&
        (tick == 0ULL || g_lastSweepDoneTick == 0ULL ||
         tick >= g_lastSweepDoneTick + SOFT_SYNC_POST_SWEEP_QUIET_TICKS)) {
        const unsigned mapBlds = w
            ? (unsigned)SafeCountStdVector(w + WORLD_BUILDINGS_OFFSET, sizeof(BYTE*), MAX_BUILDINGS_SCAN)
            : 0u;
        if ((tick % ComputePeriodicIntervalTicks(mapBlds)) == 0ULL) return 1;
    }
    return 0;
}

static int ComputeRemainingHostSweepBatches()
{
    const unsigned conCap = ComputeEffectiveConCap(
        g_hostSweep.conRemaining, /*immediate=*/true, g_hostSweep.urgent);
    const unsigned coPackReserve =
        (g_hostSweep.vehPass1Remaining > 0u || g_hostSweep.vehPass2Remaining > 0u)
            ? kCoPackedParkedBldReserveMax
            : 0u;
    const unsigned usedReserve = conCap + coPackReserve;
    const unsigned bldPerBatch = (usedReserve + 4u <= SOFT_SYNC_BLD_BATCH_MAX)
        ? (SOFT_SYNC_BLD_BATCH_MAX - usedReserve)
        : 4u;
    const size_t bldBatches = (g_hostSweep.bldRemaining > 0u)
        ? ((g_hostSweep.bldRemaining + bldPerBatch - 1u) / bldPerBatch)
        : 0u;
    const size_t conBatches = (g_hostSweep.conRemaining > 0u && conCap > 0u)
        ? ((g_hostSweep.conRemaining + conCap - 1u) / conCap)
        : 0u;
    size_t needed = (bldBatches > conBatches) ? bldBatches : conBatches;
    if (needed == 0u && (g_hostSweep.bldRemaining > 0u || g_hostSweep.conRemaining > 0u)) {
        needed = 1u;
    }
    const int maxAllowed = (g_hostSweep.sentBatches < 2048) ? (2048 - g_hostSweep.sentBatches) : 0;
    if (maxAllowed <= 0) return 0;
    return (needed > static_cast<size_t>(maxAllowed)) ? maxAllowed : static_cast<int>(needed);
}

static int SubmitHostTickSoftSyncBatches(int batchesThisTick, bool immediate,
                                         VehicleSoftSyncPacketSinkFn sinkFn = nullptr,
                                         void* sinkCtx = nullptr)
{
    VehicleSoftSyncMsg& msg = g_hostTickScratch.msg;
    VehicleSoftSyncTreasury& tr = g_hostTickScratch.tr;
    VehicleSoftSyncBldBatch& bldBatch = g_hostTickScratch.bldBatch;
    VehicleSoftSyncBldRolloverBatch& rollBatch = g_hostTickScratch.rollBatch;
    VehicleSoftSyncResearchBatch& researchBatch = g_hostTickScratch.researchBatch;
    BYTE* wireBuf = g_hostTickScratch.wireBuf;

    int sent = 0;
    for (int bi = 0; bi < batchesThisTick; ++bi) {
        if (immediate) {
            if (g_immediateSweepLeft <= 0) break;
            --g_immediateSweepLeft;
        }
        const bool captureResearch = !immediate || !g_hostSweep.active || !g_hostSweep.researchSent;
        if (!BuildBatch(msg, tr, bldBatch, &rollBatch, immediate, immediate,
                        &researchBatch, captureResearch)) {
            if (immediate) g_immediateSweepLeft = 0;
            break;
        }
        if (immediate && g_hostSweep.active && captureResearch) {
            g_hostSweep.researchSent = true;
        }
        g_vssDiag.batchesSent++;
        if (immediate && g_hostSweep.active) {
            ++g_hostSweep.sentBatches;
            g_hostSweep.bldSent += bldBatch.count;
            g_hostSweep.vehSent += msg.count;
        }
        const size_t wireBytes = PackSoftSyncWire(msg, tr, bldBatch, &rollBatch, wireBuf, &researchBatch);
        if (sinkFn) {
            sinkFn(wireBuf, wireBytes, sinkCtx);
        } else {
            Commands_Submit(LS_CMD_VEHICLE_SOFT_SYNC, wireBuf, wireBytes);
        }
        ++sent;
        if (immediate && g_hostSweep.active) {
            if (g_hostSweep.bldRemaining == 0u && g_hostSweep.conRemaining == 0u &&
                g_hostSweep.vehPass1Remaining == 0u && g_hostSweep.vehPass2Remaining == 0u) {
                g_immediateSweepLeft = 0;
                break;
            }
            if (g_immediateSweepLeft == 0 &&
                (g_hostSweep.bldRemaining > 0u || g_hostSweep.conRemaining > 0u) &&
                !g_hostSweep.hitCap && g_hostSweep.sentBatches < 2048) {
                g_immediateSweepLeft = ComputeRemainingHostSweepBatches();
            }
        }
    }
    return sent;
}

static int RunHostSoftSyncTickCore(unsigned long long tick,
                                   VehicleSoftSyncPacketSinkFn sinkFn,
                                   void* sinkCtx)
{
    bool urgentPending = false;
    const bool immediateTriggered = TryConsumeImmediateSweepRequest(tick, &urgentPending);
    bool immediate = false;
    const int batchesThisTick =
        PrepareAndComputeHostTickBatchBudget(tick, immediateTriggered, urgentPending, &immediate);
    if (batchesThisTick <= 0) {
        EmitHostSweepDoneIfFinished(tick);
        return 0;
    }
    if (immediate && g_hostSweep.active) {
        ++g_hostSweep.ticks;
        if (batchesThisTick > g_hostSweep.maxPerTick) {
            g_hostSweep.maxPerTick = batchesThisTick;
        }
    }
    const int sent = SubmitHostTickSoftSyncBatches(batchesThisTick, immediate, sinkFn, sinkCtx);
    EmitHostSweepDoneIfFinished(tick);
    return sent;
}

void VehicleSoftSync_HostTick(unsigned long long tick)
{
    if (!LockstepNet_IsConnected() || !LockstepNet_IsHost() || !Commands_Capturing()) return;
    (void)RunHostSoftSyncTickCore(tick, nullptr, nullptr);
}

int VehicleSoftSync_RunHostTickForTest(unsigned long long tick,
                                       VehicleSoftSyncPacketSinkFn sinkFn,
                                       void* sinkCtx)
{
    return RunHostSoftSyncTickCore(tick, sinkFn, sinkCtx);
}

struct ParsedSoftSyncPacket {
    VehicleSoftSyncMsg* msg;
    VehicleSoftSyncTreasury* treasury;
    VehicleSoftSyncBldBatch* bldBatch;
    VehicleSoftSyncBldRolloverBatch* rollBatch;
    VehicleSoftSyncResearchBatch* researchBatch;
};

static bool ParseSoftSyncPacketMutable(BYTE* data, size_t size, ParsedSoftSyncPacket* out)
{
    if (!data || !out || size < sizeof(unsigned)) return false;
    memset(out, 0, sizeof(*out));
    VehicleSoftSyncMsg* msg = (VehicleSoftSyncMsg*)data;
    if (msg->count > SOFT_SYNC_BATCH_MAX) return false;
    size_t offset = sizeof(unsigned) + msg->count * sizeof(VehicleSoftSyncEntry);
    if (size < offset) return false;
    out->msg = msg;

    if (offset + sizeof(VehicleSoftSyncTreasury) <= size &&
        *(const unsigned*)(data + offset) == VSS_TREASURY_MAGIC) {
        out->treasury = (VehicleSoftSyncTreasury*)(data + offset);
        offset += sizeof(VehicleSoftSyncTreasury);
    }
    if (offset + sizeof(unsigned) * 2 <= size &&
        *(const unsigned*)(data + offset) == VSS_BLD_STORAGE_MAGIC) {
        VehicleSoftSyncBldBatch* bb = (VehicleSoftSyncBldBatch*)(data + offset);
        if (bb->count == 0 || bb->count > SOFT_SYNC_BLD_BATCH_MAX) return false;
        size_t bldBytes = sizeof(unsigned) * 2 + bb->count * sizeof(VehicleSoftSyncBldEntry);
        if (offset + bldBytes > size) return false;
        out->bldBatch = bb;
        offset += bldBytes;
        if (offset + sizeof(unsigned) * 2 <= size &&
            *(const unsigned*)(data + offset) == VSS_BLD_ROLLOVER_MAGIC) {
            VehicleSoftSyncBldRolloverBatch* rb = (VehicleSoftSyncBldRolloverBatch*)(data + offset);
            if (rb->count != bb->count || rb->count > SOFT_SYNC_BLD_BATCH_MAX) return false;
            size_t rollBytes = sizeof(unsigned) * 2 + rb->count * sizeof(VehicleSoftSyncBldRolloverEntry);
            if (offset + rollBytes > size) return false;
            out->rollBatch = rb;
            offset += rollBytes;
        }
    }
    if (offset + sizeof(unsigned) * 2 <= size &&
        *(const unsigned*)(data + offset) == VSS_RESEARCH_PROGRESS_MAGIC) {
        VehicleSoftSyncResearchBatch* resb = (VehicleSoftSyncResearchBatch*)(data + offset);
        if (resb->count == 0u || resb->count > SOFT_SYNC_RESEARCH_ITEMS_MAX) return false;
        const size_t resBytes = sizeof(unsigned) * 2 +
                                resb->count * sizeof(VehicleSoftSyncResearchEntry);
        if (offset + resBytes > size) return false;
        out->researchBatch = resb;
        offset += resBytes;
    }
    if (offset != size) return false;
    return msg->count > 0 || out->treasury != nullptr ||
           out->bldBatch != nullptr || out->researchBatch != nullptr;
}

static size_t MissIdHashIdx(uint32_t id, size_t mask)
{
    return (static_cast<size_t>(id) * 2654435761u) & mask;
}

static void BuildMissIdTable(MissIdTable& tbl, BYTE* const* begin, size_t total, unsigned idOffset)
{
    size_t targetCap = 128u;
    const size_t minCap = (total < 32u) ? 64u : (total * 2u);
    while (targetCap < minCap && targetCap < (1u << 20)) {
        targetCap <<= 1;
    }
    if (tbl.slots.size() < targetCap) {
        tbl.slots.assign(targetCap, {});
        tbl.stamp = 1u;
    } else {
        ++tbl.stamp;
        if (tbl.stamp == 0) {
            memset(tbl.slots.data(), 0, tbl.slots.size() * sizeof(MissIdSlot));
            tbl.stamp = 1u;
        }
    }
    const size_t cap = tbl.slots.size();
    const size_t mask = cap - 1u;
    const uint32_t stamp = tbl.stamp;
    for (size_t i = 0; i < total; ++i) {
        BYTE* obj = begin[i];
        if (!obj) continue;
        const uint32_t id = *(const uint32_t*)(obj + idOffset);
        const size_t baseIdx = MissIdHashIdx(id, mask);
        for (size_t step = 0; step < cap; ++step) {
            MissIdSlot& slot = tbl.slots[(baseIdx + step) & mask];
            if (slot.stamp != stamp) {
                slot.id = id;
                slot.place = (int)i;
                slot.ptr = obj;
                slot.stamp = stamp;
                break;
            }
            if (slot.id == id) break; // keep first match, matching linear scan
        }
    }
}

static BYTE* LookupMissIdTable(const MissIdTable& tbl, uint32_t id, int* outPlace)
{
    const size_t cap = tbl.slots.size();
    if (cap == 0 || tbl.stamp == 0) return nullptr;
    const size_t mask = cap - 1u;
    const uint32_t stamp = tbl.stamp;
    const size_t baseIdx = MissIdHashIdx(id, mask);
    for (size_t step = 0; step < cap; ++step) {
        const MissIdSlot& slot = tbl.slots[(baseIdx + step) & mask];
        if (slot.stamp != stamp) return nullptr;
        if (slot.id == id) {
            if (outPlace) *outPlace = slot.place;
            return slot.ptr;
        }
    }
    return nullptr;
}

static BYTE* FindIdWithHint(BYTE* const* begin, size_t total, int place, uint32_t id,
                            unsigned idOffset, MissIdTable& missTbl, bool& missBuilt,
                            int* outPlace = nullptr)
{
    if (place >= 0 && (size_t)place < total) {
        BYTE* obj = begin[place];
        if (obj && *(const uint32_t*)(obj + idOffset) == id) {
            if (outPlace) *outPlace = place;
            return obj;
        }
    }
    if (!missBuilt) {
        BuildMissIdTable(missTbl, begin, total, idOffset);
        missBuilt = true;
    }
    return LookupMissIdTable(missTbl, id, outPlace);
}

static void RefreshVehicleBatchAtBoundary(const BYTE* w, VehicleSoftSyncMsg* msg)
{
    if (!w || !msg || msg->count == 0) return;
    BYTE** begin = *(BYTE***)(w + WORLD_VEHICLES_OFFSET);
    BYTE** end = *(BYTE***)(w + WORLD_VEHICLES_OFFSET + 8);
    if (!begin || end <= begin) return;
    size_t total = (size_t)(end - begin);
    if (total > MAX_VEHICLES_SCAN) return;

    bool missVehBuilt = false;
    for (unsigned i = 0; i < msg->count; ++i) {
        VehicleSoftSyncEntry& e = msg->entries[i];
        if (e.vehicleId == 0xFFFFFFFFu) continue;
        int resolvedPlace = e.place;
        BYTE* v = FindIdWithHint(begin, total, e.place, e.vehicleId, VEH_ID_OFFSET,
                                 g_vehMissTable, missVehBuilt, &resolvedPlace);
        if (!v || IsVehicleInSpaceFlightRaw(w, v)) {
            e.vehicleId = 0xFFFFFFFFu;
            e.place = -1;
            continue;
        }
        const bool exactCargo = (e.flags & VSS_ENTRY_FLAG_EXACT_CARGO) != 0;
        if (!FillEntrySafe(v, resolvedPlace, exactCargo, e)) {
            e.vehicleId = 0xFFFFFFFFu;
            e.place = -1;
        }
    }
}

static bool MatchesSoftSyncBldIdentity(const BYTE* b, const VehicleSoftSyncBldEntry& e)
{
    if (e.category < -1 || !isfinite(e.posX) || !isfinite(e.posY) || !isfinite(e.posZ)) return false;
    float bx = 0.0f;
    float by = 0.0f;
    float bz = 0.0f;
    int16_t cat = -2;
    if (!TryReadValidSoftSyncBuildingIdentity(b, bx, by, bz, cat)) return false;
    return cat == e.category &&
           fabsf(bx - e.posX) <= 0.5f &&
           fabsf(bz - e.posZ) <= 0.5f &&
           fabsf(by - e.posY) < 1.0f;
}

static BYTE* TryResolveBldHintInList(BYTE* const* begin, size_t total, int idx,
                                     unsigned char listKind, const VehicleSoftSyncBldEntry& e,
                                     int* outPlace, unsigned char* outListKind)
{
    if (!begin || idx < 0 || (size_t)idx >= total) return nullptr;
    BYTE* cand = begin[idx];
    if (!cand || *(const int*)cand != e.bldId) return nullptr;
    if (!MatchesSoftSyncBldIdentity(cand, e)) return nullptr;
    if (e.category == -1) {
        float bx = 0.0f, by = 0.0f, bz = 0.0f;
        int16_t cat = -2;
        if (!TryReadValidSoftSyncBuildingIdentity(cand, bx, by, bz, cat)) return nullptr;
        const float dx = bx - e.posX;
        const float dy = by - e.posY;
        const float dz = bz - e.posZ;
        if (dx * dx + dy * dy + dz * dz >= 0.0025f) return nullptr;
    }
    if (outPlace) *outPlace = idx;
    if (outListKind) *outListKind = listKind;
    return cand;
}

static void ScanBldListForUniqueMatch(BYTE* const* begin, size_t total, unsigned char listKind,
                                      const VehicleSoftSyncBldEntry& e,
                                      BYTE*& ioMatch, int& ioPlace, unsigned char& ioListKind,
                                      int& ioMatchCount)
{
    if (!begin || total == 0 || ioMatchCount > 1) return;
    for (size_t i = 0; i < total; ++i) {
        BYTE* cand = begin[i];
        if (!cand || cand == ioMatch) continue;
        if (!MatchesSoftSyncBldIdentity(cand, e)) continue;
        ++ioMatchCount;
        if (ioMatchCount == 1) {
            ioMatch = cand;
            ioPlace = static_cast<int>(i);
            ioListKind = listKind;
        } else {
            ioMatch = nullptr;
            return;
        }
    }
}

struct NullTypeConBestMatch {
    BYTE* ptr;
    int place;
    unsigned char listKind;
    float distSq;
    int idxDist;
    bool preferredList;
    bool exactId;
};

static bool IsBetterNullTypeConCandidate(float distSq, bool prefList, bool exactId, int idxDist,
                                         const NullTypeConBestMatch& cur)
{
    if (!cur.ptr) return true;
    if (fabsf(distSq - cur.distSq) > 1e-5f) return distSq < cur.distSq;
    if (prefList != cur.preferredList) return prefList;
    if (exactId != cur.exactId) return exactId;
    return idxDist < cur.idxDist;
}

static void ScanListForNearestNullTypeCon(BYTE* const* begin, size_t total, unsigned char listKind,
                                          const VehicleSoftSyncBldEntry& e,
                                          NullTypeConBestMatch& ioBest)
{
    if (!begin || total == 0) return;
    const int refIdx = (e.place >= 0) ? e.place : e.bldId;
    const bool prefList = (listKind == e.reserved);
    for (size_t i = 0; i < total; ++i) {
        BYTE* cand = begin[i];
        if (!cand) continue;
        float bx = 0.0f, by = 0.0f, bz = 0.0f;
        int16_t cat = -2;
        if (!TryReadValidSoftSyncBuildingIdentity(cand, bx, by, bz, cat) || cat != -1) continue;
        const float dx = bx - e.posX;
        const float dy = by - e.posY;
        const float dz = bz - e.posZ;
        const float distSq = dx * dx + dy * dy + dz * dz;
        if (!isfinite(distSq) || distSq >= (0.25f * 0.25f)) continue;
        const int idx = static_cast<int>(i);
        const int idxDist = (refIdx >= 0) ? abs(idx - refIdx) : idx;
        const bool exactId = (*(const int*)cand == e.bldId);
        if (IsBetterNullTypeConCandidate(distSq, prefList, exactId, idxDist, ioBest)) {
            ioBest = { cand, idx, listKind, distSq, idxDist, prefList, exactId };
        }
    }
}

static BYTE* ResolveNullTypeConByNearestPos(BYTE* const* firstList, size_t firstTotal, unsigned char firstKind,
                                            BYTE* const* secondList, size_t secondTotal, unsigned char secondKind,
                                            const VehicleSoftSyncBldEntry& e,
                                            int* outPlace, unsigned char* outListKind)
{
    NullTypeConBestMatch best = { nullptr, -1, e.reserved, 1e30f, 0x7FFFFFFF, false, false };
    ScanListForNearestNullTypeCon(firstList, firstTotal, firstKind, e, best);
    ScanListForNearestNullTypeCon(secondList, secondTotal, secondKind, e, best);
    if (!best.ptr) return nullptr;
    if (outPlace) *outPlace = best.place;
    if (outListKind) *outListKind = best.listKind;
    return best.ptr;
}

static BYTE* ResolveBuildingByIdentity(BYTE* const* beginBld, size_t totalBld,
                                       BYTE* const* beginCon, size_t totalCon,
                                       const VehicleSoftSyncBldEntry& e,
                                       int* outPlace = nullptr,
                                       unsigned char* outListKind = nullptr)
{
    if (e.bldId < 0 || e.category < -1) return nullptr;
    BYTE* const* firstList = (e.reserved == 1) ? beginCon : beginBld;
    const size_t firstTotal = (e.reserved == 1) ? totalCon : totalBld;
    const unsigned char firstKind = (e.reserved == 1) ? 1u : 0u;
    BYTE* const* secondList = (e.reserved == 1) ? beginBld : beginCon;
    const size_t secondTotal = (e.reserved == 1) ? totalBld : totalCon;
    const unsigned char secondKind = (e.reserved == 1) ? 0u : 1u;

    const int hints[2] = { e.place, e.bldId };
    for (int h = 0; h < 2; ++h) {
        if (h == 1 && hints[1] == hints[0]) continue;
        if (BYTE* hit = TryResolveBldHintInList(firstList, firstTotal, hints[h], firstKind, e, outPlace, outListKind)) {
            return hit;
        }
        if (BYTE* hit = TryResolveBldHintInList(secondList, secondTotal, hints[h], secondKind, e, outPlace, outListKind)) {
            return hit;
        }
    }

    BYTE* uniqueMatch = nullptr;
    int uniquePlace = -1;
    unsigned char uniqueKind = e.reserved;
    int matchCount = 0;
    ScanBldListForUniqueMatch(firstList, firstTotal, firstKind, e,
                              uniqueMatch, uniquePlace, uniqueKind, matchCount);
    ScanBldListForUniqueMatch(secondList, secondTotal, secondKind, e,
                              uniqueMatch, uniquePlace, uniqueKind, matchCount);
    if (matchCount == 1 && uniqueMatch) {
        if (outPlace) *outPlace = uniquePlace;
        if (outListKind) *outListKind = uniqueKind;
        return uniqueMatch;
    }
    if (e.category == -1 && matchCount > 1) {
        return ResolveNullTypeConByNearestPos(firstList, firstTotal, firstKind,
                                              secondList, secondTotal, secondKind,
                                              e, outPlace, outListKind);
    }
    return nullptr;
}

static void RefreshBuildingBatchAtBoundary(const BYTE* w, VehicleSoftSyncBldBatch* bldBatch,
                                           VehicleSoftSyncBldRolloverBatch* rollBatch)
{
    if (!w || !bldBatch || bldBatch->count == 0) return;
    BYTE** beginBld = *(BYTE***)(w + WORLD_BUILDINGS_OFFSET);
    BYTE** endBld = *(BYTE***)(w + WORLD_BUILDINGS_OFFSET + 8);
    size_t totalBld = (beginBld && endBld > beginBld) ? (size_t)(endBld - beginBld) : 0;
    if (totalBld > MAX_BUILDINGS_SCAN) totalBld = 0;

    BYTE** beginCon = *(BYTE***)(w + WORLD_CONSTRUCTIONS_OFFSET);
    BYTE** endCon = *(BYTE***)(w + WORLD_CONSTRUCTIONS_OFFSET + 8);
    size_t totalCon = (beginCon && endCon > beginCon) ? (size_t)(endCon - beginCon) : 0;
    if (totalCon > MAX_BUILDINGS_SCAN) totalCon = 0;

    for (unsigned i = 0; i < bldBatch->count; ++i) {
        VehicleSoftSyncBldEntry& e = bldBatch->entries[i];
        if (e.bldId < 0) continue;
        int resolvedPlace = e.place;
        unsigned char listKind = e.reserved;
        BYTE* b = ResolveBuildingByIdentity(beginBld, totalBld, beginCon, totalCon, e,
                                            &resolvedPlace, &listKind);
        VehicleSoftSyncBldRolloverEntry* rollEntry =
            (rollBatch && i < rollBatch->count) ? &rollBatch->entries[i] : nullptr;
        if (!b || !FillBldEntrySafe(b, resolvedPlace, listKind, e, rollEntry, false)) {
            e.bldId = -1;
            e.place = -1;
        }
    }
}

void VehicleSoftSync_RefreshCommandTreasury(void* data, size_t size)
{
    if (!data || !g_exeBase) return;
    ParsedSoftSyncPacket parsed = {};
    if (!ParseSoftSyncPacketMutable((BYTE*)data, size, &parsed)) return;

    DiagLog_BeginSafeSeh();
    __try {
        const BYTE* w = g_exeBase + WORLD_RVA;
        if (parsed.treasury) {
            VehicleSoftSyncTreasury tr = {};
            CaptureSoftSyncTreasury(w, tr);
            if (tr.magic == VSS_TREASURY_MAGIC) {
                *parsed.treasury = tr;
            }
        }
        RefreshVehicleBatchAtBoundary(w, parsed.msg);
        RefreshBuildingBatchAtBoundary(w, parsed.bldBatch, parsed.rollBatch);
        if (parsed.researchBatch) {
            TwoStates_RefreshSoftSyncResearchEntries(
                w, parsed.researchBatch->entries, parsed.researchBatch->count);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

static bool ApplySoftSyncTreasury(BYTE* w, const BYTE* trPtr)
{
    VehicleSoftSyncTreasury tr = {};
    memcpy(&tr, trPtr, sizeof(tr));
    if (tr.magic != VSS_TREASURY_MAGIC || (tr.flags & 1u) == 0 || *(int*)(w + WORLD_UNLIMITED_MONEY_OFFSET) != 0)
        return false;
    if ((tr.flags & 2u) != 0 && TwoStates_IsActive()) {
        TwoStates_SyncBalancesFromHost(tr.stateRub[0], tr.stateRub[1], tr.stateUsd[0], tr.stateUsd[1]);
    } else if (isfinite(tr.worldRub) && isfinite(tr.worldUsd)) {
        *(double*)(w + WORLD_RUB_OFFSET) = tr.worldRub;
        *(double*)(w + WORLD_USD_OFFSET) = tr.worldUsd;
    }
    return true;
}

static bool ClearBuildingSlotAmounts(BYTE* sBeg, size_t localCount)
{
    bool changed = false;
    for (size_t j = 0; j < localCount && j < kMaxLocalCargoEntries; j++) {
        float* pAmt = (float*)(sBeg + j * CARGO_ENTRY_SIZE + CARGO_AMOUNT_OFFSET);
        if (fabsf(*pAmt) > 1e-4f) changed = true;
        *pAmt = 0.0f;
    }
    return changed;
}

static bool TryGrowCargoEntryVector(BYTE* slot, BYTE*& sBeg, size_t& localCount, size_t& capCount)
{
    if (!slot || !g_exeBase || g_exeBase[RVA_VEC_CARGO_ENTRY_PUSH_BACK] == 0) return false;
    typedef void (*GrowVecFn)(void*, unsigned __int64);
    ((GrowVecFn)(g_exeBase + RVA_VEC_CARGO_ENTRY_PUSH_BACK))(slot, 1ULL);
    sBeg = *(BYTE**)slot;
    BYTE* sEnd = *(BYTE**)(slot + 8);
    BYTE* sCap = *(BYTE**)(slot + 16);
    if (!sBeg || sEnd < sBeg || sCap < sEnd || (sEnd - sBeg) % CARGO_ENTRY_SIZE != 0) return false;
    size_t newCount = (size_t)((sEnd - sBeg) / CARGO_ENTRY_SIZE);
    if (newCount == 0) return false;
    localCount = newCount - 1;
    capCount = (size_t)((sCap - sBeg) / CARGO_ENTRY_SIZE);
    *(BYTE**)(slot + 8) = sBeg + localCount * CARGO_ENTRY_SIZE;
    return localCount < capCount;
}

static void SyncSingleSlotResource(const BYTE* w, BYTE* slot, BYTE*& sBeg, size_t& localCount,
                                   size_t& capCount, unsigned resHash, float amount, bool& changed,
                                   size_t* outMatchedIdx = nullptr)
{
    if (outMatchedIdx) *outMatchedIdx = kMaxLocalCargoEntries;
    if (!isfinite(amount) || !resHash) return;
    for (size_t j = 0; j < localCount && j < kMaxLocalCargoEntries; j++) {
        BYTE* entry = sBeg + j * CARGO_ENTRY_SIZE;
        if (HashResourceName(*(const char**)entry) == resHash) {
            if (outMatchedIdx) *outMatchedIdx = j;
            float prev = *(float*)(entry + CARGO_AMOUNT_OFFSET);
            if (fabsf(prev - amount) > 1e-4f) changed = true;
            *(float*)(entry + CARGO_AMOUNT_OFFSET) = amount;
            return;
        }
    }
    const char* resPtr = FindResourceByHash(w, resHash);
    if (!resPtr || localCount >= kMaxLocalCargoEntries) return;
    if ((!sBeg || localCount >= capCount) && !TryGrowCargoEntryVector(slot, sBeg, localCount, capCount)) return;
    size_t newIdx = localCount;
    BYTE* entry = sBeg + newIdx * CARGO_ENTRY_SIZE;
    *(const char**)entry = resPtr;
    *(float*)(entry + CARGO_AMOUNT_OFFSET) = amount;
    *(float*)(entry + 0x0C) = 0.0f;
    ++localCount;
    *(BYTE**)(slot + 8) = sBeg + localCount * CARGO_ENTRY_SIZE;
    if (outMatchedIdx) *outMatchedIdx = newIdx;
    changed = true;
}

struct DeferredBldResource {
    BYTE* bld;
    unsigned resHash;
};
static constexpr unsigned kMaxDeferredBldResources = SOFT_SYNC_BATCH_MAX * 2u;

static bool IsDeferredBldResource(const DeferredBldResource* list, unsigned count,
                                  const BYTE* bld, unsigned resHash, bool matchAnyRes = false)
{
    if (!list || count == 0u || !bld || (!matchAnyRes && !resHash)) return false;
    for (unsigned i = 0; i < count; ++i) {
        if (list[i].bld == bld && (matchAnyRes || list[i].resHash == resHash)) return true;
    }
    return false;
}

static size_t FindSlotEntryByHashRaw(BYTE* sBeg, size_t localCount, unsigned resHash)
{
    if (!sBeg || !resHash) return kMaxLocalCargoEntries;
    for (size_t j = 0; j < localCount && j < kMaxLocalCargoEntries; ++j) {
        BYTE* entry = sBeg + j * CARGO_ENTRY_SIZE;
        if (HashResourceName(*(const char**)entry) == resHash) return j;
    }
    return kMaxLocalCargoEntries;
}

static bool SyncBuildingStorageSlot(const BYTE* w, const BYTE* bld, BYTE* slot, unsigned char hostCount,
                                    const unsigned* resHashes, const float* amounts,
                                    const DeferredBldResource* deferredRes = nullptr,
                                    unsigned deferredResCount = 0u)
{
    BYTE* sBeg = *(BYTE**)slot;
    BYTE* sEnd = *(BYTE**)(slot + 8);
    BYTE* sCap = *(BYTE**)(slot + 16);
    if (sEnd < sBeg || (sCap != nullptr && sCap < sEnd) ||
        (sBeg && (sEnd - sBeg) % CARGO_ENTRY_SIZE != 0)) {
        return false;
    }
    size_t localCount = sBeg ? (size_t)((sEnd - sBeg) / CARGO_ENTRY_SIZE) : 0;
    if (hostCount == 0) {
        if (localCount > 0 && sBeg) {
            bool anyCleared = false;
            if (deferredResCount == 0u) {
                anyCleared = ClearBuildingSlotAmounts(sBeg, localCount);
            } else {
                const size_t n = localCount < kMaxLocalCargoEntries ? localCount : kMaxLocalCargoEntries;
                for (size_t j = 0; j < n; ++j) {
                    BYTE* entry = sBeg + j * CARGO_ENTRY_SIZE;
                    if (IsDeferredBldResource(deferredRes, deferredResCount, bld,
                                              HashResourceName(*(const char**)entry))) {
                        continue;
                    }
                    float* pAmt = (float*)(entry + CARGO_AMOUNT_OFFSET);
                    if (fabsf(*pAmt) > 1e-4f) anyCleared = true;
                    *pAmt = 0.0f;
                }
            }
            if (anyCleared) {
                g_vssDiag.bldStorageUpdated++;
                return true;
            }
        }
        return false;
    }
    if (hostCount > SOFT_SYNC_BLD_SLOT_ENTRIES_MAX) hostCount = SOFT_SYNC_BLD_SLOT_ENTRIES_MAX;
    size_t capCount = (sBeg && sCap >= sEnd) ? (size_t)((sCap - sBeg) / CARGO_ENTRY_SIZE) : localCount;
    bool changed = false;
    bool matched[kMaxLocalCargoEntries] = {};
    for (unsigned char k = 0; k < hostCount; k++) {
        if (IsDeferredBldResource(deferredRes, deferredResCount, bld, resHashes[k])) {
            const size_t idx = FindSlotEntryByHashRaw(sBeg, localCount, resHashes[k]);
            if (idx < kMaxLocalCargoEntries) matched[idx] = true;
            continue;
        }
        size_t matchedIdx = kMaxLocalCargoEntries;
        SyncSingleSlotResource(w, slot, sBeg, localCount, capCount, resHashes[k], amounts[k], changed, &matchedIdx);
        if (matchedIdx < kMaxLocalCargoEntries) matched[matchedIdx] = true;
    }
    if (hostCount < SOFT_SYNC_BLD_SLOT_ENTRIES_MAX && sBeg && localCount <= kMaxLocalCargoEntries) {
        for (size_t j = 0; j < localCount; j++) {
            if (!matched[j]) {
                BYTE* entry = sBeg + j * CARGO_ENTRY_SIZE;
                if (IsDeferredBldResource(deferredRes, deferredResCount, bld,
                                          HashResourceName(*(const char**)entry))) {
                    continue;
                }
                float* pAmt = (float*)(entry + CARGO_AMOUNT_OFFSET);
                if (fabsf(*pAmt) > 1e-4f) changed = true;
                *pAmt = 0.0f;
            }
        }
    }
    if (changed) g_vssDiag.bldStorageUpdated++;
    return changed;
}

static unsigned ComputeAdaptiveBldHealSampleCap(size_t totalBld)
{
    if (totalBld <= 1665u) return 5u;
    unsigned scaled = 5u + (unsigned)((totalBld - 1665u + 99u) / 100u);
    if (scaled > SOFT_SYNC_BLD_BATCH_MAX) scaled = SOFT_SYNC_BLD_BATCH_MAX;
    return scaled;
}

unsigned VehicleSoftSync_ComputeBldHealSampleCapForTest(unsigned totalBld)
{
    return ComputeAdaptiveBldHealSampleCap((size_t)totalBld);
}

static void MaybeLogSoftSyncBldHealSample(const VehicleSoftSyncBldEntry& e,
                                          size_t totalBld,
                                          float prevProg, bool progChanged,
                                          float prevProd, bool prodChanged,
                                          bool storChanged)
{
    const ULONGLONG now = GetTickCount64();
    if (g_lastHealSampleMs != 0 && (now - g_lastHealSampleMs) >= 3000ULL) {
        g_healSamplesInWindow = 0;
    }
    if (g_healSamplesInWindow >= ComputeAdaptiveBldHealSampleCap(totalBld)) return;
    ++g_healSamplesInWindow;
    g_lastHealSampleMs = now;
    if (H && H->log) {
        Logf("republicmp  [SOFT_SYNC] bld_heal bldId=%d list=%u prog=%s(%.4f->%.4f) prod=%s(%.2f->%.2f) stor=%d",
             e.bldId, (unsigned)e.reserved,
             progChanged ? "1" : "0", isfinite(prevProg) ? prevProg : -1.0f, isfinite(e.progress) ? e.progress : -1.0f,
             prodChanged ? "1" : "0", isfinite(prevProd) ? prevProd : -1.0f, isfinite(e.produced) ? e.produced : -1.0f,
             storChanged ? 1 : 0);
    }
}

static bool IsVerifiedFarmFieldRaw(const VehicleSoftSyncBldEntry& e,
                                   unsigned char resolvedListKind, int16_t localCat)
{
    if (resolvedListKind > 1u || e.reserved > 1u ||
        e.category != kBldCatFarmField || localCat != kBldCatFarmField) {
        return false;
    }
    return isfinite(e.progress) && e.progress >= 0.0f && e.progress <= 1.05f;
}

static bool AssignFloatIfChanged(BYTE* base, unsigned off, float nextVal, bool requireNonNeg)
{
    if (!isfinite(nextVal) || (requireNonNeg && nextVal < 0.0f)) return false;
    float* dst = (float*)(base + off);
    const bool changed = !isfinite(*dst) || fabsf(*dst - nextVal) > 1e-4f;
    *dst = nextVal;
    return changed;
}

static void ResetFarmFieldStageFloatsRaw(BYTE* b, bool& ioChanged)
{
    static const unsigned kStageOffsets[6] = {
        FIELD_SOW_WORKER_OFFSET, FIELD_CROP_GROWTH_OFFSET, FIELD_HARVEST_WORKER_OFFSET,
        FIELD_YIELDED_ROT_OFFSET, FIELD_SOW_TRACTOR_OFFSET, FIELD_HARVEST_COMBINE_OFFSET
    };
    for (unsigned off : kStageOffsets) {
        float* dst = reinterpret_cast<float*>(b + off);
        if (!isfinite(*dst) || *dst != 0.0f) ioChanged = true;
        *dst = 0.0f;
    }
}

static void ApplyGrowingOrRipeFarmFieldInvariantsRaw(BYTE* b, float cropGrowth, bool& ioChanged)
{
    if (AssignFloatIfChanged(b, FIELD_SOW_WORKER_OFFSET, 1.0f, true)) ioChanged = true;
    if (AssignFloatIfChanged(b, FIELD_SOW_TRACTOR_OFFSET, 1.0f, true)) ioChanged = true;
    if (cropGrowth < 1.0f) {
        if (AssignFloatIfChanged(b, FIELD_HARVEST_WORKER_OFFSET, 0.0f, true)) ioChanged = true;
        if (AssignFloatIfChanged(b, FIELD_HARVEST_COMBINE_OFFSET, 0.0f, true)) ioChanged = true;
    }
}

static bool TryApplyFarmFieldCropStageLeafSeh(BYTE* b,
                                              const VehicleSoftSyncBldRolloverEntry* rollEntry,
                                              bool* outChanged)
{
    if (outChanged) *outChanged = false;
    if (!IsCanonicalAlignedPtrX64(b) || !rollEntry) return false;
    const float cropGrowth = rollEntry->utilRatio;
    const float yieldedRot = rollEntry->prodTimer;
    if (!isfinite(cropGrowth) || cropGrowth < 0.0f || cropGrowth > 1.0f ||
        !isfinite(yieldedRot) || yieldedRot < 0.0f || yieldedRot > 1.05f) {
        return false;
    }
    bool ok = false;
    bool changed = false;
    DiagLog_BeginSafeSeh();
    __try {
        const float prevGrowth = *reinterpret_cast<const float*>(b + FIELD_CROP_GROWTH_OFFSET);
        if (cropGrowth == 0.0f && (!isfinite(prevGrowth) || prevGrowth > 0.0f)) {
            ResetFarmFieldStageFloatsRaw(b, changed);
        } else {
            if (AssignFloatIfChanged(b, FIELD_CROP_GROWTH_OFFSET, cropGrowth, true)) changed = true;
            if (AssignFloatIfChanged(b, FIELD_YIELDED_ROT_OFFSET, yieldedRot, true)) changed = true;
            if (cropGrowth > 0.0f) {
                ApplyGrowingOrRipeFarmFieldInvariantsRaw(b, cropGrowth, changed);
            }
        }
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
        ok = false;
        changed = false;
    }
    DiagLog_EndSafeSeh();
    if (ok && outChanged) *outChanged = changed;
    return ok;
}

static bool ApplySingleSoftSyncBuildingEntry(const BYTE* w, BYTE* b, size_t totalBld,
                                             const VehicleSoftSyncBldEntry& e,
                                             unsigned char resolvedListKind,
                                             const VehicleSoftSyncBldRolloverEntry* rollEntry,
                                             const DeferredBldResource* deferredRes = nullptr,
                                             unsigned deferredResCount = 0u)
{
    const float prevProg = *(const float*)(b + BLD_PROGRESS_OFFSET);
    if (!isfinite(prevProg) || !isfinite(e.progress)) return false;

    float bx = 0.0f, by = 0.0f, bz = 0.0f;
    int16_t localCat = -2;
    const bool hasValidIdentity = TryReadValidSoftSyncBuildingIdentity(b, bx, by, bz, localCat);
    const bool anyFarmFieldCat =
        (e.category == kBldCatFarmField) || (hasValidIdentity && localCat == kBldCatFarmField);
    const bool isFarmField =
        hasValidIdentity && IsVerifiedFarmFieldRaw(e, resolvedListKind, localCat);

    // Never mix construction-phase staged materials (< 1.0f) with operational storage (>= 1.0f)
    // on ordinary buildings; $TYPE_FIELD (cat == 8) resides in both WORLD_BUILDINGS and
    // WORLD_CONSTRUCTIONS and drops +0x604 < 1.0f only during realistic demolition / groundworks.
    const bool localUnderConstruction = (prevProg < 1.0f);
    const bool hostUnderConstruction = (e.progress < 1.0f);
    if (!isFarmField && (localUnderConstruction != hostUnderConstruction)) return false;

    const float prevProd = anyFarmFieldCat ? 0.0f : *(const float*)(b + BLD_PRODUCED_OFFSET);
    const bool progChanged = (localUnderConstruction || isFarmField) &&
                             fabsf(prevProg - e.progress) > 1e-4f;
    const bool prodChanged = !anyFarmFieldCat && isfinite(e.produced) &&
                             (!isfinite(prevProd) || fabsf(prevProd - e.produced) > 1e-4f);
    if (progChanged) *(float*)(b + BLD_PROGRESS_OFFSET) = e.progress;
    if (!anyFarmFieldCat && isfinite(e.produced)) *(float*)(b + BLD_PRODUCED_OFFSET) = e.produced;

    bool fieldStageChanged = false;
    if (isFarmField && rollEntry) {
        (void)TryApplyFarmFieldCropStageLeafSeh(b, rollEntry, &fieldStageChanged);
    } else if (!anyFarmFieldCat && rollEntry) {
        if (isfinite(rollEntry->utilRatio) && rollEntry->utilRatio >= 0.0f) {
            *(float*)(b + BLD_UTILIZATION_RATIO_OFFSET) = rollEntry->utilRatio;
        }
        if (isfinite(rollEntry->prodTimer) && rollEntry->prodTimer >= 0.0f) {
            *(float*)(b + BLD_PRODUCED_TIMER_OFFSET) = rollEntry->prodTimer;
        }
    }

    bool storChanged = false;
    BYTE* sBeg = *(BYTE**)(b + BLD_STORAGE_OFFSET);
    BYTE* sEnd = *(BYTE**)(b + BLD_STORAGE_OFFSET + 8);
    if (sBeg && sEnd >= sBeg && (sEnd - sBeg) % BLD_STORAGE_SLOT_SIZE == 0) {
        size_t ns = (size_t)((sEnd - sBeg) / BLD_STORAGE_SLOT_SIZE);
        size_t syncSlots = e.slotCount < ns ? e.slotCount : ns;
        if (syncSlots > SOFT_SYNC_BLD_SLOTS_MAX) syncSlots = SOFT_SYNC_BLD_SLOTS_MAX;
        for (size_t s = 0; s < syncSlots; s++) {
            if (SyncBuildingStorageSlot(w, b, sBeg + s * BLD_STORAGE_SLOT_SIZE,
                                        e.slotEntryCount[s], e.resHash[s], e.amount[s],
                                        deferredRes, deferredResCount)) {
                storChanged = true;
            }
        }
    }
    if (progChanged || prodChanged || storChanged || fieldStageChanged) {
        g_vssDiag.bldUpdated++;
        MaybeLogSoftSyncBldHealSample(e, totalBld, prevProg, progChanged, prevProd, prodChanged, storChanged);
    }
    return true;
}

static bool ContainsBuildingPtr(BYTE* const* list, unsigned count, const BYTE* target)
{
    if (!list || count == 0u || !target) return false;
    for (unsigned i = 0; i < count; ++i) {
        if (list[i] == target) return true;
    }
    return false;
}

static bool ApplySoftSyncBuildings(BYTE* w, const BYTE* bldPtr, unsigned bldCount,
                                   const VehicleSoftSyncBldRolloverBatch* rollBatch,
                                   const DeferredBldResource* deferredRes = nullptr,
                                   unsigned deferredResCount = 0u,
                                   BYTE** outSyncedBlds = nullptr,
                                   unsigned* outSyncedCount = nullptr)
{
    if (outSyncedCount) *outSyncedCount = 0u;
    BYTE** beginBld = *(BYTE***)(w + WORLD_BUILDINGS_OFFSET);
    BYTE** endBld   = *(BYTE***)(w + WORLD_BUILDINGS_OFFSET + 8);
    size_t totalBld = (beginBld && endBld > beginBld) ? (size_t)(endBld - beginBld) : 0;
    if (totalBld > MAX_BUILDINGS_SCAN) totalBld = 0;

    BYTE** beginCon = *(BYTE***)(w + WORLD_CONSTRUCTIONS_OFFSET);
    BYTE** endCon   = *(BYTE***)(w + WORLD_CONSTRUCTIONS_OFFSET + 8);
    size_t totalCon = (beginCon && endCon > beginCon) ? (size_t)(endCon - beginCon) : 0;
    if (totalCon > MAX_BUILDINGS_SCAN) totalCon = 0;

    if (totalBld == 0 && totalCon == 0) return false;

    const VehicleSoftSyncBldEntry* entries = (const VehicleSoftSyncBldEntry*)(bldPtr + sizeof(unsigned) * 2);
    for (unsigned i = 0; i < bldCount; i++) {
        const VehicleSoftSyncBldEntry& e = entries[i];
        if (e.bldId < 0) continue;
        unsigned char resolvedListKind = e.reserved;
        BYTE* b = ResolveBuildingByIdentity(beginBld, totalBld, beginCon, totalCon, e,
                                            nullptr, &resolvedListKind);
        if (!b) continue;
        const bool hadDeferred = IsDeferredBldResource(deferredRes, deferredResCount, b, 0u, true);
        const VehicleSoftSyncBldRolloverEntry* rollEntry =
            (rollBatch && i < rollBatch->count) ? &rollBatch->entries[i] : nullptr;
        if (ApplySingleSoftSyncBuildingEntry(w, b, totalBld, e, resolvedListKind, rollEntry,
                                             deferredRes, deferredResCount) &&
            !hadDeferred &&
            outSyncedBlds && outSyncedCount && *outSyncedCount < SOFT_SYNC_BLD_BATCH_MAX) {
            outSyncedBlds[(*outSyncedCount)++] = b;
        }
    }
    return true;
}

static void ZeroVehicleCargoEntryIfNonZero(BYTE* entry)
{
    float* pAmt = (float*)(entry + CARGO_AMOUNT_OFFSET);
    if (fabsf(*pAmt) > 1e-4f) g_vssDiag.cargoUpdated++;
    *pAmt = 0.0f;
}

static size_t FindVehicleCargoEntryByHash(const BYTE* cBegin, size_t cn, unsigned resHash)
{
    if (!cBegin || !resHash || cn > kMaxLocalCargoEntries) return kMaxLocalCargoEntries;
    for (size_t j = 0; j < cn; ++j) {
        const char* resName = *reinterpret_cast<const char* const*>(cBegin + j * CARGO_ENTRY_SIZE);
        if (HashResourceName(resName) == resHash) return j;
    }
    return kMaxLocalCargoEntries;
}

static bool ShouldDeferSubThresholdDockedCargo(bool stoppedAtBld, bool exactCargo, float hostAmt, float diff)
{
    return !exactCargo && stoppedAtBld && hostAmt > 1e-4f && diff > 1e-4f && diff < 2.0f;
}

static long long QuantizeCargoAmount1e4(float v)
{
    if (!std::isfinite(v) || fabsf(v) <= 1e-4f) return 0LL;
    double scaled = static_cast<double>(v) * 10000.0;
    if (scaled > 9.0e15) scaled = 9.0e15;
    else if (scaled < -9.0e15) scaled = -9.0e15;
    return llround(scaled);
}

static void SyncVehicleCargo(const BYTE* w, BYTE* v, const VehicleSoftSyncEntry& e,
                             bool stoppedAtBld, bool forceExactCargo = false,
                             bool* outDeferredStoppedDiff = nullptr)
{
    if (outDeferredStoppedDiff) *outDeferredStoppedDiff = false;
    const bool exactCargo = ((e.flags & VSS_ENTRY_FLAG_EXACT_CARGO) != 0) || forceExactCargo;
    BYTE* slotVec = v + VEH_CARGO_OFFSET;
    BYTE* cBegin = *(BYTE**)slotVec;
    BYTE* cEnd = *(BYTE**)(slotVec + 8);
    BYTE* cCap = *(BYTE**)(slotVec + 16);
    if (cEnd < cBegin || (cBegin && (cEnd - cBegin) % CARGO_ENTRY_SIZE != 0)) return;
    size_t cn = cBegin ? (size_t)((cEnd - cBegin) / CARGO_ENTRY_SIZE) : 0;
    size_t capCount = (cBegin && cCap >= cEnd) ? (size_t)((cCap - cBegin) / CARGO_ENTRY_SIZE) : cn;
    size_t hostCount = (e.cargoCount <= SOFT_SYNC_VEH_CARGO_MAX) ? (size_t)e.cargoCount : SOFT_SYNC_VEH_CARGO_MAX;

    if (hostCount == 0) {
        if (cn > 0 && cBegin && cn <= kMaxLocalCargoEntries) {
            for (size_t j = 0; j < cn; j++) ZeroVehicleCargoEntryIfNonZero(cBegin + j * CARGO_ENTRY_SIZE);
        }
        return;
    }

    bool matched[kMaxLocalCargoEntries] = {};
    for (size_t k = 0; k < hostCount; k++) {
        unsigned resHash = e.cargoResHash[k];
        float amt = e.cargoAmount[k];
        if (!resHash || !std::isfinite(amt) || amt < 0.0f) continue;

        const size_t foundIdx = FindVehicleCargoEntryByHash(cBegin, cn, resHash);
        if (foundIdx < kMaxLocalCargoEntries && cBegin != nullptr) {
            matched[foundIdx] = true;
            BYTE* entry = cBegin + foundIdx * CARGO_ENTRY_SIZE;
            float prevAmt = *(float*)(entry + CARGO_AMOUNT_OFFSET);
            float diff = fabsf(prevAmt - amt);
            if (ShouldDeferSubThresholdDockedCargo(stoppedAtBld, exactCargo, amt, diff)) {
                if (outDeferredStoppedDiff) *outDeferredStoppedDiff = true;
                continue;
            }
            if (memcmp(&prevAmt, &amt, sizeof(float)) != 0) {
                *(float*)(entry + CARGO_AMOUNT_OFFSET) = amt;
                if (diff > 1e-4f || !std::isfinite(prevAmt) ||
                    QuantizeCargoAmount1e4(prevAmt) != QuantizeCargoAmount1e4(amt)) {
                    g_vssDiag.cargoUpdated++;
                }
            }
        } else if (amt > 1e-4f && cn < kMaxLocalCargoEntries) {
            bool added = false;
            size_t beforeCn = cn;
            SyncSingleSlotResource(w, slotVec, cBegin, cn, capCount, resHash, amt, added);
            if (added) {
                g_vssDiag.cargoUpdated++;
                if (beforeCn < kMaxLocalCargoEntries) matched[beforeCn] = true;
            }
        }
    }

    const bool zeroUnmatched = stoppedAtBld || exactCargo ||
                               (fabsf(e.speed) <= 1e-4f && IsVehicleCategoryRaw(v, 9));
    if (zeroUnmatched && cBegin && e.cargoCount <= SOFT_SYNC_VEH_CARGO_MAX &&
        cn <= kMaxLocalCargoEntries) {
        for (size_t j = 0; j < cn; j++) {
            if (!matched[j]) ZeroVehicleCargoEntryIfNonZero(cBegin + j * CARGO_ENTRY_SIZE);
        }
    }
}

static bool HasActiveEnginePath(const BYTE* v)
{
    if (!v) return false;
    if (*(const void* const*)(v + VEH_PARENT_PTR_OFFSET) != nullptr) return true;
    if (*(const void* const*)(v + VEH_LINK_PTR_OFFSET) != nullptr) return true;
    if (*(const void* const*)(v + VEH_BAY_TARGET_BLD_OFFSET) != nullptr) return true;
    if (*(const void* const*)(v + VEH_ASSIGNED_LINE_PTR_OFF) != nullptr) return true;
    if (*(const uintptr_t*)(v + kVehTaskNodesBeginOffset) != *(const uintptr_t*)(v + kVehTaskNodesEndOffset)) return true;
    if (*(const uintptr_t*)(v + VEH_WAYPOINTS_BEGIN_OFFSET) != *(const uintptr_t*)(v + VEH_WAYPOINTS_END_OFFSET)) return true;
    if (*(const void* const*)(v + VEH_RAIL_CUR_SEG_OFFSET) != nullptr) return true;
    return false;
}

static bool TryReadVehTypeCategoryLeafSeh(const BYTE* vehType, int32_t* outCat)
{
    if (!IsCanonicalAlignedPtrX64(vehType) || !outCat) return false;
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        *outCat = *reinterpret_cast<const int32_t*>(vehType + VEH_TYPE_CATEGORY_OFFSET);
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static bool IsRailSplinePositionManagedRaw(const BYTE* v)
{
    if (!v) return false;
    const void* curSeg = *reinterpret_cast<const void* const*>(v + VEH_RAIL_CUR_SEG_OFFSET);
    if (curSeg == nullptr) return false;
    const uint8_t roadMode = *reinterpret_cast<const uint8_t*>(v + VEH_IS_RAIL_FLAG_OFFSET);
    if (roadMode != 0u) return false;
    const BYTE* vehType = *reinterpret_cast<const BYTE* const*>(v + VEH_TYPE_PTR_OFFSET);
    int32_t cat = -1;
    if (!TryReadVehTypeCategoryLeafSeh(vehType, &cat)) return false;
    return (cat == 3 || cat == 4 || cat == 5);
}

bool VehicleSoftSync_IsRailSplinePositionManaged(const BYTE* v)
{
    if (!IsCanonicalAlignedPtrX64(v)) return false;
    bool res = false;
    DiagLog_BeginSafeSeh();
    __try {
        res = IsRailSplinePositionManagedRaw(v);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
        res = false;
    }
    DiagLog_EndSafeSeh();
    return res;
}

bool VehicleSoftSync_HasActiveEnginePathForTest(const BYTE* v)
{
    return HasActiveEnginePath(v);
}

static void ApplySingleVehicleTranslation(BYTE* v, float dx, float dy, float dz, bool smoothBlend)
{
    TranslateVehicleNodes(v, dx, dy, dz);
    HeldFrame_OnVehicleSoftSynced(v);
    if (smoothBlend) {
        HeldFrame_AddVehicleSmoothOffset(v, -dx, -dy, -dz);
    }
}

static void TranslateAttachedVehicleVector(BYTE* v, unsigned beginOff, unsigned endOff,
                                           float dx, float dy, float dz, bool smoothBlend)
{
    BYTE* const* cBegin = *(BYTE* const* const*)(v + beginOff);
    BYTE* const* cEnd = *(BYTE* const* const*)(v + endOff);
    if (!cBegin || cEnd <= cBegin || (cEnd - cBegin) > 16) return;
    const BYTE* w = g_exeBase ? (g_exeBase + WORLD_RVA) : nullptr;
    for (BYTE* const* it = cBegin; it < cEnd; ++it) {
        BYTE* child = *it;
        if (child && child != v && !IsVehicleInSpaceFlight(w, child)) {
            ApplySingleVehicleTranslation(child, dx, dy, dz, smoothBlend);
        }
    }
}

static void ApplyVehicleTranslationWithChildren(BYTE* v, float dx, float dy, float dz, bool smoothBlend)
{
    if (!v) return;
    ApplySingleVehicleTranslation(v, dx, dy, dz, smoothBlend);
    TranslateAttachedVehicleVector(v, VEH_CHILDREN_BEGIN_OFFSET, VEH_CHILDREN_END_OFFSET, dx, dy, dz, smoothBlend);
    TranslateAttachedVehicleVector(v, VEH_CARRIED_BEGIN_OFFSET, VEH_CARRIED_END_OFFSET, dx, dy, dz, smoothBlend);
}

void VehicleSoftSync_TranslateWithChildrenForTest(BYTE* v, float dx, float dy, float dz, bool smoothBlend)
{
    ApplyVehicleTranslationWithChildren(v, dx, dy, dz, smoothBlend);
}

struct RailSplineLeadGeom {
    uint8_t revDir;
    float curSpline;
    float segLen;
    float p0[3];
    float p1[3];
};

static bool ReadRailSplineLeadGeom(const BYTE* v, RailSplineLeadGeom& out)
{
    if (!v) return false;
    const BYTE* curSeg = *reinterpret_cast<const BYTE* const*>(v + VEH_RAIL_CUR_SEG_OFFSET);
    if (!IsCanonicalAlignedPtrX64(curSeg)) return false;
    out.revDir = *reinterpret_cast<const uint8_t*>(v + VEH_RAIL_SEG_DIR_OFFSET);
    out.curSpline = *reinterpret_cast<const float*>(v + VEH_RAIL_SPLINE_POS_OFFSET);

    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        out.segLen = *reinterpret_cast<const float*>(curSeg + RAIL_SEG_LENGTH_OFFSET);
        const BYTE* node0 = *reinterpret_cast<const BYTE* const*>(curSeg + RAIL_SEG_NODE0_OFFSET);
        const BYTE* node1 = *reinterpret_cast<const BYTE* const*>(curSeg + RAIL_SEG_NODE1_OFFSET);
        if (IsCanonicalAlignedPtrX64(node0) && IsCanonicalAlignedPtrX64(node1)) {
            memcpy(out.p0, node0 + 4, sizeof(out.p0));
            memcpy(out.p1, node1 + 4, sizeof(out.p1));
            ok = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static bool ComputeRailSplineBlendStep(const RailSplineLeadGeom& g, const float targetPos[3],
                                       float dx, float dy, float dz, float distSq,
                                       float& outNextSpline, float outDelta[3])
{
    if (!isfinite(g.segLen) || g.segLen <= 6.0f || !isfinite(g.curSpline) ||
        g.curSpline < 2.0f || g.curSpline > g.segLen - 2.0f) {
        return false;
    }
    if (!isfinite(g.p0[0]) || !isfinite(g.p0[1]) || !isfinite(g.p0[2]) ||
        !isfinite(g.p1[0]) || !isfinite(g.p1[1]) || !isfinite(g.p1[2]) ||
        !isfinite(targetPos[0]) || !isfinite(targetPos[1]) || !isfinite(targetPos[2])) {
        return false;
    }
    const float cx = (g.revDir == 0u) ? (g.p1[0] - g.p0[0]) : (g.p0[0] - g.p1[0]);
    const float cy = (g.revDir == 0u) ? (g.p1[1] - g.p0[1]) : (g.p0[1] - g.p1[1]);
    const float cz = (g.revDir == 0u) ? (g.p1[2] - g.p0[2]) : (g.p0[2] - g.p1[2]);
    const float chordLen = sqrtf(cx * cx + cy * cy + cz * cz);
    if (!isfinite(chordLen) || chordLen < 1.0f) return false;

    const float invLen = 1.0f / chordLen;
    const float tx = cx * invLen;
    const float ty = cy * invLen;
    const float tz = cz * invLen;

    const float rx = targetPos[0] - g.p0[0];
    const float ry = targetPos[1] - g.p0[1];
    const float rz = targetPos[2] - g.p0[2];
    const float rDotT = rx * tx + ry * ty + rz * tz;
    const float latX = rx - rDotT * tx;
    const float latY = ry - rDotT * ty;
    const float latZ = rz - rDotT * tz;
    const float latDistSq = latX * latX + latY * latY + latZ * latZ;
    const float crossX = ry * tz - rz * ty;
    const float crossY = rz * tx - rx * tz;
    const float crossZ = rx * ty - ry * tx;
    const float crossSq = crossX * crossX + crossY * crossY + crossZ * crossZ;
    if (!isfinite(latDistSq) || latDistSq > 225.0f || !isfinite(crossSq) || crossSq > 225.0f) {
        return false;
    }

    const float along = dx * tx + dy * ty + dz * tz;
    const float absAlong = fabsf(along);
    if (!isfinite(along) || absAlong < 0.04f || absAlong < 0.55f * sqrtf(distSq)) {
        return false;
    }

    float step = 0.5f * along;
    if (step < -8.0f) step = -8.0f;
    if (step > 8.0f) step = 8.0f;

    float nextSpline = g.curSpline + step;
    const float maxSpline = g.segLen - 1.5f;
    if (nextSpline < 1.5f) nextSpline = 1.5f;
    if (nextSpline > maxSpline) nextSpline = maxSpline;

    const float applied = nextSpline - g.curSpline;
    if (fabsf(applied) < 0.02f) return false;

    outNextSpline = nextSpline;
    outDelta[0] = tx * applied;
    outDelta[1] = ty * applied;
    outDelta[2] = tz * applied;
    return true;
}

static bool TryBlendRailSplineLeadVehicle(BYTE* v, const VehicleSoftSyncEntry& e,
                                          float dx, float dy, float dz, float distSq)
{
    if (!v || !(distSq > 2.5e-3f && distSq < 900.0f)) return false;
    RailSplineLeadGeom geom = {};
    if (!ReadRailSplineLeadGeom(v, geom)) return false;

    float nextSpline = 0.0f;
    float delta[3] = {};
    if (!ComputeRailSplineBlendStep(geom, e.pos, dx, dy, dz, distSq, nextSpline, delta)) {
        return false;
    }
    *(float*)(v + VEH_RAIL_SPLINE_POS_OFFSET) = nextSpline;
    ApplyVehicleTranslationWithChildren(v, delta[0], delta[1], delta[2], true);
    g_vssDiag.posBlended++;
    return true;
}

static void ApplyBoundedActivePathCatchup(BYTE* v, unsigned vehicleId, float dx, float dy, float dz, float distSq)
{
    if (!v || distSq < 2500.0f || distSq >= 250000.0f) return;
    float dist = sqrtf(distSq);
    if (!isfinite(dist) || dist <= 0.0f) return;
    float step = 0.5f * dist;
    if (step < 15.0f) step = 15.0f;
    if (step > 30.0f) step = 30.0f;
    float scale = step / dist;
    ApplyVehicleTranslationWithChildren(v, dx * scale, dy * scale, dz * scale, true);
    g_vssDiag.posBlended++;
    g_vssDiag.activePathCatchups++;
    const ULONGLONG now = GetTickCount64();
    if (g_catchupLogs < 8u || (now >= g_lastCatchupLogMs && (now - g_lastCatchupLogMs) >= 30000ULL)) {
        g_catchupLogs++;
        g_lastCatchupLogMs = now;
        if (H && H->log) {
            Logf("republicmp  SOFT_SYNC: active-path catch-up id=%u dist=%.1fm -> step=%.1fm (blended=%llu)",
                 vehicleId, (double)dist, (double)step, g_vssDiag.posBlended);
        }
    }
}

static void LogActivePathRoadResetSnap(unsigned vehicleId, float distSq)
{
    const float dist = sqrtf(distSq);
    if (!isfinite(dist) || dist <= 0.0f) return;
    const ULONGLONG now = GetTickCount64();
    if (g_catchupLogs < 8u || (now >= g_lastCatchupLogMs && (now - g_lastCatchupLogMs) >= 30000ULL)) {
        g_catchupLogs++;
        g_lastCatchupLogMs = now;
        if (H && H->log) {
            Logf("republicmp  SOFT_SYNC: active-path road reset+snap id=%u dist=%.1fm (snapped=%llu)",
                 vehicleId, (double)dist, g_vssDiag.posSnapped);
        }
    }
}

static const BYTE* FindWorldBuildingByIdLeafSeh(const BYTE* w, int bldId)
{
    if (!w || bldId < 0) return nullptr;
    const BYTE* found = nullptr;
    DiagLog_BeginSafeSeh();
    __try {
        const BYTE* const* beginBld = *reinterpret_cast<const BYTE* const* const*>(w + WORLD_BUILDINGS_OFFSET);
        const BYTE* const* endBld = *reinterpret_cast<const BYTE* const* const*>(w + WORLD_BUILDINGS_OFFSET + sizeof(uintptr_t));
        if (IsCanonicalAlignedPtrX64(beginBld) && endBld > beginBld) {
            size_t count = static_cast<size_t>(endBld - beginBld);
            if (count > MAX_BUILDINGS_SCAN) count = MAX_BUILDINGS_SCAN;
            for (size_t i = 0; i < count; ++i) {
                const BYTE* cand = beginBld[i];
                if (IsCanonicalAlignedPtrX64(cand) && *reinterpret_cast<const int*>(cand) == bldId) {
                    found = cand;
                    break;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
        found = nullptr;
    }
    DiagLog_EndSafeSeh();
    return found;
}

static void TryReadBuildingCoTimersLeafSeh(const BYTE* targetBld, float* outTimer, float* outCooldown)
{
    if (!IsCanonicalAlignedPtrX64(targetBld)) return;
    DiagLog_BeginSafeSeh();
    __try {
        *outTimer = *reinterpret_cast<const float*>(targetBld + BLD_CUSTOMS_TOURIST_TIMER_OFFSET);
        *outCooldown = *reinterpret_cast<const float*>(targetBld + BLD_CO_DISPATCH_COOLDOWN_OFFSET);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
    }
    DiagLog_EndSafeSeh();
}

static void LogSchedIdxMismatchWithWeatherAndCo(const BYTE* w, const BYTE* effBld,
                                                const VehicleSoftSyncEntry& e,
                                                int localSched, int localBldId)
{
    if (g_schedDiffLogs >= 20) return;
    g_schedDiffLogs++;
    float precip = 0.0f, temp = 0.0f, coTimer = -1.0f, coCooldown = -1.0f;
    int snowing = 0, sky = 0;
    if (w) {
        precip = *reinterpret_cast<const float*>(w + WORLD_WEATHER_PRECIP_OFFSET);
        temp = *reinterpret_cast<const float*>(w + WORLD_WEATHER_TEMP_OFFSET);
        snowing = *reinterpret_cast<const int*>(w + WORLD_WEATHER_SNOWING_OFFSET);
        sky = *reinterpret_cast<const int*>(w + WORLD_WEATHER_SKY_OFFSET);
    }
    const BYTE* targetBld = effBld ? effBld : FindWorldBuildingByIdLeafSeh(w, e.currentBldId);
    TryReadBuildingCoTimersLeafSeh(targetBld, &coTimer, &coCooldown);
    Logf("republicmp  SOFT_SYNC: schedIdx mismatch on veh=%u place=%d localSched=%d hostSched=%d localBld=%d hostBld=%d weather=(precip=%.3f temp=%.2f snow=%d sky=%d) co=(%.2f,%.2f)",
         e.vehicleId, e.place, localSched, e.scheduleIdx, localBldId, e.currentBldId,
         precip, temp, snowing, sky, coTimer, coCooldown);
}

static void AccumulatePostSyncDriftSq(const BYTE* v, const VehicleSoftSyncEntry& e,
                                      float& batchMaxPostDriftSq)
{
    const float* pos = (const float*)(v + VEH_POS_OFFSET);
    const float pdx = e.pos[0] - pos[0];
    const float pdy = e.pos[1] - pos[1];
    const float pdz = e.pos[2] - pos[2];
    const float postDistSq = pdx * pdx + pdy * pdy + pdz * pdz;
    if (isfinite(postDistSq) && postDistSq > batchMaxPostDriftSq && postDistSq < 1e6f) {
        batchMaxPostDriftSq = postDistSq;
    }
}

static bool ReadValidatedVecCount(const BYTE* obj, unsigned beginOff, size_t stride,
                                  int maxElems, int* outCount)
{
    *outCount = 0;
    const uintptr_t beg = *reinterpret_cast<const uintptr_t*>(obj + beginOff);
    const uintptr_t end = *reinterpret_cast<const uintptr_t*>(obj + beginOff + sizeof(uintptr_t));
    if (beg == 0 && end == 0) return true;
    if (!IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(beg)) ||
        !IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(end)) ||
        end < beg) {
        return false;
    }
    const size_t bytes = static_cast<size_t>(end - beg);
    if (stride == 0 || (bytes % stride) != 0) return false;
    const size_t count = bytes / stride;
    if (count > static_cast<size_t>(maxElems)) return false;
    *outCount = static_cast<int>(count);
    return true;
}

static int ReadValidatedVehicleStops(const BYTE* v, BYTE* const** outStopBlds, int* outStopBldCount)
{
    if (outStopBlds) *outStopBlds = nullptr;
    if (outStopBldCount) *outStopBldCount = 0;
    if (!v) return 0;

    int recCount = 0;
    int bldCount = 0;
    if (!ReadValidatedVecCount(v, VEH_STOPS_LIST_OFFSET, VEH_STOP_RECORD_STRIDE, 1024, &recCount)) return 0;
    if (!ReadValidatedVecCount(v, VEH_STOP_BLD_PTR_VEC_OFF, sizeof(BYTE*), 1024, &bldCount)) return 0;
    if (bldCount > 0) {
        BYTE* const* bldVec = *reinterpret_cast<BYTE* const* const*>(v + VEH_STOP_BLD_PTR_VEC_OFF);
        if (IsCanonicalAlignedPtrX64(bldVec)) {
            if (outStopBlds) *outStopBlds = bldVec;
            if (outStopBldCount) *outStopBldCount = bldCount;
        }
    }
    if (recCount > 0 && bldCount > 0) return (recCount < bldCount) ? recCount : bldCount;
    return (recCount > 0) ? recCount : bldCount;
}

static BYTE* ResolveTargetStopBldForHeal(BYTE* const* stopBlds, int stopBldCount, int schedIdx)
{
    if (!IsCanonicalAlignedPtrX64(stopBlds) || schedIdx < 0 || schedIdx >= stopBldCount) return nullptr;
    BYTE* resolved = nullptr;
    DiagLog_BeginSafeSeh();
    __try {
        BYTE* cand = stopBlds[schedIdx];
        if (IsCanonicalAlignedPtrX64(cand)) {
            // RoadVehicleStep (0x1406CEB20) maps *(v+0x610) to its first match in stopBlds (+0x680);
            // only write *(v+0x610) when schedIdx is that building's first occurrence.
            bool seenEarlier = false;
            for (int k = 0; k < schedIdx; ++k) {
                if (stopBlds[k] == cand) {
                    seenEarlier = true;
                    break;
                }
            }
            if (!seenEarlier) resolved = cand;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
        resolved = nullptr;
    }
    DiagLog_EndSafeSeh();
    return resolved;
}

static bool MatchesEngineRoutineSigOrStubRaw(const BYTE* fn, size_t sigOff,
                                             const unsigned char* sig, size_t sigLen)
{
    const TsmOriginalCodeApi* origApi = SafeMem_OriginalCodeApiSlot().load(std::memory_order_acquire);
    if (origApi && origApi->matchOriginalBytes &&
        origApi->matchOriginalBytes(fn + sigOff, sig, sigLen) != 0) {
        return true;
    }
    if (memcmp(fn + sigOff, sig, sigLen) == 0) return true;
    return fn[0] == 0xE9u ||
           (fn[0] == 0x48u && fn[1] == 0xB8u && fn[10] == 0xFFu && fn[11] == 0xE0u);
}

static bool TryCallEngineClearPathNodes(BYTE* v)
{
    if (!g_exeBase || !v) return false;
    static const unsigned char kClearPathPrologue[8] = {
        0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C
    };
    const BYTE* fn = g_exeBase + RVA_VEH_CLEAR_PATH_NODES;
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        if (MatchesEngineRoutineSigOrStubRaw(fn, 0u, kClearPathPrologue, sizeof(kClearPathPrologue))) {
            typedef void (__fastcall *VehClearPathNodesFn)(void*);
            reinterpret_cast<VehClearPathNodesFn>(const_cast<BYTE*>(fn))(v);
            ok = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static void ResetNonEmptyVecEnd(BYTE* v, unsigned beginOff, unsigned endOff)
{
    const uintptr_t beg = *reinterpret_cast<const uintptr_t*>(v + beginOff);
    const uintptr_t end = *reinterpret_cast<const uintptr_t*>(v + endOff);
    if (beg != 0u && end > beg) {
        *reinterpret_cast<uintptr_t*>(v + endOff) = beg;
    }
}

static void ScrubRoadSegmentFromVehicleOccVecLeafSeh(BYTE* v, const BYTE* seg)
{
    uintptr_t bounds[2] = {};
    if (!SafeMemcpyPod(bounds, v + VEH_ROAD_OCC_SEGS_BEGIN_OFF, sizeof(bounds))) return;
    const uintptr_t beg = bounds[0];
    const uintptr_t end = bounds[1];
    if (beg == 0u || end <= beg ||
        !IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(beg)) ||
        !IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(end)) ||
        ((end - beg) % sizeof(void*)) != 0u ||
        (end - beg) > 64u * sizeof(void*)) {
        return;
    }
    DiagLog_BeginSafeSeh();
    __try {
        BYTE** arrBeg = reinterpret_cast<BYTE**>(beg);
        BYTE** arrEnd = reinterpret_cast<BYTE**>(end);
        BYTE** dst = arrBeg;
        for (BYTE** src = arrBeg; src < arrEnd; ++src) {
            if (*src != seg) {
                if (dst != src) *dst = *src;
                ++dst;
            }
        }
        if (dst != arrEnd) {
            *reinterpret_cast<BYTE***>(v + VEH_ROAD_OCC_SEGS_END_OFF) = dst;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
    }
    DiagLog_EndSafeSeh();
}

static void DetachRoadVehicleActiveSegmentLeafSeh(BYTE* v)
{
    if (!IsCanonicalAlignedPtrX64(v)) return;
    BYTE* seg = nullptr;
    if (SafeReadPod(v + VEH_ACTIVE_NET_SEG_OFFSET, &seg) && IsCanonicalAlignedPtrX64(seg)) {
        void* cachedVeh = nullptr;
        if (SafeReadPod(seg + ROAD_SEG_CACHED_VEH_PTR_OFF, &cachedVeh) && cachedVeh == v) {
            void* nullVeh = nullptr;
            (void)SafeWritePod(seg + ROAD_SEG_CACHED_VEH_PTR_OFF, nullVeh);
        }
        ScrubRoadSegmentFromVehicleOccVecLeafSeh(v, seg);
    }
    void* nullSeg = nullptr;
    (void)SafeWritePod(v + VEH_ACTIVE_NET_SEG_OFFSET, nullSeg);
    (void)SafeWritePod(v + VEH_ROAD_SEG_ACCUM_OFFSET, 0.0f);
}

static void ClearVehiclePathStateAfterSchedHeal(BYTE* v)
{
    DetachRoadVehicleActiveSegmentLeafSeh(v);
    const uintptr_t v7B8 = *reinterpret_cast<const uintptr_t*>(v + kVehOccNodesBeginOffset);
    const uintptr_t v7C0 = *reinterpret_cast<const uintptr_t*>(v + kVehOccNodesEndOffset);
    if (v7B8 != 0u && v7C0 > v7B8) {
        if (!IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(v7B8)) ||
            !TryCallEngineClearPathNodes(v)) {
            *reinterpret_cast<uintptr_t*>(v + kVehOccNodesEndOffset) = v7B8;
        }
    }
    ResetNonEmptyVecEnd(v, kVehTaskNodesBeginOffset, kVehTaskNodesEndOffset);
    ResetNonEmptyVecEnd(v, kVehPathSegsBeginOffset, kVehPathSegsEndOffset);
    ResetNonEmptyVecEnd(v, VEH_WAYPOINTS_BEGIN_OFFSET, VEH_WAYPOINTS_END_OFFSET);
    ResetNonEmptyVecEnd(v, kVehWaypointsAuxBeginOffset, kVehWaypointsAuxEndOffset);
    // Zero +0x700 (pathNodeIdx) alongside +0x768 so RoadVehicleStep (0x1406D0A64..0x1406D0A79)
    // does not see stale pathNodeIdx >= -1 on empty +0x6A0 and immediately increment +0x698.
    *reinterpret_cast<int32_t*>(v + kVehPathNodeIdxOffset) = 0;
    *reinterpret_cast<int32_t*>(v + VEH_WAYPOINT_INDEX_OFFSET) = 0;
    *reinterpret_cast<uint8_t*>(v + VEH_CORNER_CUT_APPLIED_OFFSET) = 0u;
    *reinterpret_cast<float*>(v + VEH_CORNER_TURN_ANGLE_OFFSET) = 0.0f;
    *reinterpret_cast<uint8_t*>(v + VEH_REVERSE_NEEDED_FLAG_OFFSET) = 1u;
    *reinterpret_cast<float*>(v + kVehRepathTimerOffset) = -1.0f;
    *reinterpret_cast<uint8_t*>(v + kVehRepathFlagOffset) = 1u;
}

static void TryClearCorridorBldOwnerLeafSeh(BYTE* corridorBld, const void* vehPtr, const void* selfRef)
{
    if (!IsCanonicalAlignedPtrX64(corridorBld)) return;
    DiagLog_BeginSafeSeh();
    __try {
        // Match native RoadVehicleStep release (0x1406CEECD..0x1406CEEE4, 0x1406CF186..0x1406CF196):
        // clear *(corridorBld + 0xBB0) ONLY when owned by v or *(v + 0x390).
        void** lockSlot = reinterpret_cast<void**>(corridorBld + BLD_CORRIDOR_LOCK_VEH_OFFSET);
        const void* owner = *lockSlot;
        if (owner == vehPtr || (selfRef != nullptr && owner == selfRef)) {
            *lockSlot = nullptr;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
    }
    DiagLog_EndSafeSeh();
}

static bool ReleaseVehicleCorridorLockRaw(BYTE* v)
{
    BYTE* corridorBld = *reinterpret_cast<BYTE* const*>(v + VEH_CORRIDOR_LOCK_BLD_OFFSET);
    if (!corridorBld) return true;
    if (!IsCanonicalAlignedPtrX64(corridorBld)) return false;
    const void* selfRef = *reinterpret_cast<const void* const*>(v + kVehSelfRefPtrOffset);
    TryClearCorridorBldOwnerLeafSeh(corridorBld, v, selfRef);
    *reinterpret_cast<void**>(v + VEH_CORRIDOR_LOCK_BLD_OFFSET) = nullptr;
    return true;
}

static void ScrubVehicleFromSingleBldBaysRaw(BYTE* bld, const BYTE* v, int32_t baySlotHint)
{
    for (size_t s = 0; s < 32u; ++s) {
        BYTE** slotVeh = reinterpret_cast<BYTE**>(bld + BLD_BAY_VEH_BEGIN_OFFSET + s * sizeof(BYTE*));
        if (*slotVeh == v) {
            *slotVeh = nullptr;
            bld[BLD_BAY_STATE_BEGIN_OFFSET + s] = 0u;
        }
    }
    if (baySlotHint >= 0 && baySlotHint < 32) {
        const uintptr_t bBeg = *reinterpret_cast<const uintptr_t*>(bld + BLD_BAY_POINTS_BEGIN_OFFSET);
        const uintptr_t bEnd = *reinterpret_cast<const uintptr_t*>(bld + BLD_BAY_POINTS_END_OFFSET);
        if (bBeg != 0u && bEnd > bBeg && ((bEnd - bBeg) % BLD_BAY_POINT_STRIDE) == 0u) {
            const size_t bayCount = static_cast<size_t>((bEnd - bBeg) / BLD_BAY_POINT_STRIDE);
            if (static_cast<size_t>(baySlotHint) < bayCount && bayCount <= 32u) {
                BYTE* const* slotVeh = reinterpret_cast<BYTE* const*>(
                    bld + BLD_BAY_VEH_BEGIN_OFFSET + static_cast<size_t>(baySlotHint) * sizeof(BYTE*));
                if (*slotVeh == nullptr) {
                    bld[BLD_BAY_STATE_BEGIN_OFFSET + static_cast<size_t>(baySlotHint)] = 0u;
                }
            }
        }
    }
}

static void ScrubVehicleFromBldAndAttachedBaysLeafSeh(BYTE* bld, const BYTE* v, int32_t baySlotHint)
{
    if (!IsCanonicalAlignedPtrX64(bld) || !v) return;
    DiagLog_BeginSafeSeh();
    __try {
        ScrubVehicleFromSingleBldBaysRaw(bld, v, baySlotHint);
        BYTE* const* attBeg = *reinterpret_cast<BYTE* const* const*>(bld + BLD_ATTACHED_BEGIN_OFFSET);
        BYTE* const* attEnd = *reinterpret_cast<BYTE* const* const*>(bld + BLD_ATTACHED_END_OFFSET);
        if (IsCanonicalAlignedPtrX64(attBeg) && attEnd > attBeg && (attEnd - attBeg) <= 32) {
            for (BYTE* const* it = attBeg; it < attEnd; ++it) {
                BYTE* att = *it;
                if (IsCanonicalAlignedPtrX64(att)) {
                    ScrubVehicleFromSingleBldBaysRaw(att, v, -1);
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
    }
    DiagLog_EndSafeSeh();
}

static void TryReleaseVehicleParkingSlotOnBldLeafSeh(BYTE* bld, BYTE* v)
{
    if (!IsCanonicalAlignedPtrX64(bld) || !v) return;
    const int32_t lineSlot = *reinterpret_cast<const int32_t*>(v + VEH_LINE_SLOT_IDX_OFFSET);
    if (lineSlot < 0 || lineSlot >= 32) return;
    DiagLog_BeginSafeSeh();
    __try {
        const uintptr_t pBeg = *reinterpret_cast<const uintptr_t*>(bld + kBldParkingVecBeginOffset);
        const uintptr_t pEnd = *reinterpret_cast<const uintptr_t*>(bld + kBldParkingVecEndOffset);
        if (pBeg != 0u && pEnd > pBeg && ((pEnd - pBeg) % 0x20u) == 0u) {
            const size_t parkCount = static_cast<size_t>((pEnd - pBeg) / 0x20u);
            if (static_cast<size_t>(lineSlot) < parkCount && parkCount <= 32u) {
                bld[kBldParkingOccBeginOffset + static_cast<size_t>(lineSlot)] = 0u;
                *reinterpret_cast<int32_t*>(v + VEH_LINE_SLOT_IDX_OFFSET) = -1;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
    }
    DiagLog_EndSafeSeh();
}

static void ScrubParkedVehiclePtrFromBldVecLeafSeh(BYTE* bld, const BYTE* v)
{
    if (!IsCanonicalAlignedPtrX64(bld) || !v) return;
    DiagLog_BeginSafeSeh();
    __try {
        BYTE** pBeg = *reinterpret_cast<BYTE***>(bld + kBldParkedVehiclesBeginOffset);
        BYTE** pEnd = *reinterpret_cast<BYTE***>(bld + kBldParkedVehiclesEndOffset);
        if (IsCanonicalAlignedPtrX64(pBeg) && pEnd > pBeg && (pEnd - pBeg) <= 4096) {
            BYTE** dst = pBeg;
            for (BYTE** src = pBeg; src < pEnd; ++src) {
                if (*src != v) *dst++ = *src;
            }
            if (dst != pEnd) {
                *reinterpret_cast<BYTE***>(bld + kBldParkedVehiclesEndOffset) = dst;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
    }
    DiagLog_EndSafeSeh();
}

static void TryRegisterParkedVehicleOnBldIfCapacityLeafSeh(BYTE* bld, BYTE* v)
{
    if (!IsCanonicalAlignedPtrX64(bld) || !v) return;
    DiagLog_BeginSafeSeh();
    __try {
        BYTE** pBeg = *reinterpret_cast<BYTE***>(bld + kBldParkedVehiclesBeginOffset);
        BYTE** pEnd = *reinterpret_cast<BYTE***>(bld + kBldParkedVehiclesEndOffset);
        BYTE** pCap = *reinterpret_cast<BYTE***>(bld + kBldParkedVehiclesCapOffset);
        if (IsCanonicalAlignedPtrX64(pBeg) && pEnd >= pBeg && pCap > pEnd && (pCap - pBeg) <= 4096) {
            bool exists = false;
            for (BYTE** it = pBeg; it < pEnd; ++it) {
                if (*it == v) {
                    exists = true;
                    break;
                }
            }
            if (!exists) {
                *pEnd = v;
                *reinterpret_cast<BYTE***>(bld + kBldParkedVehiclesEndOffset) = pEnd + 1;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
    }
    DiagLog_EndSafeSeh();
}

static bool ReleaseVehicleBayAndCorridorReservationRaw(BYTE* v, bool clearCurStoppedBld)
{
    if (!v || !ReleaseVehicleCorridorLockRaw(v)) return false;
    BYTE* bayBld = *reinterpret_cast<BYTE* const*>(v + VEH_BAY_TARGET_BLD_OFFSET);
    BYTE* curBld = *reinterpret_cast<BYTE* const*>(v + VEH_CUR_BLD_OFFSET);
    BYTE* stopBld = *reinterpret_cast<BYTE* const*>(v + VEH_STOPPED_BLD_OFFSET);
    if (bayBld != nullptr && !IsCanonicalAlignedPtrX64(bayBld)) return false;
    if (clearCurStoppedBld &&
        ((curBld != nullptr && !IsCanonicalAlignedPtrX64(curBld)) ||
         (stopBld != nullptr && !IsCanonicalAlignedPtrX64(stopBld)))) {
        return false;
    }

    const void* selfRef = *reinterpret_cast<const void* const*>(v + kVehSelfRefPtrOffset);
    const int32_t baySlotHint = *reinterpret_cast<const int32_t*>(v + VEH_BAY_SLOT_IDX_OFFSET);
    if (bayBld) {
        TryClearCorridorBldOwnerLeafSeh(bayBld, v, selfRef);
        ScrubVehicleFromBldAndAttachedBaysLeafSeh(bayBld, v, baySlotHint);
        TryReleaseVehicleParkingSlotOnBldLeafSeh(bayBld, v);
    }
    if (clearCurStoppedBld) {
        if (curBld) {
            if (curBld != bayBld) {
                TryClearCorridorBldOwnerLeafSeh(curBld, v, selfRef);
                ScrubVehicleFromBldAndAttachedBaysLeafSeh(curBld, v, -1);
                TryReleaseVehicleParkingSlotOnBldLeafSeh(curBld, v);
            }
            ScrubParkedVehiclePtrFromBldVecLeafSeh(curBld, v);
        }
        if (stopBld && stopBld != curBld) {
            ScrubParkedVehiclePtrFromBldVecLeafSeh(stopBld, v);
        }
        *reinterpret_cast<BYTE**>(v + VEH_CUR_BLD_OFFSET) = nullptr;
        *reinterpret_cast<BYTE**>(v + VEH_STOPPED_BLD_OFFSET) = nullptr;
    }
    *reinterpret_cast<BYTE**>(v + VEH_BAY_TARGET_BLD_OFFSET) = nullptr;
    *reinterpret_cast<BYTE**>(v + kVehApproachAuxBldOffset) = nullptr;
    *reinterpret_cast<int32_t*>(v + VEH_BAY_SLOT_IDX_OFFSET) = -1;
    *reinterpret_cast<uint8_t*>(v + VEH_BAY_WAITING_FLAG_OFFSET) = 0u;
    *reinterpret_cast<uint8_t*>(v + VEH_BAY_ARRIVED_FLAG_OFFSET) = 0u;
    *reinterpret_cast<float*>(v + VEH_WAIT_TIMER_OFFSET) = 0.0f;
    return true;
}

static bool IsReadableBayBuildingPtr(const void* ptr)
{
    if (!IsCanonicalAlignedPtrX64(ptr)) return false;
    const BYTE* b = reinterpret_cast<const BYTE*>(ptr);
    int headId = 0;
    uint8_t collapseFlag = 0u;
    return SafeReadPod(reinterpret_cast<const int*>(b), &headId) &&
           SafeReadPod(b + BLD_COLLAPSE_ACTIVE_OFFSET, &collapseFlag);
}

static bool IsReadableRoadSegmentPtr(const void* ptr)
{
    if (!IsCanonicalAlignedPtrX64(ptr)) return false;
    const BYTE* seg = reinterpret_cast<const BYTE*>(ptr);
    const void* cachedVeh = nullptr;
    return SafeReadPod(seg + ROAD_SEG_CACHED_VEH_PTR_OFF, &cachedVeh);
}

static bool TryClassifyVehicleRoadMode(const BYTE* v, bool* outIsRoad)
{
    if (!v || !outIsRoad) return false;
    const uint8_t roadMode = *reinterpret_cast<const uint8_t*>(v + VEH_IS_RAIL_FLAG_OFFSET);
    const void* activeSeg = *reinterpret_cast<const void* const*>(v + VEH_ACTIVE_NET_SEG_OFFSET);
    const BYTE* vehType = *reinterpret_cast<const BYTE* const*>(v + VEH_TYPE_PTR_OFFSET);
    if (vehType == nullptr) {
        *outIsRoad = (roadMode != 0u || activeSeg == nullptr);
        return true;
    }
    int32_t cat = -1;
    if (!TryReadVehTypeCategoryLeafSeh(vehType, &cat)) return false;
    *outIsRoad = (cat == 1 || cat == 2 || roadMode != 0u);
    return true;
}

static bool IsVehicleSafeAndRoadModeForSchedHeal(const BYTE* v, bool allowRoadCorridorRelease,
                                                 bool* outIsRoadDispatch)
{
    *outIsRoadDispatch = true;
    if (*reinterpret_cast<const int32_t*>(v + VEH_HELI_FLIGHT_STATE_OFF) != 0) return false;

    bool isRoad = true;
    if (!TryClassifyVehicleRoadMode(v, &isRoad)) return false;

    const void* activeSeg = *reinterpret_cast<const void* const*>(v + VEH_ACTIVE_NET_SEG_OFFSET);
    if (activeSeg != nullptr && (!isRoad || !IsReadableRoadSegmentPtr(activeSeg))) {
        return false;
    }

    const void* corridorBld = *reinterpret_cast<const void* const*>(v + VEH_CORRIDOR_LOCK_BLD_OFFSET);
    if (corridorBld != nullptr &&
        (!allowRoadCorridorRelease || !isRoad || !IsReadableBayBuildingPtr(corridorBld))) {
        return false;
    }
    const void* bayBld = *reinterpret_cast<const void* const*>(v + VEH_BAY_TARGET_BLD_OFFSET);
    if (bayBld != nullptr &&
        (!allowRoadCorridorRelease || !isRoad || !IsReadableBayBuildingPtr(bayBld))) {
        return false;
    }
    *outIsRoadDispatch = isRoad;
    return true;
}

static bool IsVehicleActivelyBayDockedRaw(const BYTE* v, bool stoppedAtBld)
{
    if (!v) return false;
    const void* bayBld = *reinterpret_cast<const void* const*>(v + VEH_BAY_TARGET_BLD_OFFSET);
    if (bayBld == nullptr) return false;
    if (stoppedAtBld || !IsReadableBayBuildingPtr(bayBld)) return true;
    bool isRoad = false;
    if (!IsVehicleSafeAndRoadModeForSchedHeal(v, true, &isRoad) || !isRoad) return true;
    const void* vehType = *reinterpret_cast<const void* const*>(v + VEH_TYPE_PTR_OFFSET);
    const uint8_t roadMode = *reinterpret_cast<const uint8_t*>(v + VEH_IS_RAIL_FLAG_OFFSET);
    if (vehType == nullptr && roadMode == 0u && ReadValidatedVehicleStops(v) <= 0) {
        return true;
    }
    // RoadVehicleStep (0x1406D166C) reserves +0x528 (bayTargetBld) as soon as a truck starts driving
    // hundreds of meters away; while in transit (!stoppedAtBld), treat it as bay-docked ONLY once
    // arrived (+0xD59) or waiting (+0xD58) at the building bay.
    return *reinterpret_cast<const uint8_t*>(v + VEH_BAY_WAITING_FLAG_OFFSET) != 0u ||
           *reinterpret_cast<const uint8_t*>(v + VEH_BAY_ARRIVED_FLAG_OFFSET) != 0u;
}

bool VehicleSoftSync_IsVehicleActivelyBayDockedForTest(const BYTE* v, bool stoppedAtBld)
{
    if (!IsCanonicalAlignedPtrX64(v)) return false;
    bool res = false;
    DiagLog_BeginSafeSeh();
    __try {
        res = IsVehicleActivelyBayDockedRaw(v, stoppedAtBld);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
        res = false;
    }
    DiagLog_EndSafeSeh();
    return res;
}

static bool IsRoadVehicleEligibleForActivePathReset(const BYTE* v)
{
    bool isRoad = false;
    if (!IsVehicleSafeAndRoadModeForSchedHeal(v, true, &isRoad) || !isRoad) return false;
    const void* vehType = *reinterpret_cast<const void* const*>(v + VEH_TYPE_PTR_OFFSET);
    const uint8_t roadMode = *reinterpret_cast<const uint8_t*>(v + VEH_IS_RAIL_FLAG_OFFSET);
    const uintptr_t wpBeg = *reinterpret_cast<const uintptr_t*>(v + VEH_WAYPOINTS_BEGIN_OFFSET);
    const uintptr_t wpEnd = *reinterpret_cast<const uintptr_t*>(v + VEH_WAYPOINTS_END_OFFSET);
    const void* bayBld = *reinterpret_cast<const void* const*>(v + VEH_BAY_TARGET_BLD_OFFSET);
    return vehType != nullptr || roadMode != 0u || wpBeg != wpEnd || bayBld != nullptr;
}

static bool IsVehicleSafeForLandedIdleScheduleHeal(const BYTE* v)
{
    static_assert(VEH_ACTIVE_NET_SEG_OFFSET == VEH_RAIL_CUR_SEG_OFFSET,
                  "Road/rail active network segment pointer shares +0x0798 on VEHICLE");
    if (!v) return false;
    if (*reinterpret_cast<const int32_t*>(v + VEH_HELI_FLIGHT_STATE_OFF) != 0) return false;
    if (*reinterpret_cast<const void* const*>(v + VEH_ACTIVE_NET_SEG_OFFSET) != nullptr) return false;
    if (*reinterpret_cast<const void* const*>(v + VEH_CORRIDOR_LOCK_BLD_OFFSET) != nullptr) return false;
    if (*reinterpret_cast<const void* const*>(v + VEH_BAY_TARGET_BLD_OFFSET) != nullptr) return false;
    return IsVehicleCategoryRaw(v, kVehCatHelicopter);
}

static bool TryHealEmptyScheduleIdx(BYTE* v, int localSched, int hostSchedIdx,
                                    bool isChild, bool isDocked, bool stoppedAtBld,
                                    bool sameParkedBld = false)
{
    if (!v || localSched < -1 || localSched > 2 || hostSchedIdx < -1 || hostSchedIdx > 2) return false;
    if (*reinterpret_cast<const void* const*>(v + VEH_ASSIGNED_LINE_PTR_OFF) != nullptr) return false;

    const uintptr_t recB = *reinterpret_cast<const uintptr_t*>(v + VEH_STOPS_LIST_OFFSET);
    const uintptr_t recE = *reinterpret_cast<const uintptr_t*>(v + VEH_STOPS_LIST_OFFSET + 8u);
    const uintptr_t bldB = *reinterpret_cast<const uintptr_t*>(v + VEH_STOP_BLD_PTR_VEC_OFF);
    const uintptr_t bldE = *reinterpret_cast<const uintptr_t*>(v + VEH_STOP_BLD_PTR_VEC_OFF + 8u);
    if (recB != recE || bldB != bldE) return false;

    if (isChild) {
        if ((localSched != -1 && localSched != 0) || (hostSchedIdx != -1 && hostSchedIdx != 0)) {
            return false;
        }
        *(int*)(v + VEH_SCHED_IDX_OFFSET) = hostSchedIdx;
        return true;
    }
    const bool safeLandedHeli = IsVehicleSafeForLandedIdleScheduleHeal(v);
    if (isDocked || (stoppedAtBld && !(sameParkedBld && safeLandedHeli))) return false;
    if (*reinterpret_cast<const void* const*>(v + VEH_TARGET_STOP_BLD_OFF) != nullptr) return false;
    if (*reinterpret_cast<const void* const*>(v + VEH_CORRIDOR_LOCK_BLD_OFFSET) != nullptr) return false;
    if (*reinterpret_cast<const int32_t*>(v + VEH_HELI_FLIGHT_STATE_OFF) != 0) return false;

    bool isRoad = false;
    if (!TryClassifyVehicleRoadMode(v, &isRoad)) return false;
    if (!isRoad && !safeLandedHeli) return false;
    const void* activeSeg = *reinterpret_cast<const void* const*>(v + VEH_ACTIVE_NET_SEG_OFFSET);
    if (activeSeg != nullptr &&
        (localSched < 0 || hostSchedIdx < 0 || !IsReadableRoadSegmentPtr(activeSeg))) {
        return false;
    }

    const bool taskVecEmpty =
        (*reinterpret_cast<const uintptr_t*>(v + kVehTaskNodesBeginOffset) ==
         *reinterpret_cast<const uintptr_t*>(v + kVehTaskNodesEndOffset));
    // Office/task vehicles (0x1401CDD64) use schedIdx 0..2 with empty stops (+0x680 == +0x688);
    // when +0x6A0 is empty, 0..2 <-> 0..2 converges safely even if off-road +0x738 has a tree target,
    // whereas transitions involving -1 require full !HasActiveEnginePath(v) (0x1406F4DCA cmp > -1).
    if (localSched >= 0 && hostSchedIdx >= 0) {
        if (!taskVecEmpty) return false;
    } else if (HasActiveEnginePath(v)) {
        return false;
    }

    *(int*)(v + VEH_SCHED_IDX_OFFSET) = hostSchedIdx;
    return true;
}

static bool TryHealVehicleScheduleIdx(BYTE* v, int hostSchedIdx, bool allowRoadCorridorRelease)
{
    if (!v || hostSchedIdx < 0) return false;
    bool isRoadDispatch = true;
    if (!IsVehicleSafeAndRoadModeForSchedHeal(v, allowRoadCorridorRelease, &isRoadDispatch)) return false;

    BYTE* const* stopBlds = nullptr;
    int stopBldCount = 0;
    const int stopCount = ReadValidatedVehicleStops(v, &stopBlds, &stopBldCount);
    if (stopCount <= 0 || hostSchedIdx >= stopCount) return false;

    BYTE* target = ResolveTargetStopBldForHeal(stopBlds, stopBldCount, hostSchedIdx);
    if (!isRoadDispatch && target == nullptr) return false;
    if (isRoadDispatch) {
        const bool released = allowRoadCorridorRelease
            ? ReleaseVehicleBayAndCorridorReservationRaw(v, false)
            : ReleaseVehicleCorridorLockRaw(v);
        if (!released) return false;
    }

    *(int*)(v + VEH_SCHED_IDX_OFFSET) = hostSchedIdx;
    *(BYTE**)(v + VEH_TARGET_STOP_BLD_OFF) = target;
    if (isRoadDispatch) {
        // Unconditionally clear latched previous-stop building (+0x5E8): at 0x1406D15C8..0x1406D15EF,
        // non-null +0x5E8 overrides bayTargetBld (+0x528) regardless of whether target == nullptr.
        *(BYTE**)(v + kVehPrevStopBldOffset) = nullptr;
        ClearVehiclePathStateAfterSchedHeal(v);
    } else {
        *(float*)(v + kVehRepathTimerOffset) = -1.0f;
        *(uint8_t*)(v + kVehRepathFlagOffset) = 1u;
    }
    return true;
}

static bool ContainsSyncedBuildingPtr(BYTE* const* syncedBlds, unsigned syncedBldCount, const BYTE* target)
{
    return ContainsBuildingPtr(syncedBlds, syncedBldCount, target);
}

static void ComputeParkedBldMatchRaw(const BYTE* v, const VehicleSoftSyncEntry& e,
                                     BYTE** outEffBld, bool* outLocalHasBld,
                                     bool* outHostHasBld, bool* outSameParkedBld)
{
    BYTE* effBld = VehicleSoftSync_ResolveEffectiveBld(v);
    float localBldX = 0.0f;
    float localBldZ = 0.0f;
    const bool localHasBld = TryReadParkedBuildingPosRaw(effBld, localBldX, localBldZ);
    const bool hostHasBld = (e.currentBldId >= 0) &&
                            isfinite(e.currentBldPosX) && isfinite(e.currentBldPosZ);
    const bool sameParkedBld = (localHasBld == hostHasBld) &&
                               (!hostHasBld || (fabsf(localBldX - e.currentBldPosX) <= 0.5f &&
                                                fabsf(localBldZ - e.currentBldPosZ) <= 0.5f));
    *outEffBld = effBld;
    *outLocalHasBld = localHasBld;
    *outHostHasBld = hostHasBld;
    *outSameParkedBld = sameParkedBld;
}

static void AppendUniqueDeferredBldRes(DeferredBldResource* list, unsigned* count, unsigned cap,
                                       BYTE* bld, unsigned resHash)
{
    if (!list || !count || !bld || !resHash || *count >= cap) return;
    if (!IsDeferredBldResource(list, *count, bld, resHash)) {
        list[*count].bld = bld;
        list[*count].resHash = resHash;
        (*count)++;
    }
}

static void CollectSubThresholdDockedCargoResRaw(const BYTE* v, const VehicleSoftSyncEntry& e,
                                                 bool stoppedAtBld, BYTE* atomicRefBld,
                                                 DeferredBldResource* outList, unsigned* outCount, unsigned cap)
{
    const bool exactCargo = (e.flags & VSS_ENTRY_FLAG_EXACT_CARGO) != 0u;
    if (!v || !stoppedAtBld || !atomicRefBld || exactCargo || e.cargoCount == 0u) return;
    const BYTE* slotVec = v + VEH_CARGO_OFFSET;
    BYTE* cBegin = *reinterpret_cast<BYTE* const*>(slotVec);
    BYTE* cEnd = *reinterpret_cast<BYTE* const*>(slotVec + 8);
    if (!cBegin || cEnd < cBegin || ((cEnd - cBegin) % CARGO_ENTRY_SIZE) != 0) return;
    const size_t cn = static_cast<size_t>((cEnd - cBegin) / CARGO_ENTRY_SIZE);
    const size_t hostCount = (e.cargoCount <= SOFT_SYNC_VEH_CARGO_MAX) ? static_cast<size_t>(e.cargoCount)
                                                                       : SOFT_SYNC_VEH_CARGO_MAX;
    for (size_t k = 0; k < hostCount; ++k) {
        const unsigned resHash = e.cargoResHash[k];
        const float amt = e.cargoAmount[k];
        if (!resHash || !isfinite(amt) || amt <= 1e-4f) continue;
        const size_t foundIdx = FindVehicleCargoEntryByHash(cBegin, cn, resHash);
        if (foundIdx < kMaxLocalCargoEntries) {
            const float prevAmt = *reinterpret_cast<const float*>(cBegin + foundIdx * CARGO_ENTRY_SIZE + CARGO_AMOUNT_OFFSET);
            const float diff = fabsf(prevAmt - amt);
            if (ShouldDeferSubThresholdDockedCargo(stoppedAtBld, exactCargo, amt, diff)) {
                AppendUniqueDeferredBldRes(outList, outCount, cap, atomicRefBld, resHash);
            }
        }
    }
}

static void AppendUniqueBuildingPtr(BYTE** list, unsigned* count, unsigned cap, BYTE* b)
{
    if (!list || !count || !b || *count >= cap) return;
    if (!ContainsBuildingPtr(list, *count, b)) {
        list[(*count)++] = b;
    }
}

static void CollectDeferredDockedStorageResourcesRaw(const BYTE* w, const VehicleSoftSyncMsg* msg,
                                                     BYTE* const* beginVeh, size_t totalVeh,
                                                     bool& missVehBuilt,
                                                     DeferredBldResource* outDeferredRes, unsigned* outDeferredCount,
                                                     BYTE** outForceReadyBlds, unsigned* outForceReadyCount)
{
    *outDeferredCount = 0u;
    *outForceReadyCount = 0u;
    if (!w || !msg || msg->count == 0u || !beginVeh || totalVeh == 0u) return;

    DeferredBldResource candDeferred[kMaxDeferredBldResources] = {};
    unsigned candCount = 0u;
    for (unsigned i = 0; i < msg->count; ++i) {
        const VehicleSoftSyncEntry& e = msg->entries[i];
        if (e.vehicleId == 0xFFFFFFFFu) continue;
        BYTE* v = FindIdWithHint(const_cast<BYTE**>(beginVeh), totalVeh, e.place, e.vehicleId,
                                 VEH_ID_OFFSET, g_vehMissTable, missVehBuilt);
        if (!v || IsVehicleInSpaceFlightRaw(w, v)) continue;

        BYTE* effBld = nullptr;
        bool localHasBld = false, hostHasBld = false, sameParkedBld = false;
        ComputeParkedBldMatchRaw(v, e, &effBld, &localHasBld, &hostHasBld, &sameParkedBld);
        const bool stoppedAtBld = (localHasBld || hostHasBld);
        const bool isDocked = IsVehicleActivelyBayDockedRaw(v, stoppedAtBld);
        BYTE* bayTargetBld = *reinterpret_cast<BYTE* const*>(v + VEH_BAY_TARGET_BLD_OFFSET);
        BYTE* atomicRefBld = effBld ? effBld : (isDocked ? bayTargetBld : nullptr);
        if (!sameParkedBld || !atomicRefBld) continue;
        if (!stoppedAtBld && !isDocked) continue;

        if (PeekDockedMismatchStreakTicks(e.vehicleId) > kDockedMismatchForceTicks) {
            AppendUniqueBuildingPtr(outForceReadyBlds, outForceReadyCount, SOFT_SYNC_BATCH_MAX, atomicRefBld);
        } else if (stoppedAtBld) {
            CollectSubThresholdDockedCargoResRaw(v, e, stoppedAtBld, atomicRefBld,
                                                 candDeferred, &candCount, kMaxDeferredBldResources);
        }
    }
    for (unsigned i = 0; i < candCount; ++i) {
        if (!ContainsBuildingPtr(outForceReadyBlds, *outForceReadyCount, candDeferred[i].bld)) {
            AppendUniqueDeferredBldRes(outDeferredRes, outDeferredCount, kMaxDeferredBldResources,
                                       candDeferred[i].bld, candDeferred[i].resHash);
        }
    }
}

static bool SyncSingleVehiclePosition(BYTE* v, const VehicleSoftSyncEntry& e,
                                      bool localHasBld, bool hostHasBld, bool sameParkedBld,
                                      bool isChild, bool isDocked,
                                      float& batchMaxDriftSq, float& batchMaxPostDriftSq)
{
    const float* pos = (const float*)(v + VEH_POS_OFFSET);
    const float dx = e.pos[0] - pos[0];
    const float dy = e.pos[1] - pos[1];
    const float dz = e.pos[2] - pos[2];
    const float distSq = dx * dx + dy * dy + dz * dz;
    if (!isfinite(distSq)) return false;
    if (distSq > batchMaxDriftSq && distSq < 1e6f) batchMaxDriftSq = distSq;

    const bool isHeliInFlight = (*reinterpret_cast<const int32_t*>(v + VEH_HELI_FLIGHT_STATE_OFF) != 0);
    const bool schedMatches = (*reinterpret_cast<const int*>(v + VEH_SCHED_IDX_OFFSET) == e.scheduleIdx);
    if (isHeliInFlight && !schedMatches) {
        AccumulatePostSyncDriftSq(v, e, batchMaxPostDriftSq);
        return false;
    }

    bool changed = false;
    if (hostHasBld && sameParkedBld) {
        if (distSq > 1e-4f && distSq < 400.0f && !isChild && !isDocked) {
            ApplyVehicleTranslationWithChildren(v, dx, dy, dz, false);
            g_vssDiag.posSnapped++;
            changed = true;
        }
        AccumulatePostSyncDriftSq(v, e, batchMaxPostDriftSq);
        return changed;
    }
    if (!hostHasBld && !localHasBld && !isChild && !isDocked) {
        if (IsRailSplinePositionManagedRaw(v)) {
            changed = TryBlendRailSplineLeadVehicle(v, e, dx, dy, dz, distSq);
        } else if (distSq > 1e-4f && distSq < 2500.0f) {
            ApplyVehicleTranslationWithChildren(v, dx, dy, dz, true);
            g_vssDiag.posBlended++;
            changed = true;
        } else if (distSq >= 2500.0f) {
            if (!HasActiveEnginePath(v)) {
                ApplyVehicleTranslationWithChildren(v, dx, dy, dz, false);
                g_vssDiag.posSnapped++;
                changed = true;
            } else if (IsRoadVehicleEligibleForActivePathReset(v)) {
                (void)ReleaseVehicleBayAndCorridorReservationRaw(v, false);
                ClearVehiclePathStateAfterSchedHeal(v);
                ApplyVehicleTranslationWithChildren(v, dx, dy, dz, false);
                g_vssDiag.posSnapped++;
                LogActivePathRoadResetSnap(e.vehicleId, distSq);
                changed = true;
            } else if (distSq < 250000.0f) {
                ApplyBoundedActivePathCatchup(v, e.vehicleId, dx, dy, dz, distSq);
                changed = true;
            }
        }
    }
    AccumulatePostSyncDriftSq(v, e, batchMaxPostDriftSq);
    return changed;
}

static bool HasZeroCargoHalfSubVectorsRaw(const BYTE* half)
{
    static const unsigned kHalfSubVecOffsets[7] = { 0x08u, 0x38u, 0x50u, 0x68u, 0x80u, 0x98u, 0xB0u };
    for (unsigned off : kHalfSubVecOffsets) {
        if (*reinterpret_cast<const uintptr_t*>(half + off) != 0u) return false;
    }
    return true;
}

static bool TryClearVehicleDynamicStopsLeakFreeRaw(BYTE* v)
{
    if (!v) return false;
    int recCount = 0;
    int bldCount = 0;
    if (!ReadValidatedVecCount(v, VEH_STOPS_LIST_OFFSET, VEH_STOP_RECORD_STRIDE, 1024, &recCount) ||
        !ReadValidatedVecCount(v, VEH_STOP_BLD_PTR_VEC_OFF, sizeof(BYTE*), 1024, &bldCount)) {
        return false;
    }
    if (recCount > 0) {
        static const unsigned char kCargoHalfDtorBody[12] = {
            0x48, 0x8B, 0x89, 0xB0, 0x00, 0x00, 0x00, 0x48, 0x85, 0xC9, 0x74, 0x2C
        };
        BYTE* recBeg = *reinterpret_cast<BYTE* const*>(v + VEH_STOPS_LIST_OFFSET);
        typedef void (__fastcall *CargoHalfDtorFn)(void*);
        CargoHalfDtorFn dtorFn = nullptr;
        if (g_exeBase != nullptr &&
            MatchesEngineRoutineSigOrStubRaw(g_exeBase + CARGO_HALF_DTOR_RVA, 0x0Fu,
                                             kCargoHalfDtorBody, sizeof(kCargoHalfDtorBody))) {
            dtorFn = reinterpret_cast<CargoHalfDtorFn>(g_exeBase + CARGO_HALF_DTOR_RVA);
        }
        if (dtorFn != nullptr) {
            for (int i = 0; i < recCount; ++i) {
                BYTE* rec = recBeg + static_cast<size_t>(i) * VEH_STOP_RECORD_STRIDE;
                dtorFn(rec + 0xC8u);
                dtorFn(rec);
            }
        } else {
            for (int i = 0; i < recCount; ++i) {
                const BYTE* rec = recBeg + static_cast<size_t>(i) * VEH_STOP_RECORD_STRIDE;
                if (!HasZeroCargoHalfSubVectorsRaw(rec) ||
                    !HasZeroCargoHalfSubVectorsRaw(rec + 0xC8u)) {
                    return false;
                }
            }
        }
        *reinterpret_cast<BYTE**>(v + VEH_STOPS_LIST_OFFSET + sizeof(uintptr_t)) = recBeg;
    }
    if (bldCount > 0) {
        BYTE* bldBeg = *reinterpret_cast<BYTE* const*>(v + VEH_STOP_BLD_PTR_VEC_OFF);
        *reinterpret_cast<BYTE**>(v + VEH_STOP_BLD_PTR_VEC_OFF + sizeof(uintptr_t)) = bldBeg;
    }
    return true;
}

static bool IsCoVehicleIdleAtHomeMismatchRaw(const BYTE* v, const VehicleSoftSyncEntry& e,
                                             bool isChild, bool hostHasBld, BYTE** outHomeCo)
{
    *outHomeCo = nullptr;
    if (isChild || !hostHasBld || fabsf(e.speed) > 1e-4f) return false;
    if (*reinterpret_cast<const void* const*>(v + VEH_ASSIGNED_LINE_PTR_OFF) != nullptr) return false;
    if (*reinterpret_cast<const uint8_t*>(v + VEH_CUSTOM_LINE_FLAG_OFF) != 0u) return false;
    if (ReadValidatedVehicleStops(v) <= 0) return false;

    const bool hostStopsEmpty = ((e.flags & VSS_ENTRY_FLAG_HAS_STOP_COUNT) != 0u)
        ? ((e.flags & VSS_ENTRY_FLAG_EMPTY_STOPS) != 0u)
        : (e.scheduleIdx < 0);
    if (!hostStopsEmpty) return false;

    bool isRoad = false;
    const bool safeRoad = IsVehicleSafeAndRoadModeForSchedHeal(v, true, &isRoad) && isRoad;
    if (!safeRoad && !IsVehicleSafeForLandedIdleScheduleHeal(v)) return false;

    BYTE* homeCo = *reinterpret_cast<BYTE* const*>(v + VEH_HOME_OFFSET);
    float homeX = 0.0f, homeZ = 0.0f;
    if (!IsCanonicalAlignedPtrX64(homeCo) || !TryReadParkedBuildingPosRaw(homeCo, homeX, homeZ)) {
        return false;
    }
    if (fabsf(homeX - e.currentBldPosX) > 0.5f || fabsf(homeZ - e.currentBldPosZ) > 0.5f) {
        return false;
    }
    *outHomeCo = homeCo;
    return true;
}

static bool TryReconcileCoDynamicStopsAtHomeRaw(BYTE* v, const VehicleSoftSyncEntry& e,
                                                bool isChild, bool hostHasBld,
                                                BYTE*& ioEffBld, bool& ioLocalHasBld,
                                                bool& ioSameParkedBld, bool& ioStoppedAtBld,
                                                bool& ioIsDocked, int& ioLocalSched)
{
    BYTE* homeCo = nullptr;
    if (!IsCoVehicleIdleAtHomeMismatchRaw(v, e, isChild, hostHasBld, &homeCo)) {
        AdvanceOrClearCoIdleHomeStreak(e.vehicleId, false);
        return false;
    }
    if (AdvanceOrClearCoIdleHomeStreak(e.vehicleId, true) < kCoIdleHomeReconcileMinStreak) {
        return false;
    }
    if (!ReleaseVehicleBayAndCorridorReservationRaw(v, true) ||
        !TryClearVehicleDynamicStopsLeakFreeRaw(v)) {
        return false;
    }
    *reinterpret_cast<BYTE**>(v + VEH_TARGET_STOP_BLD_OFF) = nullptr;
    *reinterpret_cast<BYTE**>(v + kVehPrevStopBldOffset) = nullptr;
    ClearVehiclePathStateAfterSchedHeal(v);
    *reinterpret_cast<uint8_t*>(v + VEH_REVERSE_NEEDED_FLAG_OFFSET) = 0u;
    *reinterpret_cast<float*>(v + kVehRepathTimerOffset) = 0.0f;
    *reinterpret_cast<uint8_t*>(v + kVehRepathFlagOffset) = 0u;
    *reinterpret_cast<BYTE**>(v + VEH_CUR_BLD_OFFSET) = homeCo;
    TryRegisterParkedVehicleOnBldIfCapacityLeafSeh(homeCo, v);
    const int convergedSched = (e.scheduleIdx >= -1 && e.scheduleIdx <= 2) ? e.scheduleIdx : -1;
    *reinterpret_cast<int*>(v + VEH_SCHED_IDX_OFFSET) = convergedSched;
    *reinterpret_cast<float*>(v + VEH_SPEED_OFFSET) = 0.0f;

    const float* curPos = reinterpret_cast<const float*>(v + VEH_POS_OFFSET);
    const float dx = e.pos[0] - curPos[0];
    const float dy = e.pos[1] - curPos[1];
    const float dz = e.pos[2] - curPos[2];
    const float distSq = dx * dx + dy * dy + dz * dz;
    if (isfinite(distSq) && distSq > 1e-4f && distSq < 1e8f) {
        ApplyVehicleTranslationWithChildren(v, dx, dy, dz, false);
        g_vssDiag.posSnapped++;
    }

    AdvanceOrClearCoIdleHomeStreak(e.vehicleId, false);
    UpdateDockedMismatchStreakTicks(e.vehicleId, false);
    ioEffBld = homeCo;
    ioLocalHasBld = true;
    ioSameParkedBld = true;
    ioStoppedAtBld = true;
    ioIsDocked = false;
    ioLocalSched = convergedSched;
    return true;
}

static bool TryHealVehicleScheduleAfterStreak(BYTE* v, int localSched, int hostSchedIdx,
                                              bool isChild, bool hostHasBld,
                                              bool& ioLocalHasBld, bool& ioSameParkedBld,
                                              bool& ioStoppedAtBld, bool& ioIsDocked)
{
    if (ioSameParkedBld && !ioIsDocked &&
        TryHealEmptyScheduleIdx(v, localSched, hostSchedIdx, isChild, false, false, ioSameParkedBld)) {
        return true;
    }
    if (isChild || hostHasBld) return false;

    // Host has already departed (e.currentBldId < 0) across > kDockedMismatchForceTicks while
    // Client remained latched on a stale parked building or bay/corridor reservation.
    bool isRoad = false;
    if (!IsVehicleSafeAndRoadModeForSchedHeal(v, true, &isRoad) || !isRoad) return false;
    const int stopCount = ReadValidatedVehicleStops(v);
    const bool validNonEmptyTarget = (stopCount > 0 && hostSchedIdx >= 0 && hostSchedIdx < stopCount);
    const bool validEmptyTarget =
        (stopCount == 0 && hostSchedIdx >= -1 && hostSchedIdx <= 2 &&
         *reinterpret_cast<const void* const*>(v + VEH_ASSIGNED_LINE_PTR_OFF) == nullptr);
    if (!validNonEmptyTarget && !validEmptyTarget) return false;
    if (!ReleaseVehicleBayAndCorridorReservationRaw(v, true)) return false;

    bool healed = false;
    if (validNonEmptyTarget) {
        healed = TryHealVehicleScheduleIdx(v, hostSchedIdx, true);
    } else {
        *reinterpret_cast<BYTE**>(v + VEH_TARGET_STOP_BLD_OFF) = nullptr;
        *reinterpret_cast<BYTE**>(v + kVehPrevStopBldOffset) = nullptr;
        ClearVehiclePathStateAfterSchedHeal(v);
        *reinterpret_cast<int*>(v + VEH_SCHED_IDX_OFFSET) = hostSchedIdx;
        healed = true;
    }
    if (healed) {
        ioLocalHasBld = false;
        ioSameParkedBld = true;
        ioStoppedAtBld = false;
        ioIsDocked = false;
    }
    return healed;
}

static bool TrySyncVehicleScheduleAndDepartureRaw(const BYTE* w, BYTE* v, const VehicleSoftSyncEntry& e,
                                                  unsigned long long priorMismatchTicks,
                                                  bool isChild, bool hostHasBld,
                                                  BYTE*& ioEffBld, bool& ioLocalHasBld,
                                                  bool& ioSameParkedBld, bool& ioStoppedAtBld,
                                                  bool& ioIsDocked, bool& ioVehChanged)
{
    int localSched = *(int*)(v + VEH_SCHED_IDX_OFFSET);
    if (TryReconcileCoDynamicStopsAtHomeRaw(v, e, isChild, hostHasBld, ioEffBld,
                                            ioLocalHasBld, ioSameParkedBld, ioStoppedAtBld,
                                            ioIsDocked, localSched)) {
        ioVehChanged = true;
    }

    if (localSched != e.scheduleIdx) {
        if (*reinterpret_cast<const int32_t*>(v + VEH_HELI_FLIGHT_STATE_OFF) != 0) {
            UpdateDockedMismatchStreakTicks(e.vehicleId, false);
            return true;
        }
        const int localBldId = (ioLocalHasBld && ioEffBld) ? *(const int*)ioEffBld : -1;
        LogSchedIdxMismatchWithWeatherAndCo(w, ioEffBld, e, localSched, localBldId);
        const bool allowCorridorRelease = (!ioStoppedAtBld && e.currentBldId < 0);
        bool healed = TryHealEmptyScheduleIdx(v, localSched, e.scheduleIdx, isChild,
                                              ioIsDocked, ioStoppedAtBld, ioSameParkedBld) ||
                      (!isChild && !ioIsDocked && !ioStoppedAtBld &&
                       TryHealVehicleScheduleIdx(v, e.scheduleIdx, allowCorridorRelease));
        if (!healed && priorMismatchTicks > kDockedMismatchForceTicks) {
            healed = TryHealVehicleScheduleAfterStreak(v, localSched, e.scheduleIdx,
                                                       isChild, hostHasBld,
                                                       ioLocalHasBld, ioSameParkedBld,
                                                       ioStoppedAtBld, ioIsDocked);
        }
        if (!healed) {
            UpdateDockedMismatchStreakTicks(e.vehicleId, true);
            return false;
        }
        ioVehChanged = true;
        return true;
    }

    if (!isChild && !hostHasBld && (ioLocalHasBld || ioIsDocked) &&
        priorMismatchTicks > kDockedMismatchForceTicks &&
        IsRoadVehicleEligibleForActivePathReset(v) &&
        ReleaseVehicleBayAndCorridorReservationRaw(v, true)) {
        ClearVehiclePathStateAfterSchedHeal(v);
        ioLocalHasBld = false;
        ioSameParkedBld = true;
        ioStoppedAtBld = false;
        ioIsDocked = false;
        ioVehChanged = true;
    }
    return true;
}

static void SyncSingleVehicleEntry(const BYTE* w, BYTE* v, const VehicleSoftSyncEntry& e,
                                   float& batchMaxDriftSq, float& batchMaxPostDriftSq,
                                   BYTE* const* syncedBlds = nullptr, unsigned syncedBldCount = 0u,
                                   BYTE* const* forceReadyBlds = nullptr, unsigned forceReadyCount = 0u)
{
    if (IsVehicleInSpaceFlightRaw(w, v)) return;
    g_vssDiag.vehiclesSynced++;
    bool vehChanged = false;
    if (AssignFloatIfChanged(v, VEH_FUEL_OFFSET, e.fuel, true)) vehChanged = true;
    if (AssignFloatIfChanged(v, VEH_SPEED_OFFSET, e.speed, true)) vehChanged = true;
    if (AssignFloatIfChanged(v, VEH_WEAR0_OFFSET, e.wear[0], false)) vehChanged = true;
    if (AssignFloatIfChanged(v, VEH_WEAR1_OFFSET, e.wear[1], false)) vehChanged = true;
    if (AssignFloatIfChanged(v, VEH_WEAR2_OFFSET, e.wear[2], false)) vehChanged = true;

    BYTE* effBld = nullptr;
    bool localHasBld = false, hostHasBld = false, sameParkedBld = false;
    ComputeParkedBldMatchRaw(v, e, &effBld, &localHasBld, &hostHasBld, &sameParkedBld);
    bool stoppedAtBld = (localHasBld || hostHasBld);
    const bool isChild = (*(const void* const*)(v + VEH_PARENT_PTR_OFFSET) != nullptr ||
                          *(const void* const*)(v + VEH_LINK_PTR_OFFSET) != nullptr);
    BYTE* const bayTargetBld = *reinterpret_cast<BYTE* const*>(v + VEH_BAY_TARGET_BLD_OFFSET);
    bool isDocked = IsVehicleActivelyBayDockedRaw(v, stoppedAtBld);

    const unsigned long long priorMismatchTicks = PeekDockedMismatchStreakTicks(e.vehicleId);
    const BYTE* atomicRefBld = effBld ? effBld : (isDocked ? bayTargetBld : nullptr);
    const bool bldSyncedAtomically =
        sameParkedBld && ContainsSyncedBuildingPtr(syncedBlds, syncedBldCount, atomicRefBld);
    const bool forceExactDockedCargo =
        bldSyncedAtomically &&
        ((priorMismatchTicks > kDockedMismatchForceTicks) ||
         ContainsSyncedBuildingPtr(forceReadyBlds, forceReadyCount, atomicRefBld));

    bool deferredCargoDiff = false;
    const unsigned long long cargoBefore = g_vssDiag.cargoUpdated;
    SyncVehicleCargo(w, v, e, stoppedAtBld, forceExactDockedCargo, &deferredCargoDiff);
    if (g_vssDiag.cargoUpdated != cargoBefore) vehChanged = true;

    if (WriteVehiclePassengers(v, e.passengers, e.workers, e.students, e.tourists)) {
        vehChanged = true;
    }

    if (!TrySyncVehicleScheduleAndDepartureRaw(w, v, e, priorMismatchTicks, isChild, hostHasBld,
                                               effBld, localHasBld, sameParkedBld,
                                               stoppedAtBld, isDocked, vehChanged)) {
        if (vehChanged) g_vssDiag.vehUpdated++;
        return;
    }

    const bool isHeliInFlight = (*reinterpret_cast<const int32_t*>(v + VEH_HELI_FLIGHT_STATE_OFF) != 0);
    const bool parkedStateMismatch =
        !isHeliInFlight && ((localHasBld != hostHasBld) || (isDocked && !hostHasBld));
    UpdateDockedMismatchStreakTicks(e.vehicleId,
                                    (!isHeliInFlight && (stoppedAtBld || isDocked) && deferredCargoDiff) ||
                                    parkedStateMismatch);
    if (SyncSingleVehiclePosition(v, e, localHasBld, hostHasBld, sameParkedBld,
                                  isChild, isDocked, batchMaxDriftSq, batchMaxPostDriftSq)) {
        vehChanged = true;
    }
    if (vehChanged) g_vssDiag.vehUpdated++;
}

bool VehicleSoftSync_ApplyCommand(const void* data, size_t size)
{
    if (!data) return false;
    ParsedSoftSyncPacket parsed = {};
    if (!ParseSoftSyncPacketMutable(const_cast<BYTE*>((const BYTE*)data), size, &parsed)) {
        return false;
    }
    const VehicleSoftSyncMsg* msg = parsed.msg;
    const BYTE* trPtr = (const BYTE*)parsed.treasury;
    const BYTE* bldPtr = (const BYTE*)parsed.bldBatch;
    const unsigned bldCount = parsed.bldBatch ? parsed.bldBatch->count : 0u;
    if (LockstepNet_IsHost()) return true;

    bool ok = false;
    BYTE* syncedBlds[SOFT_SYNC_BLD_BATCH_MAX] = {};
    unsigned syncedBldCount = 0u;
    DeferredBldResource deferredStorageRes[kMaxDeferredBldResources] = {};
    unsigned deferredStorageResCount = 0u;
    BYTE* forceReadyBlds[SOFT_SYNC_BATCH_MAX] = {};
    unsigned forceReadyCount = 0u;
    DiagLog_BeginSafeSeh();
    __try {
        BYTE* w = g_exeBase + WORLD_RVA;
        BYTE** begin = *(BYTE***)(w + WORLD_VEHICLES_OFFSET);
        BYTE** end = *(BYTE***)(w + WORLD_VEHICLES_OFFSET + 8);
        size_t total = (begin && end > begin) ? static_cast<size_t>(end - begin) : 0u;
        if (total > MAX_VEHICLES_SCAN) total = 0u;
        bool missVehBuilt = false;

        if (trPtr && ApplySoftSyncTreasury(w, trPtr))
            ok = true;
        if (parsed.researchBatch) {
            bool resUpdated = false;
            if (TwoStates_ApplySoftSyncResearch(w, parsed.researchBatch->entries,
                                                parsed.researchBatch->count, &resUpdated)) {
                ok = true;
            }
            if (resUpdated) {
                g_researchUpdatedCount++;
            }
        }
        if (bldPtr && msg && msg->count > 0 && total > 0) {
            CollectDeferredDockedStorageResourcesRaw(
                w, msg, begin, total, missVehBuilt,
                deferredStorageRes, &deferredStorageResCount,
                forceReadyBlds, &forceReadyCount);
        }
        if (bldPtr && ApplySoftSyncBuildings(w, bldPtr, bldCount, parsed.rollBatch,
                                             deferredStorageRes, deferredStorageResCount,
                                             syncedBlds, &syncedBldCount))
            ok = true;
        if (msg && msg->count > 0 && begin && total > 0) {
            float batchMaxDriftSq = 0.0f;
            float batchMaxPostDriftSq = 0.0f;
            for (unsigned i = 0; i < msg->count; i++) {
                const VehicleSoftSyncEntry& e = msg->entries[i];
                if (e.vehicleId == 0xFFFFFFFFu) continue;
                BYTE* v = FindIdWithHint(begin, total, e.place, e.vehicleId, VEH_ID_OFFSET,
                                         g_vehMissTable, missVehBuilt);
                if (v) {
                    SyncSingleVehicleEntry(w, v, e, batchMaxDriftSq, batchMaxPostDriftSq,
                                           syncedBlds, syncedBldCount,
                                           forceReadyBlds, forceReadyCount);
                }
            }
            float maxDriftM = sqrtf(batchMaxDriftSq);
            g_vssDiag.lastMaxDriftM = maxDriftM;
            g_vssDiag.lastPostSyncMaxDriftM = sqrtf(batchMaxPostDriftSq);
            if (maxDriftM > g_vssDiag.allTimeMaxDriftM) g_vssDiag.allTimeMaxDriftM = maxDriftM;
            g_vssDiag.batchesApplied++;
            ok = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static void InitMockSoftSyncBldForTest(BYTE* b, BYTE* typeBuf, int bldIdx, int32_t cat,
                                       float x, float z, float progress, float produced,
                                       BYTE* slotBuf, BYTE* entryBuf, const char* resName, float amount)
{
    memset(b, 0, 0x1000u);
    if (typeBuf) {
        memset(typeBuf, 0, 0x400u);
        *(int32_t*)(typeBuf + BLD_TYPE_CAT_OFF) = cat;
    }
    *(int*)b = bldIdx;
    *(BYTE**)(b + BLD_TYPE_OFFSET) = typeBuf;
    *(float*)(b + OBJ_POS_OFFSET) = x;
    *(float*)(b + OBJ_POS_OFFSET + 4) = 10.0f;
    *(float*)(b + OBJ_POS_OFFSET + 8) = z;
    *(float*)(b + BLD_PROGRESS_OFFSET) = progress;
    *(float*)(b + BLD_PRODUCED_OFFSET) = produced;
    memset(slotBuf, 0, BLD_STORAGE_SLOT_SIZE);
    memset(entryBuf, 0, CARGO_ENTRY_SIZE);
    *(const char**)entryBuf = resName;
    *(float*)(entryBuf + CARGO_AMOUNT_OFFSET) = amount;
    *(BYTE**)(slotBuf + 0x00) = entryBuf;
    *(BYTE**)(slotBuf + 0x08) = entryBuf + CARGO_ENTRY_SIZE;
    *(BYTE**)(slotBuf + 0x10) = entryBuf + CARGO_ENTRY_SIZE;
    *(BYTE**)(b + BLD_STORAGE_OFFSET) = slotBuf;
    *(BYTE**)(b + BLD_STORAGE_OFFSET + 8) = slotBuf + BLD_STORAGE_SLOT_SIZE;
}

bool VehicleSoftSync_TestShiftedBldApply()
{
    std::vector<BYTE> mockWorld(0x20000u, 0);
    std::vector<BYTE> resTable(WORLD_RESOURCE_STRIDE, 0);
    char* resCoal = reinterpret_cast<char*>(resTable.data());
    strcpy_s(resCoal, 32, "coal");
    *(BYTE**)(mockWorld.data() + WORLD_RESOURCES_OFFSET) = resTable.data();
    *(BYTE**)(mockWorld.data() + WORLD_RESOURCES_OFFSET + 8) = resTable.data() + resTable.size();

    std::vector<BYTE> hostBlds(6u * 0x1000u, 0);
    std::vector<BYTE> hostTypes(5u * 0x400u, 0);
    std::vector<BYTE> hostSlots(6u * BLD_STORAGE_SLOT_SIZE, 0);
    std::vector<BYTE> hostEntries(6u * CARGO_ENTRY_SIZE, 0);
    BYTE* hb0 = hostBlds.data() + 0u * 0x1000u;
    BYTE* hb1 = hostBlds.data() + 1u * 0x1000u;
    BYTE* hb2 = hostBlds.data() + 2u * 0x1000u;
    BYTE* hbOp = hostBlds.data() + 3u * 0x1000u;
    BYTE* hbNullCon = hostBlds.data() + 4u * 0x1000u;
    BYTE* hbDemol = hostBlds.data() + 5u * 0x1000u;

    InitMockSoftSyncBldForTest(hb0, hostTypes.data() + 0u * 0x400u, 0, 5,
                               100.0f, 200.0f, 0.30f, 0.0f,
                               hostSlots.data() + 0u * BLD_STORAGE_SLOT_SIZE,
                               hostEntries.data() + 0u * CARGO_ENTRY_SIZE, resCoal, 15.0f);
    InitMockSoftSyncBldForTest(hb1, hostTypes.data() + 1u * 0x400u, 1, 12,
                               300.0f, 400.0f, 0.65f, 0.0f,
                               hostSlots.data() + 1u * BLD_STORAGE_SLOT_SIZE,
                               hostEntries.data() + 1u * CARGO_ENTRY_SIZE, resCoal, 42.5f);
    // Uninitialized padding bytes +0xEA9..+0xEAB after 1-byte uint8_t +0xEA8 must NEVER be treated as demolishing.
    hb1[BLD_IS_DEMOLITION_SITE_OFFSET + 1u] = 0xFFu;
    hb1[BLD_IS_DEMOLITION_SITE_OFFSET + 2u] = 0xAAu;
    hb1[BLD_IS_DEMOLITION_SITE_OFFSET + 3u] = 0x55u;
    InitMockSoftSyncBldForTest(hb2, hostTypes.data() + 2u * 0x400u, 2, 6,
                               500.0f, 600.0f, 0.75f, 18.0f,
                               hostSlots.data() + 2u * BLD_STORAGE_SLOT_SIZE,
                               hostEntries.data() + 2u * CARGO_ENTRY_SIZE, resCoal, 90.0f);
    InitMockSoftSyncBldForTest(hbOp, hostTypes.data() + 3u * 0x400u, 3, 9,
                               620.0f, 720.0f, 1.0f, 18.0f,
                               hostSlots.data() + 3u * BLD_STORAGE_SLOT_SIZE,
                               hostEntries.data() + 3u * CARGO_ENTRY_SIZE, resCoal, 90.0f);
    // Null-type infrastructure construction site (typePtr == nullptr -> category == -1).
    InitMockSoftSyncBldForTest(hbNullCon, nullptr, 14, -1,
                               810.0f, 820.0f, 0.80f, 0.0f,
                               hostSlots.data() + 4u * BLD_STORAGE_SLOT_SIZE,
                               hostEntries.data() + 4u * CARGO_ENTRY_SIZE, resCoal, 28.0f);
    InitMockSoftSyncBldForTest(hbDemol, hostTypes.data() + 4u * 0x400u, 5, 5,
                               700.0f, 800.0f, 0.50f, 0.0f,
                               hostSlots.data() + 5u * BLD_STORAGE_SLOT_SIZE,
                               hostEntries.data() + 5u * CARGO_ENTRY_SIZE, resCoal, 11.0f);
    hbDemol[BLD_IS_DEMOLITION_SITE_OFFSET] = 1u;

    float parkedX = 0.0f;
    float parkedZ = 0.0f;
    if (!TryReadParkedBuildingPosRaw(hb1, parkedX, parkedZ)) return false;

    std::unique_ptr<VehicleSoftSyncBldBatch> batch(new VehicleSoftSyncBldBatch());
    memset(batch.get(), 0, sizeof(*batch));
    batch->magic = VSS_BLD_STORAGE_MAGIC;
    VehicleSoftSyncBldEntry demolTest = {};
    if (FillBldEntrySafe(hbDemol, 5, 0, demolTest, nullptr, false)) return false;
    hbDemol[BLD_IS_DEMOLITION_SITE_OFFSET] = 0u;
    hbDemol[BLD_COLLAPSE_ACTIVE_OFFSET] = 1u;
    if (FillBldEntrySafe(hbDemol, 5, 0, demolTest, nullptr, false)) return false;

    if (!FillBldEntrySafe(hb0, 0, 0, batch->entries[0], nullptr, false)) return false;
    if (!FillBldEntrySafe(hb1, 1, 0, batch->entries[1], nullptr, false)) return false;
    if (!FillBldEntrySafe(hb2, 2, 0, batch->entries[2], nullptr, false)) return false;
    if (!FillBldEntrySafe(hbOp, 3, 0, batch->entries[3], nullptr, false)) return false;
    if (!FillBldEntrySafe(hbNullCon, 1, 1, batch->entries[4], nullptr, false)) return false;
    if (batch->entries[4].category != -1) return false;
    batch->count = 5u;

    // Client: hb0 collapsed; [1, 2, 3] shifted to indices [0, 1, 2] with *(int*) updated,
    // plus an unrelated category-5 building at index 3 that must NOT be corrupted by hb0,
    // and a shifted null-type road/pipe construction site at conVec[0].
    std::vector<BYTE> cliBlds(5u * 0x1000u, 0);
    std::vector<BYTE> cliTypes(4u * 0x400u, 0);
    std::vector<BYTE> cliSlots(5u * BLD_STORAGE_SLOT_SIZE, 0);
    std::vector<BYTE> cliEntries(5u * CARGO_ENTRY_SIZE, 0);
    BYTE* cb1 = cliBlds.data() + 0u * 0x1000u;
    BYTE* cb2 = cliBlds.data() + 1u * 0x1000u;
    BYTE* cbOp = cliBlds.data() + 2u * 0x1000u;
    BYTE* cbUnrelated = cliBlds.data() + 3u * 0x1000u;
    BYTE* cbNullCon = cliBlds.data() + 4u * 0x1000u;

    InitMockSoftSyncBldForTest(cb1, cliTypes.data() + 0u * 0x400u, 0, 12,
                               300.1f, 399.9f, 0.40f, 0.0f,
                               cliSlots.data() + 0u * BLD_STORAGE_SLOT_SIZE,
                               cliEntries.data() + 0u * CARGO_ENTRY_SIZE, resCoal, 5.0f);
    cb1[BLD_IS_DEMOLITION_SITE_OFFSET + 1u] = 0x11u;
    cb1[BLD_IS_DEMOLITION_SITE_OFFSET + 2u] = 0x22u;
    cb1[BLD_IS_DEMOLITION_SITE_OFFSET + 3u] = 0x33u;
    // cb2 is already finished (1.0f) on Client while Host packet hb2 is still 0.75f:
    // entire entry (progress, produced, AND storage) must be skipped cleanly!
    InitMockSoftSyncBldForTest(cb2, cliTypes.data() + 1u * 0x400u, 1, 6,
                               500.0f, 600.0f, 1.0f, 2.0f,
                               cliSlots.data() + 1u * BLD_STORAGE_SLOT_SIZE,
                               cliEntries.data() + 1u * CARGO_ENTRY_SIZE, resCoal, 10.0f);
    InitMockSoftSyncBldForTest(cbOp, cliTypes.data() + 2u * 0x400u, 2, 9,
                               620.0f, 720.0f, 1.0f, 2.0f,
                               cliSlots.data() + 2u * BLD_STORAGE_SLOT_SIZE,
                               cliEntries.data() + 2u * CARGO_ENTRY_SIZE, resCoal, 10.0f);
    InitMockSoftSyncBldForTest(cbUnrelated, cliTypes.data() + 3u * 0x400u, 3, 5,
                               900.0f, 950.0f, 0.20f, 0.0f,
                               cliSlots.data() + 3u * BLD_STORAGE_SLOT_SIZE,
                               cliEntries.data() + 3u * CARGO_ENTRY_SIZE, resCoal, 7.0f);
    InitMockSoftSyncBldForTest(cbNullCon, nullptr, 13, -1,
                               810.05f, 819.95f, 0.35f, 0.0f,
                               cliSlots.data() + 4u * BLD_STORAGE_SLOT_SIZE,
                               cliEntries.data() + 4u * CARGO_ENTRY_SIZE, resCoal, 4.0f);

    BYTE* cliVec[4] = { cb1, cb2, cbOp, cbUnrelated };
    BYTE* cliConVec[1] = { cbNullCon };
    *(BYTE***)(mockWorld.data() + WORLD_BUILDINGS_OFFSET) = cliVec;
    *(BYTE***)(mockWorld.data() + WORLD_BUILDINGS_OFFSET + 8) = cliVec + 4;
    *(BYTE***)(mockWorld.data() + WORLD_CONSTRUCTIONS_OFFSET) = cliConVec;
    *(BYTE***)(mockWorld.data() + WORLD_CONSTRUCTIONS_OFFSET + 8) = cliConVec + 1;

    if (!ApplySoftSyncBuildings(mockWorld.data(), reinterpret_cast<const BYTE*>(batch.get()),
                                batch->count, nullptr)) {
        return false;
    }

    const float cb1Prog = *(const float*)(cb1 + BLD_PROGRESS_OFFSET);
    const float cb1Coal = *(const float*)(cliEntries.data() + 0u * CARGO_ENTRY_SIZE + CARGO_AMOUNT_OFFSET);
    const float cb2Prog = *(const float*)(cb2 + BLD_PROGRESS_OFFSET);
    const float cb2Prod = *(const float*)(cb2 + BLD_PRODUCED_OFFSET);
    const float cb2Coal = *(const float*)(cliEntries.data() + 1u * CARGO_ENTRY_SIZE + CARGO_AMOUNT_OFFSET);
    const float cbOpProg = *(const float*)(cbOp + BLD_PROGRESS_OFFSET);
    const float cbOpProd = *(const float*)(cbOp + BLD_PRODUCED_OFFSET);
    const float cbOpCoal = *(const float*)(cliEntries.data() + 2u * CARGO_ENTRY_SIZE + CARGO_AMOUNT_OFFSET);
    const float unrProg = *(const float*)(cbUnrelated + BLD_PROGRESS_OFFSET);
    const float unrCoal = *(const float*)(cliEntries.data() + 3u * CARGO_ENTRY_SIZE + CARGO_AMOUNT_OFFSET);
    const float nullConProg = *(const float*)(cbNullCon + BLD_PROGRESS_OFFSET);
    const float nullConCoal = *(const float*)(cliEntries.data() + 4u * CARGO_ENTRY_SIZE + CARGO_AMOUNT_OFFSET);

    if (fabsf(cb1Prog - 0.65f) > 1e-4f || fabsf(cb1Coal - 42.5f) > 1e-4f) return false;
    if (fabsf(cb2Prog - 1.0f) > 1e-4f || fabsf(cb2Prod - 2.0f) > 1e-4f || fabsf(cb2Coal - 10.0f) > 1e-4f) return false;
    if (fabsf(cbOpProg - 1.0f) > 1e-4f || fabsf(cbOpProd - 18.0f) > 1e-4f || fabsf(cbOpCoal - 90.0f) > 1e-4f) return false;
    if (fabsf(unrProg - 0.20f) > 1e-4f || fabsf(unrCoal - 7.0f) > 1e-4f) return false;
    if (fabsf(nullConProg - 0.80f) > 1e-4f || fabsf(nullConCoal - 28.0f) > 1e-4f) return false;

    // Verify Host completion transition (e.progress = 1.0f, operational storage = 0.0f)
    // skips the ENTIRE entry on unfinished Client cb1 (0.65f), preserving BOTH progress
    // AND staged construction materials (42.5f coal in BLD_STORAGE_OFFSET)!
    batch->entries[1].progress = 1.0f;
    batch->entries[1].slotEntryCount[0] = 0u;
    batch->entries[1].amount[0][0] = 0.0f;
    if (!ApplySoftSyncBuildings(mockWorld.data(), reinterpret_cast<const BYTE*>(batch.get()),
                                batch->count, nullptr)) {
        return false;
    }
    const float cb1ProgAfter = *(const float*)(cb1 + BLD_PROGRESS_OFFSET);
    const float cb1CoalAfter = *(const float*)(cliEntries.data() + 0u * CARGO_ENTRY_SIZE + CARGO_AMOUNT_OFFSET);
    if (fabsf(cb1ProgAfter - 0.65f) > 1e-4f || fabsf(cb1CoalAfter - 42.5f) > 1e-4f) return false;

    // Verify nearby multi-site cat == -1 road construction disambiguation (< 0.25m + index tie-break),
    // including null-type segment construction sites whose OBJ_POS_OFFSET (+0x350) is (0, 0, 0)
    // and whose true world position is the midpoint of +0x5D0 (node0 + node1).
    std::vector<BYTE> nearCons(2u * 0x1000u, 0);
    std::vector<BYTE> nearSlots(2u * BLD_STORAGE_SLOT_SIZE, 0);
    std::vector<BYTE> nearEntries(2u * CARGO_ENTRY_SIZE, 0);
    std::vector<BYTE> segA(0x80u, 0), segNodeA0(0x20u, 0), segNodeA1(0x20u, 0);
    BYTE* conA = nearCons.data();
    BYTE* conB = nearCons.data() + 0x1000u;
    InitMockSoftSyncBldForTest(conA, nullptr, 30, -1, 0.0f, 0.0f, 0.10f, 0.0f,
                               nearSlots.data(), nearEntries.data(), resCoal, 1.0f);
    *(float*)(segNodeA0.data() + 4u) = 900.0f;
    *(float*)(segNodeA0.data() + 12u) = 910.0f;
    *(float*)(segNodeA1.data() + 4u) = 920.0f;
    *(float*)(segNodeA1.data() + 12u) = 930.0f;
    *(BYTE**)(segA.data() + RAIL_SEG_NODE0_OFFSET) = segNodeA0.data();
    *(BYTE**)(segA.data() + RAIL_SEG_NODE1_OFFSET) = segNodeA1.data();
    *(BYTE**)(conA + BLD_CONSTR_SITE_PTR_OFFSET) = segA.data();
    InitMockSoftSyncBldForTest(conB, nullptr, 31, -1, 910.30f, 920.00f, 0.15f, 0.0f,
                               nearSlots.data() + BLD_STORAGE_SLOT_SIZE,
                               nearEntries.data() + CARGO_ENTRY_SIZE, resCoal, 2.0f);
    BYTE* nearConVec[2] = { conA, conB };
    *(BYTE***)(mockWorld.data() + WORLD_CONSTRUCTIONS_OFFSET) = nearConVec;
    *(BYTE***)(mockWorld.data() + WORLD_CONSTRUCTIONS_OFFSET + 8) = nearConVec + 2;

    memset(batch.get(), 0, sizeof(*batch));
    batch->magic = VSS_BLD_STORAGE_MAGIC;
    if (!FillBldEntrySafe(conA, 5, 1, batch->entries[0], nullptr, false)) return false;
    if (!FillBldEntrySafe(conB, 6, 1, batch->entries[1], nullptr, false)) return false;
    if (fabsf(batch->entries[0].posX - 910.0f) > 1e-3f || fabsf(batch->entries[0].posZ - 920.0f) > 1e-3f) return false;
    if (fabsf(batch->entries[1].posX - 910.30f) > 1e-3f || fabsf(batch->entries[1].posZ - 920.0f) > 1e-3f) return false;
    batch->entries[0].bldId = 40;
    batch->entries[0].progress = 0.72f;
    batch->entries[1].bldId = 41;
    batch->entries[1].progress = 0.88f;
    batch->count = 2u;

    if (!ApplySoftSyncBuildings(mockWorld.data(), reinterpret_cast<const BYTE*>(batch.get()),
                                batch->count, nullptr)) {
        return false;
    }
    if (fabsf(*(const float*)(conA + BLD_PROGRESS_OFFSET) - 0.72f) > 1e-4f ||
        fabsf(*(const float*)(conB + BLD_PROGRESS_OFFSET) - 0.88f) > 1e-4f) {
        return false;
    }

    // Verify WORLD_CONSTRUCTIONS Farm Field (list == 1, cat == 8) syncs crop growth progress
    // and harvested storage even across the 1.0f <-> < 1.0f crop harvest cycle boundary (E#24).
    std::vector<BYTE> fieldType(0x400u, 0);
    std::vector<BYTE> fieldCon(0x1000u, 0);
    std::vector<BYTE> fieldSlot(BLD_STORAGE_SLOT_SIZE, 0);
    std::vector<BYTE> fieldEntry(CARGO_ENTRY_SIZE, 0);
    InitMockSoftSyncBldForTest(fieldCon.data(), fieldType.data(), 239, kBldCatFarmField,
                               1400.0f, 1500.0f, 1.0f, 0.0f,
                               fieldSlot.data(), fieldEntry.data(), resCoal, 22.01f);
    BYTE* fieldConVec[1] = { fieldCon.data() };
    *(BYTE***)(mockWorld.data() + WORLD_CONSTRUCTIONS_OFFSET) = fieldConVec;
    *(BYTE***)(mockWorld.data() + WORLD_CONSTRUCTIONS_OFFSET + 8) = fieldConVec + 1;

    memset(batch.get(), 0, sizeof(*batch));
    batch->magic = VSS_BLD_STORAGE_MAGIC;
    if (!FillBldEntrySafe(fieldCon.data(), 0, 1, batch->entries[0], nullptr, true)) return false;
    batch->entries[0].progress = 0.8081f;
    batch->entries[0].amount[0][0] = 22.02f;
    batch->count = 1u;
    if (!ApplySoftSyncBuildings(mockWorld.data(), reinterpret_cast<const BYTE*>(batch.get()),
                                batch->count, nullptr)) {
        return false;
    }
    return fabsf(*(const float*)(fieldCon.data() + BLD_PROGRESS_OFFSET) - 0.8081f) <= 1e-4f &&
           fabsf(*(const float*)(fieldEntry.data() + CARGO_AMOUNT_OFFSET) - 22.02f) <= 1e-4f &&
           VehicleSoftSync_TestFarmFieldDedupAndCropStage();
}

static void InitMockFarmFieldWithFertilitySlots(BYTE* b, BYTE* typeBuf, int bldId, float x, float z,
                                                BYTE* twoSlotsBuf, BYTE* threeEntriesBuf,
                                                const char* plantsRes, float plantsTons,
                                                const char* fertRes, float fertTons,
                                                const char* liqFertRes, float liqFertTons)
{
    InitMockSoftSyncBldForTest(b, typeBuf, bldId, kBldCatFarmField, x, z, 1.0f, 0.0f,
                               twoSlotsBuf, threeEntriesBuf, plantsRes, plantsTons);
    BYTE* slot1 = twoSlotsBuf + BLD_STORAGE_SLOT_SIZE;
    BYTE* slot1Entries = threeEntriesBuf + CARGO_ENTRY_SIZE;
    memset(slot1, 0, BLD_STORAGE_SLOT_SIZE);
    memset(slot1Entries, 0, 2u * CARGO_ENTRY_SIZE);
    *(const char**)(slot1Entries + 0u) = fertRes;
    *(float*)(slot1Entries + CARGO_AMOUNT_OFFSET) = fertTons;
    *(const char**)(slot1Entries + CARGO_ENTRY_SIZE) = liqFertRes;
    *(float*)(slot1Entries + CARGO_ENTRY_SIZE + CARGO_AMOUNT_OFFSET) = liqFertTons;
    *(BYTE**)(slot1 + 0x00u) = slot1Entries;
    *(BYTE**)(slot1 + 0x08u) = slot1Entries + 2u * CARGO_ENTRY_SIZE;
    *(BYTE**)(slot1 + 0x10u) = slot1Entries + 2u * CARGO_ENTRY_SIZE;
    *(BYTE**)(b + BLD_STORAGE_OFFSET + 8u) = twoSlotsBuf + 2u * BLD_STORAGE_SLOT_SIZE;
}

static bool VerifyFarmFieldCropStageTransitions(BYTE* mockWorld, BYTE* hostField, BYTE* cliField,
                                                VehicleSoftSyncBldBatch* batch,
                                                VehicleSoftSyncBldRolloverBatch* roll)
{
    *(float*)(cliField + BLD_UTILIZATION_RATIO_OFFSET) = 0.777f;
    *(float*)(cliField + BLD_PRODUCED_OFFSET) = 123.45f;
    *(float*)(cliField + BLD_PRODUCED_TIMER_OFFSET) = 9.87f;

    struct StageCase {
        float hostGrowth;
        float hostRot;
        float initCliGrowth;
        float initSowW;
        float initSowT;
        float initHarvW;
        float initHarvC;
        float expGrowth;
        float expRot;
        float expSow;
        float expHarvW;
        float expHarvC;
    };
    const StageCase cases[3] = {
        // 1. Growing (0 < growth < 1): forces sow=1.0f and zeroes stale harvest progress
        { 0.45f, 0.0f,  0.0f, 0.4f, 0.5f, 0.3f, 0.2f,  0.45f, 0.0f,  1.0f, 0.0f, 0.0f },
        // 2. Ripe (growth == 1.0f): forces sow=1.0f, syncs yieldedRot, preserves active harvest
        { 1.0f,  0.35f, 0.8f, 0.2f, 0.8f, 0.25f, 0.5f, 1.0f,  0.35f, 1.0f, 0.25f, 0.5f },
        // 3. Harvest/rot completion (hostGrowth == 0 while client > 0): zeroes +0xE34..+0xE48
        { 0.0f,  0.0f,  1.0f, 1.0f, 1.0f, 0.4f, 0.65f, 0.0f,  0.0f,  0.0f, 0.0f, 0.0f },
    };
    for (const StageCase& tc : cases) {
        *(float*)(hostField + FIELD_CROP_GROWTH_OFFSET) = tc.hostGrowth;
        *(float*)(hostField + FIELD_YIELDED_ROT_OFFSET) = tc.hostRot;
        *(float*)(cliField + FIELD_CROP_GROWTH_OFFSET) = tc.initCliGrowth;
        *(float*)(cliField + FIELD_SOW_WORKER_OFFSET) = tc.initSowW;
        *(float*)(cliField + FIELD_SOW_TRACTOR_OFFSET) = tc.initSowT;
        *(float*)(cliField + FIELD_HARVEST_WORKER_OFFSET) = tc.initHarvW;
        *(float*)(cliField + FIELD_HARVEST_COMBINE_OFFSET) = tc.initHarvC;

        memset(batch, 0, sizeof(*batch));
        memset(roll, 0, sizeof(*roll));
        batch->magic = VSS_BLD_STORAGE_MAGIC;
        roll->magic = VSS_BLD_ROLLOVER_MAGIC;
        if (!FillBldEntrySafe(hostField, 1, 0, batch->entries[0], &roll->entries[0], true)) return false;
        batch->count = 1u;
        roll->count = 1u;
        if (!ApplySoftSyncBuildings(mockWorld, reinterpret_cast<const BYTE*>(batch), 1u, roll)) return false;

        if (fabsf(*(const float*)(cliField + FIELD_CROP_GROWTH_OFFSET) - tc.expGrowth) > 1e-4f ||
            fabsf(*(const float*)(cliField + FIELD_YIELDED_ROT_OFFSET) - tc.expRot) > 1e-4f ||
            fabsf(*(const float*)(cliField + FIELD_SOW_WORKER_OFFSET) - tc.expSow) > 1e-4f ||
            fabsf(*(const float*)(cliField + FIELD_SOW_TRACTOR_OFFSET) - tc.expSow) > 1e-4f ||
            fabsf(*(const float*)(cliField + FIELD_HARVEST_WORKER_OFFSET) - tc.expHarvW) > 1e-4f ||
            fabsf(*(const float*)(cliField + FIELD_HARVEST_COMBINE_OFFSET) - tc.expHarvC) > 1e-4f) {
            return false;
        }
    }
    // Out-of-range rollover floats must be rejected without mutating stage or +0xDE0/+0xDE4/+0xDE8
    *(float*)(cliField + FIELD_CROP_GROWTH_OFFSET) = 0.50f;
    roll->entries[0].utilRatio = 1.50f;
    roll->entries[0].prodTimer = 0.20f;
    if (!ApplySoftSyncBuildings(mockWorld, reinterpret_cast<const BYTE*>(batch), 1u, roll)) return false;
    return fabsf(*(const float*)(cliField + FIELD_CROP_GROWTH_OFFSET) - 0.50f) <= 1e-4f &&
           fabsf(*(const float*)(cliField + BLD_UTILIZATION_RATIO_OFFSET) - 0.777f) <= 1e-4f &&
           fabsf(*(const float*)(cliField + BLD_PRODUCED_OFFSET) - 123.45f) <= 1e-4f &&
           fabsf(*(const float*)(cliField + BLD_PRODUCED_TIMER_OFFSET) - 9.87f) <= 1e-4f;
}

bool VehicleSoftSync_TestFarmFieldDedupAndCropStage()
{
    std::vector<BYTE> mockWorld(0x20000u, 0u);
    std::vector<BYTE> resTable(3u * WORLD_RESOURCE_STRIDE, 0u);
    char* rPlants = reinterpret_cast<char*>(resTable.data());
    char* rFert = reinterpret_cast<char*>(resTable.data() + WORLD_RESOURCE_STRIDE);
    char* rLiqFert = reinterpret_cast<char*>(resTable.data() + 2u * WORLD_RESOURCE_STRIDE);
    strcpy_s(rPlants, 32, "plants");
    strcpy_s(rFert, 32, "fertiliser");
    strcpy_s(rLiqFert, 32, "fertiliser_liquid");
    *(BYTE**)(mockWorld.data() + WORLD_RESOURCES_OFFSET) = resTable.data();
    *(BYTE**)(mockWorld.data() + WORLD_RESOURCES_OFFSET + 8u) = resTable.data() + resTable.size();

    std::vector<BYTE> types(3u * 0x400u, 0u);
    std::vector<BYTE> hostBufs(3u * 0x1000u, 0u), cliBufs(2u * 0x1000u, 0u);
    std::vector<BYTE> hostSlots(4u * BLD_STORAGE_SLOT_SIZE, 0u), cliSlots(3u * BLD_STORAGE_SLOT_SIZE, 0u);
    std::vector<BYTE> hostEnts(5u * CARGO_ENTRY_SIZE, 0u), cliEnts(4u * CARGO_ENTRY_SIZE, 0u);
    BYTE* hBld0 = hostBufs.data();
    BYTE* hField = hostBufs.data() + 0x1000u;
    BYTE* hRealCon = hostBufs.data() + 2u * 0x1000u;
    InitMockSoftSyncBldForTest(hBld0, types.data(), 0, 5, 100.0f, 100.0f, 1.0f, 5.0f,
                               hostSlots.data(), hostEnts.data(), rPlants, 1.0f);
    InitMockFarmFieldWithFertilitySlots(hField, types.data() + 0x400u, 1, 350.0f, 450.0f,
                                        hostSlots.data() + BLD_STORAGE_SLOT_SIZE,
                                        hostEnts.data() + CARGO_ENTRY_SIZE,
                                        rPlants, 48.5f, rFert, 12.25f, rLiqFert, 6.75f);
    InitMockSoftSyncBldForTest(hRealCon, types.data() + 2u * 0x400u, 2, 11, 600.0f, 700.0f, 0.40f, 0.0f,
                               hostSlots.data() + 3u * BLD_STORAGE_SLOT_SIZE,
                               hostEnts.data() + 4u * CARGO_ENTRY_SIZE, rPlants, 3.0f);
    *(float*)(hField + BLD_PRODUCED_OFFSET) = 999.0f; // unused on cat==8; must pack produced=0.0f

    BYTE* hBldVec[2] = { hBld0, hField };
    BYTE* hConVec[2] = { hField, hRealCon }; // dual-listed hField first, real unfinished site second!
    *(BYTE***)(mockWorld.data() + WORLD_BUILDINGS_OFFSET) = hBldVec;
    *(BYTE***)(mockWorld.data() + WORLD_BUILDINGS_OFFSET + 8u) = hBldVec + 2;
    *(BYTE***)(mockWorld.data() + WORLD_CONSTRUCTIONS_OFFSET) = hConVec;
    *(BYTE***)(mockWorld.data() + WORLD_CONSTRUCTIONS_OFFSET + 8u) = hConVec + 2;

    g_conRollingCursor = 0u;
    g_bldRollingCursor = 0u;
    g_activeBldRollingCursor = 0u;
    std::unique_ptr<VehicleSoftSyncBldBatch> batch(new VehicleSoftSyncBldBatch());
    std::unique_ptr<VehicleSoftSyncBldRolloverBatch> roll(new VehicleSoftSyncBldRolloverBatch());
    CaptureSoftSyncBuildings(mockWorld.data(), *batch, roll.get(), /*immediate=*/false);

    // Periodic conCap == 1 MUST reserve its slot for hRealCon (list=1) and pack hField ONCE on list=0!
    unsigned fieldCount = 0u, realConCount = 0u;
    for (unsigned i = 0; i < batch->count; ++i) {
        if (batch->entries[i].category == kBldCatFarmField) {
            ++fieldCount;
            if (batch->entries[i].reserved != 0u || batch->entries[i].produced != 0.0f) return false;
        }
        if (batch->entries[i].category == 11 && batch->entries[i].reserved == 1u) ++realConCount;
    }
    if (fieldCount != 1u || realConCount != 1u) return false;
    if (!BatchContainsBuilding(*batch, 1u, 0, hField)) return false;

    // Client dual-listed field: syncs 1.0f <-> 0.8081f on list=0 AND preserves 2-entry Slot 1
    BYTE* cBld0 = cliBufs.data();
    BYTE* cField = cliBufs.data() + 0x1000u;
    InitMockSoftSyncBldForTest(cBld0, types.data(), 0, 5, 100.0f, 100.0f, 1.0f, 5.0f,
                               cliSlots.data(), cliEnts.data(), rPlants, 1.0f);
    InitMockFarmFieldWithFertilitySlots(cField, types.data() + 0x400u, 1, 350.0f, 450.0f,
                                        cliSlots.data() + BLD_STORAGE_SLOT_SIZE,
                                        cliEnts.data() + CARGO_ENTRY_SIZE,
                                        rPlants, 2.0f, rFert, 1.0f, rLiqFert, 0.5f);
    *(BYTE**)(cliSlots.data() + 2u * BLD_STORAGE_SLOT_SIZE + 0x10u) = nullptr; // sCap == nullptr resilience
    *(float*)(hField + BLD_PROGRESS_OFFSET) = 0.8081f;
    memset(batch.get(), 0, sizeof(*batch));
    memset(roll.get(), 0, sizeof(*roll));
    batch->magic = VSS_BLD_STORAGE_MAGIC;
    roll->magic = VSS_BLD_ROLLOVER_MAGIC;
    if (!FillBldEntrySafe(hField, 1, 0, batch->entries[0], &roll->entries[0], true)) return false;
    batch->count = 1u;
    roll->count = 1u;

    BYTE* cBldVec[2] = { cBld0, cField };
    BYTE* cConVec[1] = { cField };
    *(BYTE***)(mockWorld.data() + WORLD_BUILDINGS_OFFSET) = cBldVec;
    *(BYTE***)(mockWorld.data() + WORLD_BUILDINGS_OFFSET + 8u) = cBldVec + 2;
    *(BYTE***)(mockWorld.data() + WORLD_CONSTRUCTIONS_OFFSET) = cConVec;
    *(BYTE***)(mockWorld.data() + WORLD_CONSTRUCTIONS_OFFSET + 8u) = cConVec + 1;
    if (!ApplySoftSyncBuildings(mockWorld.data(), reinterpret_cast<const BYTE*>(batch.get()), 1u, roll.get())) {
        return false;
    }
    const BYTE* cSlot0Ent = cliEnts.data() + CARGO_ENTRY_SIZE;
    const BYTE* cSlot1Ent = cliEnts.data() + 2u * CARGO_ENTRY_SIZE;
    if (fabsf(*(const float*)(cField + BLD_PROGRESS_OFFSET) - 0.8081f) > 1e-4f ||
        fabsf(*(const float*)(cSlot0Ent + CARGO_AMOUNT_OFFSET) - 48.5f) > 1e-4f ||
        fabsf(*(const float*)(cSlot1Ent + CARGO_AMOUNT_OFFSET) - 12.25f) > 1e-4f ||
        fabsf(*(const float*)(cSlot1Ent + CARGO_ENTRY_SIZE + CARGO_AMOUNT_OFFSET) - 6.75f) > 1e-4f) {
        return false;
    }
    return VerifyFarmFieldCropStageTransitions(mockWorld.data(), hField, cField, batch.get(), roll.get());
}

static void InitMockSoftSyncVehicleNodes(BYTE* veh, float x, float y, float z)
{
    static const unsigned kNodeOffs[5] = { 0xD98u, 0xE54u, 0xF10u, 0xFCCu, 0x10B8u };
    *(int32_t*)(veh + VEH_SIXTH_NODE_ACTIVE_OFFSET) = -1;
    for (unsigned off : kNodeOffs) {
        float* n = reinterpret_cast<float*>(veh + off);
        n[0] = n[5] = n[10] = n[15] = 1.0f;
        n[32] = x;
        n[33] = y;
        n[34] = z;
    }
}

static long g_mockCargoHalfDtorCalls = 0;

static void __fastcall MockCargoHalfDtorForTest(void* halfPtr)
{
    (void)halfPtr;
    ++g_mockCargoHalfDtorCalls;
}

static bool VerifyV39ResearchWireAndUrgentPacing()
{
    if (VehicleSoftSync_ComputeUrgentImmediateBatchesPerTickForTest(2500u, 300u, 400u) < 7) {
        return false;
    }
    if (!g_exeBase || LockstepNet_IsHost()) return true;

    const int savedTsMode = TwoStates_GetMode();
    TwoStates_SetMode(COOP_MODE_ONE_STATE);
    if (TwoStates_IsActive()) {
        TwoStates_SetMode(savedTsMode);
        return true;
    }

    BYTE* w = g_exeBase + WORLD_RVA;
    uintptr_t savedResVec[3] = {};
    memcpy(savedResVec, w + WORLD_RESEARCH_VEC_BEGIN_OFFSET, sizeof(savedResVec));
    const int savedUnlim = *(const int*)(w + WORLD_UNLIMITED_MONEY_OFFSET);
    *(int*)(w + WORLD_UNLIMITED_MONEY_OFFSET) = 1;

    std::vector<BYTE> resItems(4u * RESEARCH_ITEM_STRIDE, 0u);
    BYTE* it3 = resItems.data() + 3u * RESEARCH_ITEM_STRIDE;
    it3[RESEARCH_ITEM_AVAILABLE_OFFSET] = 1u;
    *(float*)(it3 + RESEARCH_ITEM_PROGRESS_OFFSET) = 0.742f;
    *(BYTE**)(w + WORLD_RESEARCH_VEC_BEGIN_OFFSET) = resItems.data();
    *(BYTE**)(w + WORLD_RESEARCH_VEC_BEGIN_OFFSET + 8u) = resItems.data() + resItems.size();
    *(BYTE**)(w + WORLD_RESEARCH_VEC_BEGIN_OFFSET + 16u) = resItems.data() + resItems.size();

    std::vector<BYTE> wire(16384u, 0u);
    size_t wireSize = 0u;
    const bool built = VehicleSoftSync_BuildPacketForTest(wire.data(), wire.size(), &wireSize, false);
    *(float*)(it3 + RESEARCH_ITEM_PROGRESS_OFFSET) = 0.791f;
    if (built) VehicleSoftSync_RefreshCommandTreasury(wire.data(), wireSize);
    *(float*)(it3 + RESEARCH_ITEM_PROGRESS_OFFSET) = 0.610f;
    const unsigned long long beforeResUpd = VehicleSoftSync_GetResearchUpdatedForTest();
    const bool applied = built && VehicleSoftSync_ApplyCommand(wire.data(), wireSize);
    const float syncedProg = *(const float*)(it3 + RESEARCH_ITEM_PROGRESS_OFFSET);

    memcpy(w + WORLD_RESEARCH_VEC_BEGIN_OFFSET, savedResVec, sizeof(savedResVec));
    *(int*)(w + WORLD_UNLIMITED_MONEY_OFFSET) = savedUnlim;
    TwoStates_SetMode(savedTsMode);
    return applied &&
           fabsf(syncedProg - 0.791f) <= 1e-4f &&
           VehicleSoftSync_GetResearchUpdatedForTest() == beforeResUpd + 1ULL;
}

static bool VerifyV39Pass2ReservationAndContainerCargoZero(const BYTE* mockWorld, unsigned fuelHash)
{
    std::vector<BYTE> containerType(0x400u, 0u);
    *(int32_t*)(containerType.data() + VEH_TYPE_CATEGORY_OFFSET) = 9;
    std::vector<BYTE> contVeh(0x2000u, 0u);
    *(uint32_t*)(contVeh.data() + VEH_ID_OFFSET) = 901u;
    *(int32_t*)(contVeh.data() + VEH_ORBIT_INDEX_OFFSET) = -1;
    *(int32_t*)(contVeh.data() + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
    *(float*)(contVeh.data() + VEH_ROCKET_PROGRESS_OFFSET) = 1.0f;
    *(BYTE**)(contVeh.data() + VEH_TYPE_PTR_OFFSET) = containerType.data();

    const char* kAshName = "ash_waste_test";
    std::vector<BYTE> cargoEntries(2u * CARGO_ENTRY_SIZE, 0u);
    *(const char**)(cargoEntries.data()) = "fuel";
    *(float*)(cargoEntries.data() + CARGO_AMOUNT_OFFSET) = 2.0f;
    *(const char**)(cargoEntries.data() + CARGO_ENTRY_SIZE) = kAshName;
    *(float*)(cargoEntries.data() + CARGO_ENTRY_SIZE + CARGO_AMOUNT_OFFSET) = 4.25f;
    *(BYTE**)(contVeh.data() + VEH_CARGO_OFFSET) = cargoEntries.data();
    *(BYTE**)(contVeh.data() + VEH_CARGO_OFFSET + 8u) = cargoEntries.data() + cargoEntries.size();
    *(BYTE**)(contVeh.data() + VEH_CARGO_OFFSET + 16u) = cargoEntries.data() + cargoEntries.size();

    VehicleSoftSyncEntry hostCont = {};
    hostCont.vehicleId = 901u;
    hostCont.currentBldId = -1;
    hostCont.speed = 0.0f;
    hostCont.cargoCount = 1u;
    hostCont.cargoResHash[0] = fuelHash;
    hostCont.cargoAmount[0] = 2.5f;
    float driftSq = 0.0f, postDriftSq = 0.0f;
    SyncSingleVehicleEntry(mockWorld, contVeh.data(), hostCont, driftSq, postDriftSq);
    if (fabsf(*(const float*)(cargoEntries.data() + CARGO_AMOUNT_OFFSET) - 2.5f) > 1e-4f ||
        fabsf(*(const float*)(cargoEntries.data() + CARGO_ENTRY_SIZE + CARGO_AMOUNT_OFFSET)) > 1e-4f) {
        return false;
    }

    if (!g_exeBase) return true;
    BYTE* w = g_exeBase + WORLD_RVA;
    uintptr_t savedVehVec[3] = {};
    memcpy(savedVehVec, w + WORLD_VEHICLES_OFFSET, sizeof(savedVehVec));
    std::vector<BYTE> pool(24u * 0x2000u, 0u);
    std::vector<BYTE> depotBld(BUILDING_STRUCT_BYTES, 0u);
    *(float*)(depotBld.data() + BLD_PROGRESS_OFFSET) = 1.0f;
    std::vector<BYTE*> ptrs(24u, nullptr);
    for (size_t i = 0; i < 24u; ++i) {
        BYTE* v = pool.data() + i * 0x2000u;
        *(uint32_t*)(v + VEH_ID_OFFSET) = static_cast<uint32_t>(1200u + i);
        *(int32_t*)(v + VEH_ORBIT_INDEX_OFFSET) = -1;
        *(int32_t*)(v + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
        *(float*)(v + VEH_ROCKET_PROGRESS_OFFSET) = 1.0f;
        if (i < 20u) {
            *(float*)(v + VEH_SPEED_OFFSET) = 18.0f;
        } else if (i < 22u) {
            *(BYTE**)(v + VEH_STOPPED_BLD_OFFSET) = depotBld.data();
        } else {
            *(BYTE**)(v + VEH_TYPE_PTR_OFFSET) = containerType.data();
        }
        ptrs[i] = v;
    }
    *(BYTE***)(w + WORLD_VEHICLES_OFFSET) = ptrs.data();
    *(BYTE***)(w + WORLD_VEHICLES_OFFSET + 8u) = ptrs.data() + ptrs.size();
    g_rollingCursor = 0u;
    g_parkedRollingCursor = 0u;

    std::vector<BYTE> wire(16384u, 0u);
    size_t wireSize = 0u;
    const bool ok = VehicleSoftSync_BuildPacketForTest(wire.data(), wire.size(), &wireSize, true);
    memcpy(w + WORLD_VEHICLES_OFFSET, savedVehVec, sizeof(savedVehVec));
    if (!ok) return false;
    const VehicleSoftSyncMsg* msg = reinterpret_cast<const VehicleSoftSyncMsg*>(wire.data());
    unsigned pass2Count = 0u;
    for (unsigned i = 0; i < msg->count; ++i) {
        if (msg->entries[i].vehicleId >= 1220u) ++pass2Count;
    }
    return msg->count == SOFT_SYNC_BATCH_MAX && pass2Count == kParkedBatchReserveMax;
}

static bool VerifyV39CoStopsStreakAndDepartedBayHeal(const BYTE* mockWorld)
{
    std::vector<BYTE> roadType(0x400u, 0u);
    *(int32_t*)(roadType.data() + VEH_TYPE_CATEGORY_OFFSET) = 1;
    std::vector<BYTE> homeCo(BUILDING_STRUCT_BYTES, 0u);
    std::vector<BYTE> siteBld(BUILDING_STRUCT_BYTES, 0u);
    *(int*)homeCo.data() = 82;
    *(float*)(homeCo.data() + OBJ_POS_OFFSET) = 420.0f;
    *(float*)(homeCo.data() + OBJ_POS_OFFSET + 8u) = 520.0f;
    *(int*)siteBld.data() = 1486;
    *(float*)(siteBld.data() + OBJ_POS_OFFSET) = 720.0f;
    *(float*)(siteBld.data() + OBJ_POS_OFFSET + 8u) = 820.0f;

    std::vector<BYTE> coVeh(0x2000u, 0u);
    std::vector<BYTE> stopRecs(3u * VEH_STOP_RECORD_STRIDE, 0u);
    BYTE* stopPtrs[3] = { homeCo.data(), siteBld.data(), homeCo.data() };
    BYTE* v = coVeh.data();
    *(uint32_t*)(v + VEH_ID_OFFSET) = 31u;
    *(int32_t*)(v + VEH_ORBIT_INDEX_OFFSET) = -1;
    *(int32_t*)(v + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
    *(float*)(v + VEH_ROCKET_PROGRESS_OFFSET) = 1.0f;
    *(BYTE**)(v + VEH_TYPE_PTR_OFFSET) = roadType.data();
    *(BYTE**)(v + VEH_HOME_OFFSET) = homeCo.data();
    *(BYTE**)(v + VEH_STOPS_LIST_OFFSET) = stopRecs.data();
    *(BYTE**)(v + VEH_STOPS_LIST_OFFSET + 8u) = stopRecs.data() + stopRecs.size();
    *(BYTE***)(v + VEH_STOP_BLD_PTR_VEC_OFF) = stopPtrs;
    *(BYTE***)(v + VEH_STOP_BLD_PTR_VEC_OFF + 8u) = stopPtrs + 3;
    *(int*)(v + VEH_SCHED_IDX_OFFSET) = 1;
    *(BYTE**)(v + VEH_BAY_TARGET_BLD_OFFSET) = siteBld.data();
    *(uint8_t*)(v + VEH_BAY_ARRIVED_FLAG_OFFSET) = 1u;
    siteBld[BLD_BAY_STATE_BEGIN_OFFSET + 2u] = 1u;
    *(BYTE**)(siteBld.data() + BLD_BAY_VEH_BEGIN_OFFSET + 2u * sizeof(BYTE*)) = v;
    InitMockSoftSyncVehicleNodes(v, 700.0f, 10.0f, 800.0f);

    unsigned char savedDtorStub[12] = {};
    const bool hasMockExe = (g_exeBase != nullptr);
    g_mockCargoHalfDtorCalls = 0;
    if (hasMockExe) {
        memcpy(savedDtorStub, g_exeBase + CARGO_HALF_DTOR_RVA, sizeof(savedDtorStub));
        void* fn = reinterpret_cast<void*>(&MockCargoHalfDtorForTest);
        g_exeBase[CARGO_HALF_DTOR_RVA + 0] = 0x48u;
        g_exeBase[CARGO_HALF_DTOR_RVA + 1] = 0xB8u;
        memcpy(g_exeBase + CARGO_HALF_DTOR_RVA + 2, &fn, 8);
        g_exeBase[CARGO_HALF_DTOR_RVA + 10] = 0xFFu;
        g_exeBase[CARGO_HALF_DTOR_RVA + 11] = 0xE0u;
    }

    VehicleSoftSyncEntry hostIdle = {};
    hostIdle.vehicleId = 31u;
    hostIdle.currentBldId = 82;
    hostIdle.currentBldPosX = 420.0f;
    hostIdle.currentBldPosZ = 520.0f;
    hostIdle.scheduleIdx = -1;
    hostIdle.speed = 0.0f;
    hostIdle.flags = VSS_ENTRY_FLAG_HAS_STOP_COUNT | VSS_ENTRY_FLAG_EMPTY_STOPS;
    hostIdle.pos[0] = 420.0f;
    hostIdle.pos[1] = 10.0f;
    hostIdle.pos[2] = 520.0f;

    std::vector<BYTE> mockCoRoadSeg(0x200u, 0u);
    BYTE* coOccSegs[1] = { mockCoRoadSeg.data() };
    *(BYTE**)(v + VEH_ACTIVE_NET_SEG_OFFSET) = mockCoRoadSeg.data();
    *(void**)(mockCoRoadSeg.data() + ROAD_SEG_CACHED_VEH_PTR_OFF) = v;
    *(BYTE***)(v + VEH_ROAD_OCC_SEGS_BEGIN_OFF) = coOccSegs;
    *(BYTE***)(v + VEH_ROAD_OCC_SEGS_END_OFF) = coOccSegs + 1;
    *(float*)(v + VEH_ROAD_SEG_ACCUM_OFFSET) = 6.5f;

    float dSq = 0.0f, pSq = 0.0f;
    AdvanceOrClearCoIdleHomeStreak(31u, false);
    SyncSingleVehicleEntry(mockWorld, v, hostIdle, dSq, pSq);
    const bool heldBefore2 = (VehicleSoftSync_GetCoIdleHomeStreakForTest(31u) == 1u &&
                              ReadValidatedVehicleStops(v) == 3 &&
                              *(const BYTE* const*)(v + VEH_ACTIVE_NET_SEG_OFFSET) == mockCoRoadSeg.data());
    SyncSingleVehicleEntry(mockWorld, v, hostIdle, dSq, pSq);
    if (hasMockExe) {
        memcpy(g_exeBase + CARGO_HALF_DTOR_RVA, savedDtorStub, sizeof(savedDtorStub));
    }
    if (!heldBefore2 ||
        (hasMockExe && g_mockCargoHalfDtorCalls != 6) ||
        ReadValidatedVehicleStops(v) != 0 ||
        *(const BYTE* const*)(v + VEH_CUR_BLD_OFFSET) != homeCo.data() ||
        *(const int*)(v + VEH_SCHED_IDX_OFFSET) != -1 ||
        *(const void* const*)(v + VEH_ACTIVE_NET_SEG_OFFSET) != nullptr ||
        *(const void* const*)(mockCoRoadSeg.data() + ROAD_SEG_CACHED_VEH_PTR_OFF) != nullptr ||
        *(const uintptr_t*)(v + VEH_ROAD_OCC_SEGS_BEGIN_OFF) != *(const uintptr_t*)(v + VEH_ROAD_OCC_SEGS_END_OFF) ||
        *(const float*)(v + VEH_ROAD_SEG_ACCUM_OFFSET) != 0.0f ||
        siteBld[BLD_BAY_STATE_BEGIN_OFFSET + 2u] != 0u ||
        *(const BYTE* const*)(siteBld.data() + BLD_BAY_VEH_BEGIN_OFFSET + 2u * sizeof(BYTE*)) != nullptr ||
        fabsf(*(const float*)(v + VEH_POS_OFFSET) - 420.0f) > 1e-3f) {
        return false;
    }

    // Departed-Host (> 90 ticks) streak heal when Client remained latched on siteBld + bay slot 0.
    const unsigned long long savedStep = Determinism_StepCount();
    *(BYTE**)(v + VEH_STOPS_LIST_OFFSET + 8u) = stopRecs.data() + stopRecs.size();
    *(BYTE***)(v + VEH_STOP_BLD_PTR_VEC_OFF + 8u) = stopPtrs + 3;
    *(BYTE**)(v + VEH_CUR_BLD_OFFSET) = siteBld.data();
    *(BYTE**)(v + VEH_BAY_TARGET_BLD_OFFSET) = siteBld.data();
    *(uint8_t*)(v + VEH_BAY_ARRIVED_FLAG_OFFSET) = 1u;
    siteBld[BLD_BAY_STATE_BEGIN_OFFSET] = 1u;
    *(BYTE**)(siteBld.data() + BLD_BAY_VEH_BEGIN_OFFSET) = v;
    *(int*)(v + VEH_SCHED_IDX_OFFSET) = 1;
    InitMockSoftSyncVehicleNodes(v, 720.0f, 10.0f, 820.0f);

    VehicleSoftSyncEntry departed = {};
    departed.vehicleId = 182u;
    *(uint32_t*)(v + VEH_ID_OFFSET) = 182u;
    departed.currentBldId = -1;
    departed.scheduleIdx = 2;
    departed.speed = 14.0f;
    departed.flags = VSS_ENTRY_FLAG_HAS_STOP_COUNT;
    departed.pos[0] = 600.0f;
    departed.pos[1] = 10.0f;
    departed.pos[2] = 650.0f;

    UpdateDockedMismatchStreakTicks(182u, false);
    Determinism_SetStepCountForTest(200ULL);
    SyncSingleVehicleEntry(mockWorld, v, departed, dSq, pSq);
    const bool blockedPreStreak = (*(const int*)(v + VEH_SCHED_IDX_OFFSET) == 1);
    Determinism_SetStepCountForTest(295ULL);
    SyncSingleVehicleEntry(mockWorld, v, departed, dSq, pSq);
    Determinism_SetStepCountForTest(savedStep);
    return blockedPreStreak &&
           *(const int*)(v + VEH_SCHED_IDX_OFFSET) == 2 &&
           *(const BYTE* const*)(v + VEH_CUR_BLD_OFFSET) == nullptr &&
           *(const BYTE* const*)(v + VEH_BAY_TARGET_BLD_OFFSET) == nullptr &&
           siteBld[BLD_BAY_STATE_BEGIN_OFFSET] == 0u &&
           *(const BYTE* const*)(siteBld.data() + BLD_BAY_VEH_BEGIN_OFFSET) == nullptr &&
           fabsf(*(const float*)(v + VEH_POS_OFFSET) - 600.0f) <= 1e-3f;
}

bool VehicleSoftSync_TestV39ResearchCoStopsAndContainers()
{
    std::vector<BYTE> mockWorld(0x20000u, 0u);
    std::vector<BYTE> resTable(WORLD_RESOURCE_STRIDE, 0u);
    char* resFuel = reinterpret_cast<char*>(resTable.data());
    strcpy_s(resFuel, 32, "fuel");
    *(BYTE**)(mockWorld.data() + WORLD_RESOURCES_OFFSET) = resTable.data();
    *(BYTE**)(mockWorld.data() + WORLD_RESOURCES_OFFSET + 8u) = resTable.data() + resTable.size();

    return VerifyV39ResearchWireAndUrgentPacing() &&
           VerifyV39Pass2ReservationAndContainerCargoZero(mockWorld.data(), HashResourceName(resFuel)) &&
           VerifyV39CoStopsStreakAndDepartedBayHeal(mockWorld.data());
}

static long g_mockClearPathCalls = 0;

static void __fastcall MockClearPathNodesForTest(void* vehPtr)
{
    ++g_mockClearPathCalls;
    BYTE* v = reinterpret_cast<BYTE*>(vehPtr);
    *(uintptr_t*)(v + 0x7C0u) = *(const uintptr_t*)(v + 0x7B8u);
}

static bool VerifyDuplicateStopAndNonRoadSchedHeal(const BYTE* mockWorld, BYTE* veh,
                                                   const VehicleSoftSyncEntry& hostEntry,
                                                   BYTE* stopBld0, BYTE* stopBld1, BYTE* stopBld2,
                                                   BYTE* dummyPathBuf)
{
    struct ScopedStopBldVecRestore {
        BYTE* v;
        uintptr_t savedB;
        uintptr_t savedE;
        explicit ScopedStopBldVecRestore(BYTE* vehPtr)
            : v(vehPtr),
              savedB(*(const uintptr_t*)(vehPtr + VEH_STOP_BLD_PTR_VEC_OFF)),
              savedE(*(const uintptr_t*)(vehPtr + VEH_STOP_BLD_PTR_VEC_OFF + 8u)) {}
        ~ScopedStopBldVecRestore()
        {
            *(uintptr_t*)(v + VEH_STOP_BLD_PTR_VEC_OFF) = savedB;
            *(uintptr_t*)(v + VEH_STOP_BLD_PTR_VEC_OFF + 8u) = savedE;
        }
    } restoreStopBlds(veh);

    float driftSq = 0.0f;
    float postDriftSq = 0.0f;

    // 1. Duplicate-stop route {bld0, bld1, bld0} at idx=2: target==nullptr AND +0x5E8/+0x700 cleared
    BYTE* dupBldVec[3] = { stopBld0, stopBld1, stopBld0 };
    *(BYTE***)(veh + VEH_STOP_BLD_PTR_VEC_OFF) = dupBldVec;
    *(BYTE***)(veh + VEH_STOP_BLD_PTR_VEC_OFF + 8) = dupBldVec + 3;
    *(int*)(veh + VEH_SCHED_IDX_OFFSET) = 1;
    *(int32_t*)(veh + kVehPathNodeIdxOffset) = 5;
    *(BYTE**)(veh + VEH_TARGET_STOP_BLD_OFF) = stopBld1;
    *(BYTE**)(veh + kVehPrevStopBldOffset) = stopBld1;
    SyncSingleVehicleEntry(mockWorld, veh, hostEntry, driftSq, postDriftSq);
    if (*(const int*)(veh + VEH_SCHED_IDX_OFFSET) != 2 ||
        *(const int32_t*)(veh + kVehPathNodeIdxOffset) != 0 ||
        *(const BYTE* const*)(veh + VEH_TARGET_STOP_BLD_OFF) != nullptr ||
        *(const BYTE* const*)(veh + kVehPrevStopBldOffset) != nullptr) {
        return false;
    }

    // 2. Non-road category (cat=7 ship, roadMode=0): refuses corridor lock (+0xC80 != nullptr) and
    //    duplicate target==nullptr, and retargets +0x698/+0x610/+0x66C/+0x668 without wiping +0x6A0!
    std::vector<BYTE> shipTypeBuf(0x400u, 0);
    *(int32_t*)(shipTypeBuf.data() + VEH_TYPE_CATEGORY_OFFSET) = 7;
    *(BYTE**)(veh + VEH_TYPE_PTR_OFFSET) = shipTypeBuf.data();
    *(uint8_t*)(veh + VEH_IS_RAIL_FLAG_OFFSET) = 0u;
    *(uint8_t*)(veh + VEH_REVERSE_NEEDED_FLAG_OFFSET) = 0u;
    *(BYTE**)(veh + kVehTaskNodesBeginOffset) = dummyPathBuf;
    *(BYTE**)(veh + kVehTaskNodesEndOffset) = dummyPathBuf + 32u;
    *(int*)(veh + VEH_SCHED_IDX_OFFSET) = 0;
    SyncSingleVehicleEntry(mockWorld, veh, hostEntry, driftSq, postDriftSq);
    if (*(const int*)(veh + VEH_SCHED_IDX_OFFSET) != 0) return false;

    BYTE* uniqBldVec[3] = { stopBld0, stopBld1, stopBld2 };
    *(BYTE***)(veh + VEH_STOP_BLD_PTR_VEC_OFF) = uniqBldVec;
    *(BYTE***)(veh + VEH_STOP_BLD_PTR_VEC_OFF + 8) = uniqBldVec + 3;
    *(BYTE**)(veh + VEH_CORRIDOR_LOCK_BLD_OFFSET) = stopBld1;
    SyncSingleVehicleEntry(mockWorld, veh, hostEntry, driftSq, postDriftSq);
    *(BYTE**)(veh + VEH_CORRIDOR_LOCK_BLD_OFFSET) = nullptr;
    if (*(const int*)(veh + VEH_SCHED_IDX_OFFSET) != 0) return false;

    SyncSingleVehicleEntry(mockWorld, veh, hostEntry, driftSq, postDriftSq);
    *(BYTE**)(veh + VEH_TYPE_PTR_OFFSET) = nullptr;
    return *(const int*)(veh + VEH_SCHED_IDX_OFFSET) == 2 &&
           *(const BYTE* const*)(veh + VEH_TARGET_STOP_BLD_OFF) == stopBld2 &&
           *(const uintptr_t*)(veh + kVehTaskNodesEndOffset) == (uintptr_t)(dummyPathBuf + 32u) &&
           *(const uint8_t*)(veh + VEH_REVERSE_NEEDED_FLAG_OFFSET) == 0u;
}

static bool VerifyBlockedScheduleIdxHealCases(const BYTE* mockWorld, BYTE* veh,
                                              const VehicleSoftSyncEntry& hostEntry,
                                              BYTE* stopBld0, BYTE* stopBld2,
                                              BYTE* linkVeh, BYTE* railSeg)
{
    float driftSq = 0.0f;
    float postDriftSq = 0.0f;

    // 1. Out-of-bounds scheduleIdx (3 >= stopCount 3) must NOT mutate scheduleIdx or corridor lock
    *(int*)(veh + VEH_SCHED_IDX_OFFSET) = 0;
    *(BYTE**)(veh + VEH_TARGET_STOP_BLD_OFF) = stopBld0;
    *(BYTE**)(veh + VEH_CORRIDOR_LOCK_BLD_OFFSET) = stopBld2;
    *(void**)(stopBld2 + BLD_CORRIDOR_LOCK_VEH_OFFSET) = veh;
    VehicleSoftSyncEntry oob = hostEntry;
    oob.scheduleIdx = 3;
    SyncSingleVehicleEntry(mockWorld, veh, oob, driftSq, postDriftSq);
    const bool oobPreserved = (*(const int*)(veh + VEH_SCHED_IDX_OFFSET) == 0 &&
                               *(const BYTE* const*)(veh + VEH_TARGET_STOP_BLD_OFF) == stopBld0 &&
                               *(const BYTE* const*)(veh + VEH_CORRIDOR_LOCK_BLD_OFFSET) == stopBld2 &&
                               *(const void* const*)(stopBld2 + BLD_CORRIDOR_LOCK_VEH_OFFSET) == veh);
    *(BYTE**)(veh + VEH_CORRIDOR_LOCK_BLD_OFFSET) = nullptr;
    *(void**)(stopBld2 + BLD_CORRIDOR_LOCK_VEH_OFFSET) = nullptr;
    if (!oobPreserved) return false;

    // 2. Arrived/waiting bay-docked (+0x528 with +0xD59/+0xD58), parent/coupled (+0x398/+0x4A0),
    //    cur/stoppedAtBld (+0x4F0/+0x530), non-canonical +0x528/+0xC80, railCurSeg (+0x798),
    //    and airborne heli (+0x1A9C) must refuse immediate pre-streak heal.
    *(BYTE**)(veh + VEH_BAY_TARGET_BLD_OFFSET) = stopBld2;
    *(uint8_t*)(veh + VEH_BAY_ARRIVED_FLAG_OFFSET) = 1u;
    SyncSingleVehicleEntry(mockWorld, veh, hostEntry, driftSq, postDriftSq);
    *(uint8_t*)(veh + VEH_BAY_ARRIVED_FLAG_OFFSET) = 0u;
    *(BYTE**)(veh + VEH_BAY_TARGET_BLD_OFFSET) = nullptr;
    if (*(const int*)(veh + VEH_SCHED_IDX_OFFSET) != 0) return false;

    struct PtrGuardCase {
        unsigned offset;
        BYTE* target;
    };
    const PtrGuardCase ptrGuards[] = {
        { VEH_BAY_TARGET_BLD_OFFSET, reinterpret_cast<BYTE*>(static_cast<uintptr_t>(0x3000u)) },
        { VEH_CUR_BLD_OFFSET, stopBld2 },
        { VEH_STOPPED_BLD_OFFSET, stopBld2 },
        { VEH_CORRIDOR_LOCK_BLD_OFFSET, reinterpret_cast<BYTE*>(static_cast<uintptr_t>(0x3000u)) },
        { VEH_PARENT_PTR_OFFSET, linkVeh },
        { VEH_LINK_PTR_OFFSET, linkVeh },
        { VEH_RAIL_CUR_SEG_OFFSET, railSeg },
    };
    for (const PtrGuardCase& g : ptrGuards) {
        *(BYTE**)(veh + g.offset) = g.target;
        SyncSingleVehicleEntry(mockWorld, veh, hostEntry, driftSq, postDriftSq);
        *(BYTE**)(veh + g.offset) = nullptr;
        if (*(const int*)(veh + VEH_SCHED_IDX_OFFSET) != 0) return false;
    }

    *(int32_t*)(veh + VEH_HELI_FLIGHT_STATE_OFF) = 3;
    SyncSingleVehicleEntry(mockWorld, veh, hostEntry, driftSq, postDriftSq);
    *(int32_t*)(veh + VEH_HELI_FLIGHT_STATE_OFF) = 0;
    if (*(const int*)(veh + VEH_SCHED_IDX_OFFSET) != 0) return false;

    // 3. Approaching road vehicle (+0x528 != nullptr, +0xD58 == 0, +0xD59 == 0) is NOT bay-docked:
    //    heals scheduleIdx immediately, cleans building bay back-pointer, and snaps position!
    InitMockSoftSyncVehicleNodes(veh, 100.0f, 10.0f, 200.0f);
    *(BYTE**)(veh + VEH_BAY_TARGET_BLD_OFFSET) = stopBld0;
    *(int32_t*)(veh + VEH_BAY_SLOT_IDX_OFFSET) = 1;
    stopBld0[BLD_BAY_STATE_BEGIN_OFFSET + 1u] = 1u;
    *(BYTE**)(stopBld0 + BLD_BAY_VEH_BEGIN_OFFSET + 1u * sizeof(BYTE*)) = veh;
    SyncSingleVehicleEntry(mockWorld, veh, hostEntry, driftSq, postDriftSq);
    const bool approachHealed =
        (*(const int*)(veh + VEH_SCHED_IDX_OFFSET) == 2 &&
         *(const BYTE* const*)(veh + VEH_BAY_TARGET_BLD_OFFSET) == nullptr &&
         *(const int32_t*)(veh + VEH_BAY_SLOT_IDX_OFFSET) == -1 &&
         stopBld0[BLD_BAY_STATE_BEGIN_OFFSET + 1u] == 0u &&
         *(const BYTE* const*)(stopBld0 + BLD_BAY_VEH_BEGIN_OFFSET + 1u * sizeof(BYTE*)) == nullptr &&
         fabsf(*(const float*)(veh + VEH_POS_OFFSET) - 180.0f) <= 1e-3f);
    *(int*)(veh + VEH_SCHED_IDX_OFFSET) = 0;
    return approachHealed;
}

static bool VerifyCorridorReleaseAndActivePathSnapCases(const BYTE* mockWorld, BYTE* veh,
                                                        const VehicleSoftSyncEntry& hostEntry,
                                                        BYTE* stopBld1, BYTE* stopBld2,
                                                        BYTE* linkVeh, BYTE* dummyPathBuf)
{
    std::vector<BYTE> roadTypeBuf(0x400u, 0);
    *(int32_t*)(roadTypeBuf.data() + VEH_TYPE_CATEGORY_OFFSET) = 1;
    *(BYTE**)(veh + VEH_TYPE_PTR_OFFSET) = roadTypeBuf.data();

    struct CorridorCase {
        void* selfRef;
        void* initialBldOwner;
        void* expectedBldOwner;
    };
    alignas(8) uint64_t selfToken = 0u;
    const CorridorCase corridorCases[3] = {
        { nullptr, veh, nullptr },         // owned directly by v
        { &selfToken, &selfToken, nullptr }, // owned by *(v + 0x390) self-ref token
        { &selfToken, linkVeh, linkVeh },  // owned by another vehicle -> must NOT clobber!
    };
    for (const CorridorCase& cc : corridorCases) {
        float driftSq = 0.0f, postDriftSq = 0.0f;
        InitMockSoftSyncVehicleNodes(veh, 100.0f, 10.0f, 200.0f);
        *(int*)(veh + VEH_SCHED_IDX_OFFSET) = 0;
        *(int32_t*)(veh + kVehPathNodeIdxOffset) = 3;
        *(BYTE**)(veh + kVehPrevStopBldOffset) = stopBld1;
        *(void**)(veh + kVehSelfRefPtrOffset) = cc.selfRef;
        *(BYTE**)(veh + VEH_CORRIDOR_LOCK_BLD_OFFSET) = stopBld1;
        *(void**)(stopBld1 + BLD_CORRIDOR_LOCK_VEH_OFFSET) = cc.initialBldOwner;
        SyncSingleVehicleEntry(mockWorld, veh, hostEntry, driftSq, postDriftSq);
        if (*(const int*)(veh + VEH_SCHED_IDX_OFFSET) != 2 ||
            *(const BYTE* const*)(veh + VEH_TARGET_STOP_BLD_OFF) != stopBld2 ||
            *(const BYTE* const*)(veh + kVehPrevStopBldOffset) != nullptr ||
            *(const int32_t*)(veh + kVehPathNodeIdxOffset) != 0 ||
            *(const void* const*)(veh + VEH_CORRIDOR_LOCK_BLD_OFFSET) != nullptr ||
            *(const void* const*)(stopBld1 + BLD_CORRIDOR_LOCK_VEH_OFFSET) != cc.expectedBldOwner ||
            fabsf(*(const float*)(veh + VEH_POS_OFFSET) - 180.0f) > 1e-3f) {
            *(void**)(veh + kVehSelfRefPtrOffset) = nullptr;
            *(BYTE**)(veh + VEH_TYPE_PTR_OFFSET) = nullptr;
            return false;
        }
    }
    *(void**)(veh + kVehSelfRefPtrOffset) = nullptr;
    *(void**)(stopBld1 + BLD_CORRIDOR_LOCK_VEH_OFFSET) = nullptr;

    // Bug B1: matching scheduleIdx == 2 with active road path & dist=80m >= 50m clears path + snaps cleanly!
    InitMockSoftSyncVehicleNodes(veh, 100.0f, 10.0f, 200.0f);
    *(BYTE**)(veh + kVehTaskNodesBeginOffset) = dummyPathBuf;
    *(BYTE**)(veh + kVehTaskNodesEndOffset) = dummyPathBuf + 32u;
    *(BYTE**)(veh + VEH_WAYPOINTS_BEGIN_OFFSET) = dummyPathBuf + 32u;
    *(BYTE**)(veh + VEH_WAYPOINTS_END_OFFSET) = dummyPathBuf + 64u;
    *(int32_t*)(veh + kVehPathNodeIdxOffset) = 2;
    *(int32_t*)(veh + VEH_WAYPOINT_INDEX_OFFSET) = 3;
    *(uint8_t*)(veh + kVehRepathFlagOffset) = 0u;
    *(float*)(veh + kVehRepathTimerOffset) = 5.0f;
    *(BYTE**)(veh + VEH_CORRIDOR_LOCK_BLD_OFFSET) = stopBld1;
    *(void**)(stopBld1 + BLD_CORRIDOR_LOCK_VEH_OFFSET) = veh;
    const unsigned long long snapBefore = g_vssDiag.posSnapped;
    const unsigned long long catchupBefore = g_vssDiag.activePathCatchups;
    float driftSq = 0.0f, postDriftSq = 0.0f;
    SyncSingleVehicleEntry(mockWorld, veh, hostEntry, driftSq, postDriftSq);
    *(BYTE**)(veh + VEH_TYPE_PTR_OFFSET) = nullptr;
    return g_vssDiag.posSnapped == snapBefore + 1ULL &&
           g_vssDiag.activePathCatchups == catchupBefore &&
           *(const uintptr_t*)(veh + kVehTaskNodesBeginOffset) == *(const uintptr_t*)(veh + kVehTaskNodesEndOffset) &&
           *(const uintptr_t*)(veh + VEH_WAYPOINTS_BEGIN_OFFSET) == *(const uintptr_t*)(veh + VEH_WAYPOINTS_END_OFFSET) &&
           *(const int32_t*)(veh + kVehPathNodeIdxOffset) == 0 &&
           *(const int32_t*)(veh + VEH_WAYPOINT_INDEX_OFFSET) == 0 &&
           *(const uint8_t*)(veh + kVehRepathFlagOffset) == 1u &&
           fabsf(*(const float*)(veh + kVehRepathTimerOffset) - (-1.0f)) <= 1e-4f &&
           *(const void* const*)(veh + VEH_CORRIDOR_LOCK_BLD_OFFSET) == nullptr &&
           *(const void* const*)(stopBld1 + BLD_CORRIDOR_LOCK_VEH_OFFSET) == nullptr &&
           fabsf(*(const float*)(veh + VEH_POS_OFFSET) - 180.0f) <= 1e-3f &&
           postDriftSq <= 1e-4f;
}

static bool VerifyEmptyScheduleIdxHealCases(const BYTE* mockWorld, BYTE* veh,
                                            BYTE* linkVeh, BYTE* dummyPathBuf)
{
    const uintptr_t savedRecB = *(const uintptr_t*)(veh + VEH_STOPS_LIST_OFFSET);
    const uintptr_t savedRecE = *(const uintptr_t*)(veh + VEH_STOPS_LIST_OFFSET + 8u);
    const uintptr_t savedBldB = *(const uintptr_t*)(veh + VEH_STOP_BLD_PTR_VEC_OFF);
    const uintptr_t savedBldE = *(const uintptr_t*)(veh + VEH_STOP_BLD_PTR_VEC_OFF + 8u);
    const uintptr_t savedPathB = *(const uintptr_t*)(veh + kVehTaskNodesBeginOffset);
    const uintptr_t savedPathE = *(const uintptr_t*)(veh + kVehTaskNodesEndOffset);
    const uintptr_t savedWpB = *(const uintptr_t*)(veh + VEH_WAYPOINTS_BEGIN_OFFSET);
    const uintptr_t savedWpE = *(const uintptr_t*)(veh + VEH_WAYPOINTS_END_OFFSET);
    BYTE* const savedLine = *(BYTE* const*)(veh + VEH_ASSIGNED_LINE_PTR_OFF);
    BYTE* const savedTarget = *(BYTE* const*)(veh + VEH_TARGET_STOP_BLD_OFF);
    BYTE* const savedParent = *(BYTE* const*)(veh + VEH_PARENT_PTR_OFFSET);
    const int savedSched = *(const int*)(veh + VEH_SCHED_IDX_OFFSET);

    auto restoreVeh = [&]() {
        *(uintptr_t*)(veh + VEH_STOPS_LIST_OFFSET) = savedRecB;
        *(uintptr_t*)(veh + VEH_STOPS_LIST_OFFSET + 8u) = savedRecE;
        *(uintptr_t*)(veh + VEH_STOP_BLD_PTR_VEC_OFF) = savedBldB;
        *(uintptr_t*)(veh + VEH_STOP_BLD_PTR_VEC_OFF + 8u) = savedBldE;
        *(uintptr_t*)(veh + kVehTaskNodesBeginOffset) = savedPathB;
        *(uintptr_t*)(veh + kVehTaskNodesEndOffset) = savedPathE;
        *(uintptr_t*)(veh + VEH_WAYPOINTS_BEGIN_OFFSET) = savedWpB;
        *(uintptr_t*)(veh + VEH_WAYPOINTS_END_OFFSET) = savedWpE;
        *(BYTE**)(veh + VEH_ASSIGNED_LINE_PTR_OFF) = savedLine;
        *(BYTE**)(veh + VEH_TARGET_STOP_BLD_OFF) = savedTarget;
        *(BYTE**)(veh + VEH_PARENT_PTR_OFFSET) = savedParent;
        *(int*)(veh + VEH_SCHED_IDX_OFFSET) = savedSched;
    };

    *(BYTE**)(veh + VEH_STOPS_LIST_OFFSET) = nullptr;
    *(BYTE**)(veh + VEH_STOPS_LIST_OFFSET + 8) = nullptr;
    *(BYTE**)(veh + VEH_STOP_BLD_PTR_VEC_OFF) = nullptr;
    *(BYTE**)(veh + VEH_STOP_BLD_PTR_VEC_OFF + 8) = nullptr;
    *(BYTE**)(veh + kVehTaskNodesBeginOffset) = nullptr;
    *(BYTE**)(veh + kVehTaskNodesEndOffset) = nullptr;
    *(BYTE**)(veh + VEH_WAYPOINTS_BEGIN_OFFSET) = nullptr;
    *(BYTE**)(veh + VEH_WAYPOINTS_END_OFFSET) = nullptr;
    *(BYTE**)(veh + VEH_ASSIGNED_LINE_PTR_OFF) = nullptr;
    *(BYTE**)(veh + VEH_TARGET_STOP_BLD_OFF) = nullptr;

    VehicleSoftSyncEntry emptyEntry = {};
    emptyEntry.place = 0;
    emptyEntry.vehicleId = 77u;
    emptyEntry.currentBldId = -1;
    emptyEntry.pos[0] = 180.0f;
    emptyEntry.pos[1] = 10.0f;
    emptyEntry.pos[2] = 200.0f;

    struct EmptyCase {
        int localS;
        int hostS;
        bool taskNonEmpty;
        bool wpNonEmpty;
        bool isChild;
        int expectedS;
    };
    const EmptyCase cases[] = {
        { -1, 0, false, false, false, 0 }, // standalone -1 -> 0
        { 0, -1, false, false, false, -1 }, // standalone 0 -> -1
        { 0,  2, false, false, false, 2 }, // Bug V1: office/task 0 -> 2
        { 2,  1, false, false, false, 1 }, // Bug V1: office/task 2 -> 1
        { 1,  0, false, true,  false, 0 }, // Bug V1: off-road Woodcutting (+0x6A0 empty, +0x738 active) 1 -> 0
        { 2, -1, false, true,  false, 2 }, // off-road active +0x738 refuses transition to -1
        { 0,  2, true,  false, false, 0 }, // active +0x6A0 task vector refuses overwrite
        { 3,  0, false, false, false, 3 }, // out-of-range localSched == 3 refused
        { 0,  3, false, false, false, 0 }, // out-of-range hostSched == 3 refused
        { -1, 0, false, false, true,  0 }, // child mechanism -1 -> 0
        { 0, -1, false, false, true, -1 }, // child mechanism 0 -> -1
        { 2,  0, false, false, true,  2 }, // child mechanism localSched == 2 preserved
    };
    for (const EmptyCase& tc : cases) {
        float driftSq = 0.0f, postDriftSq = 0.0f;
        *(BYTE**)(veh + kVehTaskNodesBeginOffset) = tc.taskNonEmpty ? dummyPathBuf : nullptr;
        *(BYTE**)(veh + kVehTaskNodesEndOffset) = tc.taskNonEmpty ? (dummyPathBuf + 16u) : nullptr;
        *(BYTE**)(veh + VEH_WAYPOINTS_BEGIN_OFFSET) = tc.wpNonEmpty ? (dummyPathBuf + 32u) : nullptr;
        *(BYTE**)(veh + VEH_WAYPOINTS_END_OFFSET) = tc.wpNonEmpty ? (dummyPathBuf + 64u) : nullptr;
        *(BYTE**)(veh + VEH_PARENT_PTR_OFFSET) = tc.isChild ? linkVeh : nullptr;
        *(int*)(veh + VEH_SCHED_IDX_OFFSET) = tc.localS;
        emptyEntry.scheduleIdx = tc.hostS;
        SyncSingleVehicleEntry(mockWorld, veh, emptyEntry, driftSq, postDriftSq);
        if (*(const int*)(veh + VEH_SCHED_IDX_OFFSET) != tc.expectedS) {
            restoreVeh();
            return false;
        }
    }

    // Assigned line or active target stop must still block empty-schedule heal.
    float driftSq = 0.0f, postDriftSq = 0.0f;
    *(BYTE**)(veh + VEH_PARENT_PTR_OFFSET) = nullptr;
    *(BYTE**)(veh + VEH_WAYPOINTS_BEGIN_OFFSET) = nullptr;
    *(BYTE**)(veh + VEH_WAYPOINTS_END_OFFSET) = nullptr;
    *(int*)(veh + VEH_SCHED_IDX_OFFSET) = 0;
    emptyEntry.scheduleIdx = 1;
    *(BYTE**)(veh + VEH_ASSIGNED_LINE_PTR_OFF) = linkVeh;
    SyncSingleVehicleEntry(mockWorld, veh, emptyEntry, driftSq, postDriftSq);
    *(BYTE**)(veh + VEH_ASSIGNED_LINE_PTR_OFF) = nullptr;
    if (*(const int*)(veh + VEH_SCHED_IDX_OFFSET) != 0) { restoreVeh(); return false; }

    *(BYTE**)(veh + VEH_TARGET_STOP_BLD_OFF) = linkVeh;
    SyncSingleVehicleEntry(mockWorld, veh, emptyEntry, driftSq, postDriftSq);
    const bool ok = (*(const int*)(veh + VEH_SCHED_IDX_OFFSET) == 0);
    restoreVeh();
    return ok;
}

static void ArmDrivingRoadTruckActiveSegState(BYTE* v, BYTE* roadType, BYTE* mockRoadSeg,
                                              BYTE** occSegVec, BYTE* homeDo, BYTE* destBld)
{
    occSegVec[0] = mockRoadSeg;
    *(BYTE**)(v + VEH_TYPE_PTR_OFFSET) = roadType;
    *(uint8_t*)(v + VEH_IS_RAIL_FLAG_OFFSET) = 0u;
    *(BYTE**)(v + VEH_ACTIVE_NET_SEG_OFFSET) = mockRoadSeg;
    *(void**)(mockRoadSeg + ROAD_SEG_CACHED_VEH_PTR_OFF) = v;
    *(BYTE***)(v + VEH_ROAD_OCC_SEGS_BEGIN_OFF) = occSegVec;
    *(BYTE***)(v + VEH_ROAD_OCC_SEGS_END_OFF) = occSegVec + 1;
    *(float*)(v + VEH_ROAD_SEG_ACCUM_OFFSET) = 14.25f;
    *(BYTE**)(v + VEH_BAY_TARGET_BLD_OFFSET) = destBld;
    *(int32_t*)(v + VEH_BAY_SLOT_IDX_OFFSET) = 1;
    destBld[BLD_BAY_STATE_BEGIN_OFFSET + 1u] = 1u;
    *(BYTE**)(destBld + BLD_BAY_VEH_BEGIN_OFFSET + sizeof(BYTE*)) = v;
    *(BYTE**)(v + kVehPrevStopBldOffset) = destBld;
    *(BYTE**)(v + VEH_TARGET_STOP_BLD_OFF) = homeDo;
    *(int*)(v + VEH_SCHED_IDX_OFFSET) = 0;
}

static bool IsDrivingRoadTruckHealedToDuplicateStop2(const BYTE* v, const BYTE* mockRoadSeg,
                                                     const BYTE* destBld)
{
    return *(const int*)(v + VEH_SCHED_IDX_OFFSET) == 2 &&
           *(const void* const*)(mockRoadSeg + ROAD_SEG_CACHED_VEH_PTR_OFF) == nullptr &&
           *(const uintptr_t*)(v + VEH_ROAD_OCC_SEGS_BEGIN_OFF) ==
               *(const uintptr_t*)(v + VEH_ROAD_OCC_SEGS_END_OFF) &&
           *(const void* const*)(v + VEH_ACTIVE_NET_SEG_OFFSET) == nullptr &&
           *(const float*)(v + VEH_ROAD_SEG_ACCUM_OFFSET) == 0.0f &&
           *(const void* const*)(v + VEH_BAY_TARGET_BLD_OFFSET) == nullptr &&
           *(const void* const*)(v + kVehPrevStopBldOffset) == nullptr &&
           *(const void* const*)(v + VEH_TARGET_STOP_BLD_OFF) == nullptr &&
           destBld[BLD_BAY_STATE_BEGIN_OFFSET + 1u] == 0u &&
           *(const void* const*)(destBld + BLD_BAY_VEH_BEGIN_OFFSET + sizeof(BYTE*)) == nullptr;
}

static bool VerifyRoadVsRailActiveSegmentSchedHeal(const BYTE* mockWorld)
{
    std::vector<BYTE> mockRoadSeg(0x200u, 0u);
    std::vector<BYTE> mockRailSeg(0x200u, 0u);
    std::vector<BYTE> roadType(0x400u, 0u);
    std::vector<BYTE> railType(0x400u, 0u);
    *(int32_t*)(roadType.data() + VEH_TYPE_CATEGORY_OFFSET) = 1;
    *(int32_t*)(railType.data() + VEH_TYPE_CATEGORY_OFFSET) = 3;

    std::vector<BYTE> stopBldsBuf(2u * BUILDING_STRUCT_BYTES, 0u);
    BYTE* homeDo = stopBldsBuf.data();
    BYTE* destBld = stopBldsBuf.data() + BUILDING_STRUCT_BYTES;
    *(int*)homeDo = 300;
    *(float*)(homeDo + OBJ_POS_OFFSET) = 100.0f;
    *(float*)(homeDo + OBJ_POS_OFFSET + 8u) = 120.0f;
    *(int*)destBld = 301;
    *(float*)(destBld + OBJ_POS_OFFSET) = 260.0f;
    *(float*)(destBld + OBJ_POS_OFFSET + 8u) = 320.0f;

    std::vector<BYTE> stopRecs(3u * VEH_STOP_RECORD_STRIDE, 0u);
    BYTE* doStopVec[3] = { homeDo, destBld, homeDo };
    std::vector<BYTE> vehBuf(0x2000u, 0u);
    BYTE* v = vehBuf.data();
    *(uint32_t*)(v + VEH_ID_OFFSET) = 422u;
    *(int32_t*)(v + VEH_ORBIT_INDEX_OFFSET) = -1;
    *(int32_t*)(v + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
    *(float*)(v + VEH_ROCKET_PROGRESS_OFFSET) = 1.0f;
    *(BYTE**)(v + VEH_STOPS_LIST_OFFSET) = stopRecs.data();
    *(BYTE**)(v + VEH_STOPS_LIST_OFFSET + 8u) = stopRecs.data() + stopRecs.size();
    *(BYTE***)(v + VEH_STOP_BLD_PTR_VEC_OFF) = doStopVec;
    *(BYTE***)(v + VEH_STOP_BLD_PTR_VEC_OFF + 8u) = doStopVec + 3;

    BYTE* occSegVec[1] = { mockRoadSeg.data() };
    ArmDrivingRoadTruckActiveSegState(v, roadType.data(), mockRoadSeg.data(), occSegVec, homeDo, destBld);
    InitMockSoftSyncVehicleNodes(v, 100.0f, 10.0f, 200.0f);
    if (VehicleSoftSync_IsVehicleActivelyBayDockedForTest(v, false) ||
        !TryHealVehicleScheduleIdx(v, 2, true) ||
        !IsDrivingRoadTruckHealedToDuplicateStop2(v, mockRoadSeg.data(), destBld)) {
        return false;
    }

    ArmDrivingRoadTruckActiveSegState(v, roadType.data(), mockRoadSeg.data(), occSegVec, homeDo, destBld);
    VehicleSoftSyncEntry roadHost = {};
    roadHost.vehicleId = 422u;
    roadHost.currentBldId = -1;
    roadHost.scheduleIdx = 2;
    roadHost.speed = 16.0f;
    roadHost.pos[0] = 175.0f;
    roadHost.pos[1] = 10.0f;
    roadHost.pos[2] = 200.0f;
    float dSq = 0.0f, pSq = 0.0f;
    SyncSingleVehicleEntry(mockWorld, v, roadHost, dSq, pSq);
    if (!IsDrivingRoadTruckHealedToDuplicateStop2(v, mockRoadSeg.data(), destBld) ||
        fabsf(*(const float*)(v + VEH_POS_OFFSET) - 175.0f) > 1e-3f) {
        return false;
    }

    *(BYTE**)(v + VEH_TYPE_PTR_OFFSET) = railType.data();
    *(uint8_t*)(v + VEH_IS_RAIL_FLAG_OFFSET) = 0u;
    *(BYTE**)(v + VEH_ACTIVE_NET_SEG_OFFSET) = mockRailSeg.data();
    *(void**)(mockRailSeg.data() + ROAD_SEG_CACHED_VEH_PTR_OFF) = v;
    *(int*)(v + VEH_SCHED_IDX_OFFSET) = 0;
    if (TryHealVehicleScheduleIdx(v, 2, true)) return false;
    SyncSingleVehicleEntry(mockWorld, v, roadHost, dSq, pSq);
    return *(const int*)(v + VEH_SCHED_IDX_OFFSET) == 0 &&
           *(const BYTE* const*)(v + VEH_ACTIVE_NET_SEG_OFFSET) == mockRailSeg.data() &&
           *(const void* const*)(mockRailSeg.data() + ROAD_SEG_CACHED_VEH_PTR_OFF) == v;
}

static bool TryReadSingleVehicleCargoHashForTest(BYTE* veh, unsigned long long* outCargoHash)
{
    if (!g_exeBase || !outCargoHash) return true;
    BYTE* w = g_exeBase + WORLD_RVA;
    uintptr_t savedVehVec[3] = {};
    memcpy(savedVehVec, w + WORLD_VEHICLES_OFFSET, sizeof(savedVehVec));
    BYTE* vehList[1] = { veh };
    *(BYTE***)(w + WORLD_VEHICLES_OFFSET) = vehList;
    *(BYTE***)(w + WORLD_VEHICLES_OFFSET + 8u) = vehList + 1;
    std::vector<VehicleRecord> recs;
    const bool ok = StateHash_VehicleRecords(recs) && recs.size() == 1u;
    if (ok) *outCargoHash = recs[0].cargo;
    memcpy(w + WORLD_VEHICLES_OFFSET, savedVehVec, sizeof(savedVehVec));
    return ok;
}

bool VehicleSoftSync_TestSubThresholdCargoQuantization()
{
    std::vector<BYTE> mockWorld(0x20000u, 0u);
    std::vector<BYTE> resTable(WORLD_RESOURCE_STRIDE, 0u);
    char* resFuel = reinterpret_cast<char*>(resTable.data());
    strcpy_s(resFuel, 32, "fuel");
    *(BYTE**)(mockWorld.data() + WORLD_RESOURCES_OFFSET) = resTable.data();
    *(BYTE**)(mockWorld.data() + WORLD_RESOURCES_OFFSET + 8u) = resTable.data() + resTable.size();

    std::vector<BYTE> parkedBld(BUILDING_STRUCT_BYTES, 0u);
    *(int*)parkedBld.data() = 112;
    *(float*)(parkedBld.data() + OBJ_POS_OFFSET) = -6341.06f;
    *(float*)(parkedBld.data() + OBJ_POS_OFFSET + 8u) = -5967.90f;

    std::vector<BYTE> vehBuf(0x2000u, 0u);
    std::vector<BYTE> cargoSlot(CARGO_ENTRY_SIZE, 0u);
    BYTE* veh = vehBuf.data();
    *(uint32_t*)(veh + VEH_ID_OFFSET) = 107u;
    *(int32_t*)(veh + VEH_ORBIT_INDEX_OFFSET) = -1;
    *(int32_t*)(veh + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
    *(float*)(veh + VEH_ROCKET_PROGRESS_OFFSET) = 1.0f;
    *(BYTE**)(veh + VEH_STOPPED_BLD_OFFSET) = parkedBld.data();
    InitMockSoftSyncVehicleNodes(veh, -6341.06f, 11.82f, -5967.90f);

    const float cliAmt = 0.19504f;  // llround(0.19504 * 10000.0) == 1950
    const float hostAmt = 0.19506f; // llround(0.19506 * 10000.0) == 1951 (diff = 2e-5f <= 1e-4f)
    *(const char**)cargoSlot.data() = resFuel;
    *(float*)(cargoSlot.data() + CARGO_AMOUNT_OFFSET) = cliAmt;
    *(BYTE**)(veh + VEH_CARGO_OFFSET) = cargoSlot.data();
    *(BYTE**)(veh + VEH_CARGO_OFFSET + 8u) = cargoSlot.data() + CARGO_ENTRY_SIZE;
    *(BYTE**)(veh + VEH_CARGO_OFFSET + 16u) = cargoSlot.data() + CARGO_ENTRY_SIZE;

    unsigned long long hashBefore = 0ULL;
    if (QuantizeCargoAmount1e4(cliAmt) != 1950LL || QuantizeCargoAmount1e4(hostAmt) != 1951LL ||
        !TryReadSingleVehicleCargoHashForTest(veh, &hashBefore)) {
        return false;
    }

    VehicleSoftSyncEntry hostEntry = {};
    hostEntry.vehicleId = 107u;
    hostEntry.currentBldId = 112;
    hostEntry.currentBldPosX = -6341.06f;
    hostEntry.currentBldPosZ = -5967.90f;
    hostEntry.pos[0] = -6341.06f;
    hostEntry.pos[1] = 11.82f;
    hostEntry.pos[2] = -5967.90f;
    hostEntry.cargoCount = 1u;
    hostEntry.cargoResHash[0] = HashResourceName(resFuel);
    hostEntry.cargoAmount[0] = hostAmt;

    const unsigned long long cargoUpdBefore = g_vssDiag.cargoUpdated;
    float dSq = 0.0f, pSq = 0.0f;
    SyncSingleVehicleEntry(mockWorld.data(), veh, hostEntry, dSq, pSq);
    const float afterAmt = *(const float*)(cargoSlot.data() + CARGO_AMOUNT_OFFSET);
    SyncSingleVehicleEntry(mockWorld.data(), veh, hostEntry, dSq, pSq);
    unsigned long long hashAfter = 0ULL;
    return memcmp(&afterAmt, &hostAmt, sizeof(float)) == 0 &&
           QuantizeCargoAmount1e4(afterAmt) == 1951LL &&
           g_vssDiag.cargoUpdated == cargoUpdBefore + 1ULL &&
           TryReadSingleVehicleCargoHashForTest(veh, &hashAfter) &&
           (g_exeBase == nullptr || hashAfter != hashBefore);
}

static bool VerifyDockedMismatchStreakAtomicCargoCase(const BYTE* mockWorld, BYTE* veh,
                                                      BYTE* parkedBld, BYTE* cargoSlot,
                                                      unsigned fuelHash)
{
    const unsigned long long savedStep = Determinism_StepCount();
    BYTE* const savedCurBld = *(BYTE* const*)(veh + VEH_CUR_BLD_OFFSET);
    const int savedSched = *(const int*)(veh + VEH_SCHED_IDX_OFFSET);

    *(int*)parkedBld = 5;
    *(float*)(parkedBld + OBJ_POS_OFFSET) = 150.0f;
    *(float*)(parkedBld + OBJ_POS_OFFSET + 8) = 250.0f;
    *(BYTE**)(veh + VEH_CUR_BLD_OFFSET) = parkedBld;
    *(int*)(veh + VEH_SCHED_IDX_OFFSET) = 2;
    *(float*)(cargoSlot + CARGO_AMOUNT_OFFSET) = 9.8f; // 0.3t (< 2.0f) above Host 9.5f

    VehicleSoftSyncEntry parkedEntry = {};
    parkedEntry.place = 0;
    parkedEntry.vehicleId = 77u;
    parkedEntry.currentBldId = 5;
    parkedEntry.currentBldPosX = 150.0f;
    parkedEntry.currentBldPosZ = 250.0f;
    parkedEntry.scheduleIdx = 2;
    parkedEntry.pos[0] = 150.0f;
    parkedEntry.pos[1] = 10.0f;
    parkedEntry.pos[2] = 250.0f;
    parkedEntry.cargoCount = 1u;
    parkedEntry.cargoResHash[0] = fuelHash;
    parkedEntry.cargoAmount[0] = 9.5f;

    BYTE* syncedList[1] = { parkedBld };
    float driftSq = 0.0f, postDriftSq = 0.0f;
    UpdateDockedMismatchStreakTicks(77u, false);

    // Step 100 (0 ticks elapsed <= 90): sub-2.0t difference is deferred even with co-synced building.
    Determinism_SetStepCountForTest(100ULL);
    SyncSingleVehicleEntry(mockWorld, veh, parkedEntry, driftSq, postDriftSq, syncedList, 1u);
    bool ok = fabsf(*(const float*)(cargoSlot + CARGO_AMOUNT_OFFSET) - 9.8f) <= 1e-4f;

    // Step 195 (95 ticks > 90) WITHOUT co-synced building: still deferred to prevent cargo duplication!
    if (ok) {
        Determinism_SetStepCountForTest(195ULL);
        SyncSingleVehicleEntry(mockWorld, veh, parkedEntry, driftSq, postDriftSq, nullptr, 0u);
        ok = fabsf(*(const float*)(cargoSlot + CARGO_AMOUNT_OFFSET) - 9.8f) <= 1e-4f;
    }

    // Step 196 (96 ticks > 90) WITH co-synced building: heals atomically to 9.5f and clears streak!
    if (ok) {
        Determinism_SetStepCountForTest(196ULL);
        SyncSingleVehicleEntry(mockWorld, veh, parkedEntry, driftSq, postDriftSq, syncedList, 1u);
        ok = fabsf(*(const float*)(cargoSlot + CARGO_AMOUNT_OFFSET) - 9.5f) <= 1e-4f &&
             PeekDockedMismatchStreakTicks(77u) == 0ULL;
    }

    *(BYTE**)(veh + VEH_CUR_BLD_OFFSET) = savedCurBld;
    *(int*)(veh + VEH_SCHED_IDX_OFFSET) = savedSched;
    Determinism_SetStepCountForTest(savedStep);
    return ok;
}

bool VehicleSoftSync_TestScheduleIdxHeal()
{
    std::vector<BYTE> mockWorld(0x20000u, 0);
    std::vector<BYTE> resTable(WORLD_RESOURCE_STRIDE, 0);
    char* resFuel = reinterpret_cast<char*>(resTable.data());
    strcpy_s(resFuel, 32, "fuel");
    *(BYTE**)(mockWorld.data() + WORLD_RESOURCES_OFFSET) = resTable.data();
    *(BYTE**)(mockWorld.data() + WORLD_RESOURCES_OFFSET + 8) = resTable.data() + resTable.size();

    std::vector<BYTE> vehBuf(0x2000u, 0);
    std::vector<BYTE> linkVehBuf(0x2000u, 0);
    std::vector<BYTE> railSegBuf(0x200u, 0);
    std::vector<BYTE> stopRecords(3u * VEH_STOP_RECORD_STRIDE, 0);
    std::vector<BYTE> stopBldStorage(3u * BUILDING_STRUCT_BYTES, 0);
    std::vector<BYTE> dummyPathBuf(0x100u, 0);
    std::vector<BYTE> cargoSlot(CARGO_ENTRY_SIZE, 0);

    BYTE* veh = vehBuf.data();
    BYTE* linkVeh = linkVehBuf.data();
    *(int32_t*)(linkVeh + VEH_ORBIT_INDEX_OFFSET) = -1;
    *(int32_t*)(linkVeh + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
    *(float*)(linkVeh + VEH_ROCKET_PROGRESS_OFFSET) = 1.0f;

    BYTE* bld0 = stopBldStorage.data();
    BYTE* bld1 = stopBldStorage.data() + BUILDING_STRUCT_BYTES;
    BYTE* bld2 = stopBldStorage.data() + 2u * BUILDING_STRUCT_BYTES;
    *(float*)(bld2 + OBJ_POS_OFFSET) = 150.0f;
    *(float*)(bld2 + OBJ_POS_OFFSET + 8) = 250.0f;
    BYTE* stopBldVec[3] = { bld0, bld1, bld2 };

    *(uint32_t*)(veh + VEH_ID_OFFSET) = 77u;
    *(int32_t*)(veh + VEH_ORBIT_INDEX_OFFSET) = -1;
    *(int32_t*)(veh + VEH_TARGET_ORBIT_INDEX_OFFSET) = -1;
    *(float*)(veh + VEH_ROCKET_PROGRESS_OFFSET) = 1.0f;
    InitMockSoftSyncVehicleNodes(veh, 100.0f, 10.0f, 200.0f);

    // Populate parallel stop vectors (+0x638 StopRecord[3] and +0x680 BUILDING*[3])
    *(BYTE**)(veh + VEH_STOPS_LIST_OFFSET) = stopRecords.data();
    *(BYTE**)(veh + VEH_STOPS_LIST_OFFSET + 8) = stopRecords.data() + stopRecords.size();
    *(BYTE***)(veh + VEH_STOP_BLD_PTR_VEC_OFF) = stopBldVec;
    *(BYTE***)(veh + VEH_STOP_BLD_PTR_VEC_OFF + 8) = stopBldVec + 3;

    // Populate stale active path / waypoint vectors, latched +0x5E8, non-zero +0x700 & wrong scheduleIdx = 0
    *(int*)(veh + VEH_SCHED_IDX_OFFSET) = 0;
    *(BYTE**)(veh + VEH_TARGET_STOP_BLD_OFF) = bld0;
    *(BYTE**)(veh + kVehPrevStopBldOffset) = bld0;
    *(BYTE**)(veh + kVehTaskNodesBeginOffset) = dummyPathBuf.data();
    *(BYTE**)(veh + kVehTaskNodesEndOffset) = dummyPathBuf.data() + 32u;
    *(BYTE**)(veh + VEH_WAYPOINTS_BEGIN_OFFSET) = dummyPathBuf.data() + 32u;
    *(BYTE**)(veh + VEH_WAYPOINTS_END_OFFSET) = dummyPathBuf.data() + 64u;
    *(BYTE**)(veh + kVehOccNodesBeginOffset) = dummyPathBuf.data() + 64u;
    *(BYTE**)(veh + kVehOccNodesEndOffset) = dummyPathBuf.data() + 96u;
    *(int32_t*)(veh + kVehPathNodeIdxOffset) = 7;
    *(int32_t*)(veh + VEH_WAYPOINT_INDEX_OFFSET) = 4;

    *(const char**)cargoSlot.data() = resFuel;
    *(float*)(cargoSlot.data() + CARGO_AMOUNT_OFFSET) = 1.0f;
    *(BYTE**)(veh + VEH_CARGO_OFFSET) = cargoSlot.data();
    *(BYTE**)(veh + VEH_CARGO_OFFSET + 8) = cargoSlot.data() + CARGO_ENTRY_SIZE;
    *(BYTE**)(veh + VEH_CARGO_OFFSET + 16) = cargoSlot.data() + CARGO_ENTRY_SIZE;

    unsigned char savedClearStub[12] = {};
    const bool hasMockExe = (g_exeBase != nullptr);
    g_mockClearPathCalls = 0;
    if (hasMockExe) {
        memcpy(savedClearStub, g_exeBase + RVA_VEH_CLEAR_PATH_NODES, sizeof(savedClearStub));
        void* targetFn = reinterpret_cast<void*>(&MockClearPathNodesForTest);
        g_exeBase[RVA_VEH_CLEAR_PATH_NODES + 0] = 0x48u;
        g_exeBase[RVA_VEH_CLEAR_PATH_NODES + 1] = 0xB8u;
        memcpy(g_exeBase + RVA_VEH_CLEAR_PATH_NODES + 2, &targetFn, 8);
        g_exeBase[RVA_VEH_CLEAR_PATH_NODES + 10] = 0xFFu;
        g_exeBase[RVA_VEH_CLEAR_PATH_NODES + 11] = 0xE0u;
    }

    VehicleSoftSyncEntry hostEntry = {};
    hostEntry.place = 0;
    hostEntry.vehicleId = 77u;
    hostEntry.currentBldId = -1;
    hostEntry.scheduleIdx = 2;
    hostEntry.fuel = 45.0f;
    hostEntry.speed = 12.0f;
    hostEntry.pos[0] = 180.0f;
    hostEntry.pos[1] = 10.0f;
    hostEntry.pos[2] = 200.0f;
    hostEntry.cargoCount = 1u;
    hostEntry.cargoResHash[0] = HashResourceName(resFuel);
    hostEntry.cargoAmount[0] = 9.5f;

    float driftSq = 0.0f;
    float postDriftSq = 0.0f;
    SyncSingleVehicleEntry(mockWorld.data(), veh, hostEntry, driftSq, postDriftSq);
    if (hasMockExe) {
        memcpy(g_exeBase + RVA_VEH_CLEAR_PATH_NODES, savedClearStub, sizeof(savedClearStub));
    }

    const float* healedPos = reinterpret_cast<const float*>(veh + VEH_POS_OFFSET);
    if (hasMockExe && g_mockClearPathCalls != 1) return false;
    if (*(const int*)(veh + VEH_SCHED_IDX_OFFSET) != 2) return false;
    if (*(const BYTE* const*)(veh + VEH_TARGET_STOP_BLD_OFF) != bld2) return false;
    if (*(const BYTE* const*)(veh + kVehPrevStopBldOffset) != nullptr) return false;
    if (*(const uintptr_t*)(veh + kVehTaskNodesBeginOffset) != *(const uintptr_t*)(veh + kVehTaskNodesEndOffset)) return false;
    if (*(const uintptr_t*)(veh + VEH_WAYPOINTS_BEGIN_OFFSET) != *(const uintptr_t*)(veh + VEH_WAYPOINTS_END_OFFSET)) return false;
    if (*(const uintptr_t*)(veh + kVehOccNodesBeginOffset) != *(const uintptr_t*)(veh + kVehOccNodesEndOffset)) return false;
    if (*(const int32_t*)(veh + kVehPathNodeIdxOffset) != 0) return false;
    if (*(const int32_t*)(veh + VEH_WAYPOINT_INDEX_OFFSET) != 0) return false;
    if (*(const uint8_t*)(veh + VEH_REVERSE_NEEDED_FLAG_OFFSET) != 1u) return false;
    if (fabsf(*(const float*)(veh + kVehRepathTimerOffset) - (-1.0f)) > 1e-4f) return false;
    if (*(const uint8_t*)(veh + kVehRepathFlagOffset) != 1u) return false;
    if (fabsf(*(const float*)(cargoSlot.data() + CARGO_AMOUNT_OFFSET) - 9.5f) > 1e-4f) return false;
    if (fabsf(healedPos[0] - 180.0f) > 1e-3f) return false;

    if (!VerifyBlockedScheduleIdxHealCases(mockWorld.data(), veh, hostEntry, bld0, bld2,
                                           linkVeh, railSegBuf.data())) {
        return false;
    }
    if (!VerifyDuplicateStopAndNonRoadSchedHeal(mockWorld.data(), veh, hostEntry,
                                                bld0, bld1, bld2, dummyPathBuf.data())) {
        return false;
    }
    if (!VerifyCorridorReleaseAndActivePathSnapCases(mockWorld.data(), veh, hostEntry,
                                                     bld1, bld2, linkVeh, dummyPathBuf.data())) {
        return false;
    }
    if (!VerifyEmptyScheduleIdxHealCases(mockWorld.data(), veh, linkVeh, dummyPathBuf.data())) {
        return false;
    }
    if (!VerifyDockedMismatchStreakAtomicCargoCase(mockWorld.data(), veh, bld0,
                                                   cargoSlot.data(), hostEntry.cargoResHash[0])) {
        return false;
    }
    if (!VerifyRoadVsRailActiveSegmentSchedHeal(mockWorld.data()) ||
        !VehicleSoftSync_TestSubThresholdCargoQuantization()) {
        return false;
    }
    return VehicleSoftSync_TestV39ResearchCoStopsAndContainers();
}
