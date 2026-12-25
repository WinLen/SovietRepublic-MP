// SPDX-License-Identifier: GPL-3.0-only
// Core lifecycle, mode/treasury state, step/command boundaries, ownership, and entity pruning.
#include "two_states_internal.h"
#include "../../lockstep/world_refs.h"

void TwoStates_Bind(const TsmHost* host)
{
    if (!host) return;
    TsmBind(host);
    TwoStates_BindEcon(host);
    TwoStates_BindSimHooks(host);
    TwoStates_BindResearch(host);
    TwoStates_BindOverlay(host);
    TwoStates_BindPersistence(host);
    TwoStates_BindSpace(host);
    Achievements_Bind(host);
}

// ---------------------------------------------------------------------------
// Cross-Module Shared State (owned by two_states_core.cpp)
// ---------------------------------------------------------------------------

volatile int g_chosenMode = COOP_MODE_ONE_STATE;
volatile int g_sessionMode = COOP_MODE_ONE_STATE;
volatile int g_maxPlayers = REPUBLICMP_MAX_ONE_STATE_PLAYERS;
volatile bool g_allowHotJoin = true;
static std::atomic<int> g_speedControlMode{ COOP_SPEED_HOST_ONLY };
volatile bool g_inSession = false;
volatile bool g_isHost = true;
float g_borderHalfWidth = 250.0f; // [-250m .. +250m] = 500m shared border zone
int g_borderOrientation = COOP_BORDER_VERTICAL;
bool g_menuBorderOrientOverride = false;
bool g_menuBorderWidthOverride = false;
bool g_menuMaxPlayersOverride = false;
static bool g_menuSpeedModeOverride = false;
bool g_fullStartingCapital = true;
volatile bool g_expandBorders = false; // default: standard 20x20 km map with borders (16x16 km playable zone)

double g_stateRub[2] = { 0.0, 0.0 };
double g_stateUsd[2] = { 0.0, 0.0 };
double g_netTradeRub[2] = { 0.0, 0.0 };
double g_netTradeUsd[2] = { 0.0, 0.0 };
double g_lobbyBaseWorldRub = 0.0;
double g_lobbyBaseWorldUsd = 0.0;
bool g_haveLobbyBaseMoney = false;
bool g_treasuryInitialized = false;
bool g_loadedFromCoopSave = false;

static INIT_ONCE g_ownerLockOnce = INIT_ONCE_STATIC_INIT;
CRITICAL_SECTION g_ownerLock;
std::unordered_map<int, int> g_buildingOwners; // buildingId -> 1 (West) or 2 (East)
std::unordered_map<int, int> g_vehicleOwners;  // slot/vehicleId -> 1 (West) or 2 (East) (secondary mirror)
std::unordered_map<const BYTE*, uint8_t> g_vehiclePtrOwners; // VEHICLE* -> 1 or 2 (primary authoritative map)
bool g_loadedVehicleOwnersV2 = true;
static std::map<std::string, std::string> g_stateAutoReplaceRules[2];
static std::unordered_set<std::string> g_stateAutoReplaceCleared[2];
static bool g_stateAutoReplaceSeeded = false;
static bool g_stateAutoReplaceLoadedFromMeta = false;
static INIT_ONCE g_autoReplaceLockOnce = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_autoReplaceLock;
static int g_mountedAutoReplaceState = 0;
static const BYTE* g_mountedAutoReplaceMgr = nullptr;
static bool g_autoReplaceUiRowsDirty = false;
static uint64_t g_autoReplaceRuleGen = 1;
static uint64_t g_autoReplaceMountSeq = 0;
static std::atomic<bool> g_vehPtrOwnersNeedAudit{true};
static std::atomic<size_t> g_lastSeededVehCount{0};
static thread_local int t_replaceSpawnOwner = 0;
static thread_local int t_autoReplaceFilterOwner = 0;
std::atomic<uint64_t> g_ownerMapGen{1};
std::atomic<uint64_t> g_vehOwnerMapGen{1};
static std::atomic<uint64_t> g_bldCacheRebuildCount{0};
bool g_stepUnlimitedMoney = false;

volatile bool g_inSimStep = false;
volatile DWORD g_simStepThread = 0;
BYTE* volatile g_simLoopCurrentBuilding = nullptr;
bool g_inCommand = false;
volatile DWORD g_cmdThread = 0;
int g_cmdOwner = 1;
bool g_beforeLoadPrepared = false;

static std::atomic<bool> g_sessionHooksRequested{false};
static std::atomic<bool> g_sessionHooksInstalled{false};
static std::atomic<int>  g_sessionHooksInstalledCount{0};

static int g_cmdBuildingsBefore = 0;
static int g_cmdConstructionsBefore = 0;
static int g_cmdVehiclesBefore = 0;
static ULONGLONG g_lastRefuseLogMs = 0;

// ---------------------------------------------------------------------------
// Core Shared Helpers
// ---------------------------------------------------------------------------

void EnsureOwnerLock()
{
    TsmEnsureCriticalSection(&g_ownerLockOnce, &g_ownerLock);
}

void TwoStates_BumpOwnerMapGen()
{
    g_ownerMapGen.fetch_add(1, std::memory_order_acq_rel);
}

void TwoStates_BumpVehOwnerMapGen()
{
    g_vehOwnerMapGen.fetch_add(1, std::memory_order_acq_rel);
}

void TwoStates_ClearEntityOwners()
{
    EnsureOwnerLock();
    EnterCriticalSection(&g_ownerLock);
    g_buildingOwners.clear();
    g_vehicleOwners.clear();
    g_vehiclePtrOwners.clear();
    g_lastSeededVehCount.store(0, std::memory_order_release);
    g_vehPtrOwnersNeedAudit.store(true, std::memory_order_release);
    TwoStates_BumpOwnerMapGen();
    TwoStates_BumpVehOwnerMapGen();
    LeaveCriticalSection(&g_ownerLock);
}

void TwoStates_EnsureAutoReplaceLock()
{
    TsmEnsureCriticalSection(&g_autoReplaceLockOnce, &g_autoReplaceLock);
}

void TwoStates_InvalidateAutoReplaceMountCache()
{
    TwoStates_EnsureAutoReplaceLock();
    EnterCriticalSection(&g_autoReplaceLock);
    g_mountedAutoReplaceState = 0;
    g_mountedAutoReplaceMgr = nullptr;
    ++g_autoReplaceRuleGen;
    LeaveCriticalSection(&g_autoReplaceLock);
}

int TwoStates_GetMountedAutoReplaceState()
{
    TwoStates_EnsureAutoReplaceLock();
    EnterCriticalSection(&g_autoReplaceLock);
    const int st = g_mountedAutoReplaceState;
    LeaveCriticalSection(&g_autoReplaceLock);
    return st;
}

bool TwoStates_IsAutoReplaceSeeded()
{
    TwoStates_EnsureAutoReplaceLock();
    EnterCriticalSection(&g_autoReplaceLock);
    const bool seeded = g_stateAutoReplaceSeeded;
    LeaveCriticalSection(&g_autoReplaceLock);
    return seeded;
}

void TwoStates_MarkVehiclePtrAuditNeeded()
{
    g_vehPtrOwnersNeedAudit.store(true, std::memory_order_release);
}

void TwoStates_ResetAutoReplaceSlices()
{
    TwoStates_EnsureAutoReplaceLock();
    EnterCriticalSection(&g_autoReplaceLock);
    g_stateAutoReplaceRules[0].clear();
    g_stateAutoReplaceRules[1].clear();
    g_stateAutoReplaceCleared[0].clear();
    g_stateAutoReplaceCleared[1].clear();
    g_stateAutoReplaceSeeded = false;
    g_stateAutoReplaceLoadedFromMeta = false;
    g_autoReplaceUiRowsDirty = false;
    g_mountedAutoReplaceState = 0;
    g_mountedAutoReplaceMgr = nullptr;
    ++g_autoReplaceRuleGen;
    LeaveCriticalSection(&g_autoReplaceLock);
}

int TwoStates_GetReplaceSpawnOwner()
{
    return t_replaceSpawnOwner;
}

int TwoStates_GetAutoReplaceFilterOwner()
{
    return t_autoReplaceFilterOwner;
}

void TwoStates_SetReplaceSpawnOwnerForScope(int owner)
{
    t_replaceSpawnOwner = owner;
}

void TwoStates_SetAutoReplaceFilterOwnerForScope(int owner)
{
    t_autoReplaceFilterOwner = owner;
}

uint64_t TwoStates_GetOwnerMapGenForTest()
{
    return g_ownerMapGen.load(std::memory_order_acquire);
}

uint64_t TwoStates_GetBldPtrCacheRebuildCountForTest()
{
    return g_bldCacheRebuildCount.load(std::memory_order_relaxed);
}

bool TwoStates_IsInSimStepForTest()
{
    return g_inSimStep;
}

double* WorldRubles()  { return (double*)(g_exeBase + WORLD_RVA + WORLD_RUB_OFFSET); }
double* WorldDollars() { return (double*)(g_exeBase + WORLD_RVA + WORLD_USD_OFFSET); }

bool IsUnlimitedMoney()
{
    if (!g_exeBase) return false;
    bool result = false;
    DiagLog_BeginSafeSeh();
    __try {
        result = *(const int*)(g_exeBase + WORLD_RVA + WORLD_UNLIMITED_MONEY_OFFSET) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        result = false;
    }
    DiagLog_EndSafeSeh();
    return result;
}

static int GetWorldBuildingCount()
{
    return (int)SafeCountStdVector(g_exeBase + VEC_BUILDINGS_BEGIN_RVA, sizeof(void*));
}

static int GetWorldConstructionCount()
{
    return (int)SafeCountStdVector(g_exeBase + VEC_CONSTRUCTIONS_BEGIN_RVA, sizeof(void*));
}

int GetWorldVehicleCount()
{
    return (int)SafeCountStdVector(g_exeBase + VEC_VEHICLES_BEGIN_RVA, sizeof(void*));
}

bool SwapWorldPtrVecForState(BYTE* world, size_t vecOff, int targetState,
                             ResolveEntityOwnerFn resolveFn, ptrdiff_t maxCount,
                             uintptr_t outSavedHdr[3], std::vector<BYTE*>& outFiltered)
{
    outFiltered.clear();
    if (!world || !outSavedHdr || !resolveFn) return false;
    memset(outSavedHdr, 0, 3 * sizeof(uintptr_t));
    if (!SafeMemcpyPod(outSavedHdr, world + vecOff, 3 * sizeof(uintptr_t))) return false;
    BYTE* const* b = (BYTE* const*)outSavedHdr[0];
    BYTE* const* e = (BYTE* const*)outSavedHdr[1];
    BYTE* const* c = (BYTE* const*)outSavedHdr[2];
    if (b && (e < b || c < e || (e - b) > maxCount)) return false;

    if (b && e > b) {
        outFiltered.reserve((size_t)(e - b));
        DiagLog_BeginSafeSeh();
        __try {
            for (BYTE* const* it = b; it < e; ++it) {
                BYTE* elem = *it;
                if (elem && resolveFn(elem) == targetState) {
                    outFiltered.push_back(elem);
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            outFiltered.clear();
        }
        DiagLog_EndSafeSeh();
    }
    BYTE** fBegin = outFiltered.empty() ? nullptr : outFiltered.data();
    uintptr_t newHdr[3] = {
        (uintptr_t)fBegin,
        (uintptr_t)(fBegin ? (fBegin + outFiltered.size()) : nullptr),
        (uintptr_t)(fBegin ? (fBegin + outFiltered.size()) : nullptr)
    };
    return SafeMemcpyPod(world + vecOff, newHdr, sizeof(newHdr));
}

int ResolveBuildingOwnerFast(const BYTE* b)
{
    if (!b || !IsPointerLikeX64((uintptr_t)b)) return 1;
    int owner = 1;
    DiagLog_BeginSafeSeh();
    __try {
        float x = *(const float*)(b + OBJ_POS_OFFSET);
        float z = *(const float*)(b + OBJ_POS_OFFSET + 8);
        owner = TwoStates_GetBuildingOwner(TwoStates_BuildingPosKey(x, z), x, z);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        owner = 1;
    }
    DiagLog_EndSafeSeh();
    return owner;
}

static constexpr size_t kInlineBldCacheSlots = 512;    // 8 KB (L1-resident)
static constexpr size_t kMaxBldCacheSlots    = 524288; // handles up to 200k engine cap at <50% load

struct BldPtrOwnerCache {
    BldPtrOwnerSlot inlineSlots[kInlineBldCacheSlots] = {};
    std::vector<BldPtrOwnerSlot> overflowSlots;
    BldPtrOwnerSlot* slots = nullptr;
    size_t mask = 0;
    uint64_t cachedGen = 0;
    const BYTE* cachedWorld = nullptr;
    const BYTE* const* cachedBldBegin = nullptr;
    const BYTE* const* cachedBldEnd   = nullptr;
    const BYTE* const* cachedConBegin = nullptr;
    const BYTE* const* cachedConEnd   = nullptr;
};
static thread_local BldPtrOwnerCache t_bldOwnerCache;

static void ReadOneWorldPtrVecRange(const BYTE* world, size_t vecOff,
                                    const BYTE* const** outB, const BYTE* const** outE)
{
    const BYTE* const* b = *(const BYTE* const* const*)(world + vecOff);
    const BYTE* const* e = *(const BYTE* const* const*)(world + vecOff + 8);
    const BYTE* const* c = *(const BYTE* const* const*)(world + vecOff + 16);
    if (!b || e <= b || c < e || (e - b) > 200000) {
        *outB = nullptr;
        *outE = nullptr;
    } else {
        *outB = b;
        *outE = e;
    }
}

static bool ReadWorldStructureVecsSeh(const BYTE* world,
                                      const BYTE* const** outBldB, const BYTE* const** outBldE,
                                      const BYTE* const** outConB, const BYTE* const** outConE)
{
    *outBldB = *outBldE = nullptr;
    *outConB = *outConE = nullptr;
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        ReadOneWorldPtrVecRange(world, WORLD_BUILDINGS_OFFSET, outBldB, outBldE);
        ReadOneWorldPtrVecRange(world, WORLD_CONSTRUCTIONS_OFFSET, outConB, outConE);
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outBldB = *outBldE = nullptr;
        *outConB = *outConE = nullptr;
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static void InsertStructureVecIntoCache(BldPtrOwnerSlot* slots, size_t mask,
                                        const BYTE* const* vecB, const BYTE* const* vecE)
{
    if (!vecB || !vecE || vecE <= vecB) return;
    const bool hasMap = !g_buildingOwners.empty();
    for (const BYTE* const* it = vecB; it < vecE; ++it) {
        const BYTE* bld = *it;
        if (!bld || !IsPointerLikeX64((uintptr_t)bld)) continue;
        float x = *(const float*)(bld + OBJ_POS_OFFSET);
        float z = *(const float*)(bld + OBJ_POS_OFFSET + 8);
        int owner = (TwoStates_BorderSignedDistance(x, z) < 0.0f) ? 1 : 2;
        if (hasMap) {
            int posKey = TwoStates_BuildingPosKey(x, z);
            if (posKey > 0) {
                auto foundIt = g_buildingOwners.find(posKey);
                if (foundIt != g_buildingOwners.end() &&
                    (foundIt->second == 1 || foundIt->second == 2)) {
                    owner = foundIt->second;
                }
            }
        }
        size_t idx = HashBldPtr(bld) & mask;
        for (size_t probe = 0; probe <= mask; ++probe) {
            if (slots[idx].ptr == nullptr || slots[idx].ptr == bld) {
                slots[idx].ptr = bld;
                slots[idx].owner = static_cast<uint8_t>(owner);
                break;
            }
            idx = (idx + 1) & mask;
        }
    }
}

static bool PopulateBldCacheLockedSeh(BldPtrOwnerSlot* slots, size_t mask,
                                      const BYTE* const* bldB, const BYTE* const* bldE,
                                      const BYTE* const* conB, const BYTE* const* conE)
{
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        InsertStructureVecIntoCache(slots, mask, bldB, bldE);
        InsertStructureVecIntoCache(slots, mask, conB, conE);
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

void EnsureBldPtrOwnerCache(const BYTE* world)
{
    if (!world || !IsPointerLikeX64((uintptr_t)world)) return;
    const BYTE* const* bldB = nullptr;
    const BYTE* const* bldE = nullptr;
    const BYTE* const* conB = nullptr;
    const BYTE* const* conE = nullptr;
    if (!ReadWorldStructureVecsSeh(world, &bldB, &bldE, &conB, &conE)) return;

    const uint64_t curGen = g_ownerMapGen.load(std::memory_order_acquire);
    if (Determinism_SessionRunning() &&
        t_bldOwnerCache.slots != nullptr &&
        t_bldOwnerCache.cachedGen == curGen &&
        t_bldOwnerCache.cachedWorld == world &&
        t_bldOwnerCache.cachedBldBegin == bldB &&
        t_bldOwnerCache.cachedBldEnd   == bldE &&
        t_bldOwnerCache.cachedConBegin == conB &&
        t_bldOwnerCache.cachedConEnd   == conE) {
        return;
    }

    size_t totalCount = 0;
    if (bldB && bldE > bldB) totalCount += static_cast<size_t>(bldE - bldB);
    if (conB && conE > conB) totalCount += static_cast<size_t>(conE - conB);
    size_t cap = kInlineBldCacheSlots;
    while (cap < kMaxBldCacheSlots && totalCount * 2 > cap) {
        cap <<= 1;
    }

    BldPtrOwnerSlot* slots = nullptr;
    if (cap == kInlineBldCacheSlots) {
        memset(t_bldOwnerCache.inlineSlots, 0, sizeof(t_bldOwnerCache.inlineSlots));
        slots = t_bldOwnerCache.inlineSlots;
    } else {
        t_bldOwnerCache.overflowSlots.assign(cap, BldPtrOwnerSlot{});
        slots = t_bldOwnerCache.overflowSlots.data();
    }

    EnsureOwnerLock();
    EnterCriticalSection(&g_ownerLock);
    const uint64_t lockedGen = g_ownerMapGen.load(std::memory_order_acquire);
    const bool ok = PopulateBldCacheLockedSeh(slots, cap - 1, bldB, bldE, conB, conE);
    LeaveCriticalSection(&g_ownerLock);

    if (ok) {
        t_bldOwnerCache.slots = slots;
        t_bldOwnerCache.mask = cap - 1;
        t_bldOwnerCache.cachedGen = lockedGen;
        t_bldOwnerCache.cachedWorld = world;
        t_bldOwnerCache.cachedBldBegin = bldB;
        t_bldOwnerCache.cachedBldEnd   = bldE;
        t_bldOwnerCache.cachedConBegin = conB;
        t_bldOwnerCache.cachedConEnd   = conE;
        g_bldCacheRebuildCount.fetch_add(1, std::memory_order_relaxed);
    } else {
        t_bldOwnerCache.slots = nullptr;
        t_bldOwnerCache.mask = 0;
        t_bldOwnerCache.cachedGen = 0;
    }
}

void TwoStates_GetActiveBldPtrCacheView(const BldPtrOwnerSlot** outSlots, size_t* outMask)
{
    const uint64_t gen = g_ownerMapGen.load(std::memory_order_acquire);
    if (t_bldOwnerCache.slots && t_bldOwnerCache.cachedGen == gen) {
        *outSlots = t_bldOwnerCache.slots;
        *outMask  = t_bldOwnerCache.mask;
    } else {
        *outSlots = nullptr;
        *outMask  = 0;
    }
}

int LookupBuildingOwnerCached(const BYTE* bld)
{
    const BldPtrOwnerSlot* slots = nullptr;
    size_t mask = 0;
    TwoStates_GetActiveBldPtrCacheView(&slots, &mask);
    return LookupBldPtrOwnerInSlots(slots, mask, bld);
}

int TwoStates_LookupBuildingOwnerCachedForTest(const BYTE* bld)
{
    if (g_exeBase) EnsureBldPtrOwnerCache(g_exeBase + WORLD_RVA);
    return LookupBuildingOwnerCached(bld);
}

int TwoStates_GetBuildingOwnerSlot(const BYTE* buildingPtr)
{
    return ResolveBuildingOwnerFast(buildingPtr);
}

int ResolveVehicleOwnerFast(const BYTE* v)
{
    if (!v) return 1;
    int owner = 1;
    DiagLog_BeginSafeSeh();
    __try {
        int id = *(const int*)(v + VEH_ID_OFFSET);
        owner = TwoStates_GetVehicleOwner(id, v);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        owner = 1;
    }
    DiagLog_EndSafeSeh();
    return owner;
}

struct VehIdOwnerSlot {
    int32_t vehId;
    uint8_t owner;
    uint8_t occupied;
    uint8_t pad[2];
};
struct VehPtrOwnerSlot {
    const BYTE* ptr;
    uint8_t     owner;
    uint8_t     pad[7];
};
static_assert(sizeof(VehPtrOwnerSlot) == 16, "VehPtrOwnerSlot must be 16 bytes");

struct VehIdOwnerCache {
    VehIdOwnerSlot inlineSlots[512] = {};
    std::vector<VehIdOwnerSlot> overflowSlots;
    VehIdOwnerSlot* slots = nullptr;
    size_t mask = 0;
    bool empty = true;

    VehPtrOwnerSlot inlinePtrSlots[512] = {};
    std::vector<VehPtrOwnerSlot> overflowPtrSlots;
    VehPtrOwnerSlot* ptrSlots = nullptr;
    size_t ptrMask = 0;
    bool ptrEmpty = true;

    uint8_t orbitOwners[1024] = {};
    uint16_t orbitCount = 0;

    uint64_t cachedGen = 0;
};
static thread_local VehIdOwnerCache t_vehOwnerCache;

static void RebuildVehIdSlotsLocked()
{
    const size_t n = g_vehicleOwners.size();
    t_vehOwnerCache.empty = (n == 0);
    if (n == 0) {
        t_vehOwnerCache.slots = t_vehOwnerCache.inlineSlots;
        t_vehOwnerCache.mask = 0;
        return;
    }
    size_t cap = 512;
    while (cap < 262144 && n * 2 > cap) cap <<= 1;
    VehIdOwnerSlot* slots = nullptr;
    if (cap == 512) {
        memset(t_vehOwnerCache.inlineSlots, 0, sizeof(t_vehOwnerCache.inlineSlots));
        slots = t_vehOwnerCache.inlineSlots;
    } else {
        t_vehOwnerCache.overflowSlots.assign(cap, VehIdOwnerSlot{});
        slots = t_vehOwnerCache.overflowSlots.data();
    }
    const size_t mask = cap - 1;
    for (const auto& kv : g_vehicleOwners) {
        if (kv.first < 0 || (kv.second != 1 && kv.second != 2)) continue;
        size_t idx = (size_t)((uint32_t)kv.first * 2654435761u) & mask;
        for (size_t probe = 0; probe <= mask; ++probe) {
            if (!slots[idx].occupied || slots[idx].vehId == kv.first) {
                slots[idx].vehId = kv.first;
                slots[idx].owner = static_cast<uint8_t>(kv.second);
                slots[idx].occupied = 1;
                break;
            }
            idx = (idx + 1) & mask;
        }
    }
    t_vehOwnerCache.slots = slots;
    t_vehOwnerCache.mask = mask;
}

static void RebuildVehPtrSlotsLocked()
{
    const size_t n = g_vehiclePtrOwners.size();
    t_vehOwnerCache.ptrEmpty = (n == 0);
    if (n == 0) {
        t_vehOwnerCache.ptrSlots = t_vehOwnerCache.inlinePtrSlots;
        t_vehOwnerCache.ptrMask = 0;
        return;
    }
    size_t cap = 512;
    while (cap < 262144 && n * 2 > cap) cap <<= 1;
    VehPtrOwnerSlot* slots = nullptr;
    if (cap == 512) {
        memset(t_vehOwnerCache.inlinePtrSlots, 0, sizeof(t_vehOwnerCache.inlinePtrSlots));
        slots = t_vehOwnerCache.inlinePtrSlots;
    } else {
        t_vehOwnerCache.overflowPtrSlots.assign(cap, VehPtrOwnerSlot{});
        slots = t_vehOwnerCache.overflowPtrSlots.data();
    }
    const size_t mask = cap - 1;
    for (const auto& kv : g_vehiclePtrOwners) {
        if (!kv.first || (kv.second != 1 && kv.second != 2)) continue;
        size_t idx = HashBldPtr(kv.first) & mask;
        for (size_t probe = 0; probe <= mask; ++probe) {
            if (slots[idx].ptr == nullptr || slots[idx].ptr == kv.first) {
                slots[idx].ptr = kv.first;
                slots[idx].owner = kv.second;
                break;
            }
            idx = (idx + 1) & mask;
        }
    }
    t_vehOwnerCache.ptrSlots = slots;
    t_vehOwnerCache.ptrMask = mask;
}

static void EnsureVehIdOwnerCache()
{
    const uint64_t gen = g_vehOwnerMapGen.load(std::memory_order_acquire);
    if (t_vehOwnerCache.slots != nullptr && t_vehOwnerCache.ptrSlots != nullptr &&
        t_vehOwnerCache.cachedGen == gen) {
        return;
    }
    EnsureOwnerLock();
    EnterCriticalSection(&g_ownerLock);
    const uint64_t lockedGen = g_vehOwnerMapGen.load(std::memory_order_acquire);
    RebuildVehIdSlotsLocked();
    RebuildVehPtrSlotsLocked();
    const size_t orbN = g_orbitOwners.size() < 1024u ? g_orbitOwners.size() : 1024u;
    if (orbN > 0) {
        memcpy(t_vehOwnerCache.orbitOwners, g_orbitOwners.data(), orbN);
    }
    t_vehOwnerCache.orbitCount = static_cast<uint16_t>(orbN);
    t_vehOwnerCache.cachedGen = lockedGen;
    LeaveCriticalSection(&g_ownerLock);
}

static int LookupVehPtrOwnerInSlots(const VehPtrOwnerSlot* slots, size_t mask, const BYTE* vehPtr)
{
    if (!vehPtr || !slots || !IsPointerLikeX64((uintptr_t)vehPtr)) return 0;
    size_t idx = HashBldPtr(vehPtr) & mask;
    for (size_t probe = 0; probe <= mask; ++probe) {
        const BYTE* p = slots[idx].ptr;
        if (p == vehPtr) return static_cast<int>(slots[idx].owner);
        if (p == nullptr) break;
        idx = (idx + 1) & mask;
    }
    return 0;
}

void TwoStates_PrimeVehOwnerCache()
{
    EnsureVehIdOwnerCache();
}

static int LookupVehPtrOwnerInCache(const BYTE* vehPtr)
{
    if (!vehPtr || !IsPointerLikeX64((uintptr_t)vehPtr)) return 0;
    EnsureVehIdOwnerCache();
    if (t_vehOwnerCache.ptrEmpty || !t_vehOwnerCache.ptrSlots) return 0;
    return LookupVehPtrOwnerInSlots(t_vehOwnerCache.ptrSlots, t_vehOwnerCache.ptrMask, vehPtr);
}

static int LookupVehIdOwnerInCache(int vehicleId)
{
    if (vehicleId < 0) return 0;
    EnsureVehIdOwnerCache();
    if (t_vehOwnerCache.empty || !t_vehOwnerCache.slots) return 0;
    const size_t mask = t_vehOwnerCache.mask;
    const VehIdOwnerSlot* slots = t_vehOwnerCache.slots;
    size_t idx = (size_t)((uint32_t)vehicleId * 2654435761u) & mask;
    for (size_t probe = 0; probe <= mask; ++probe) {
        if (!slots[idx].occupied) break;
        if (slots[idx].vehId == vehicleId) return static_cast<int>(slots[idx].owner);
        idx = (idx + 1) & mask;
    }
    return 0;
}

static bool ReadWorldVehiclesVec(const BYTE* world, BYTE** const** outArr, int* outCount)
{
    *outArr = nullptr;
    *outCount = 0;
    const BYTE* vecHdr = world ? (world + WORLD_VEHICLES_OFFSET)
                               : (g_exeBase ? (g_exeBase + VEC_VEHICLES_BEGIN_RVA) : nullptr);
    uintptr_t begin = 0;
    size_t count = 0;
    if (!SafeReadPtrVecBounds(vecHdr, &begin, &count, 200000u)) return false;
    *outArr = reinterpret_cast<BYTE** const*>(begin);
    *outCount = static_cast<int>(count);
    return true;
}

int FindVehicleSlotInWorldVec(const BYTE* world, const BYTE* vehiclePtr)
{
    if (!vehiclePtr) return -1;
    BYTE** const* arr = nullptr;
    int count = 0;
    if (!ReadWorldVehiclesVec(world, &arr, &count)) return -1;
    for (int i = 0; i < count; ++i) {
        const BYTE* cur = nullptr;
        if (SafeReadPod(reinterpret_cast<const BYTE* const*>(arr) + i, &cur) && cur == vehiclePtr) {
            return i;
        }
    }
    return -1;
}

static int GetStrictBuildingOwnerSafe(const BYTE* bld)
{
    if (!bld || !IsPointerLikeX64((uintptr_t)bld)) return 0;
    float bx = 0.0f, bz = 0.0f;
    int bldId = 0;
    if (!SafeReadPod(bld + OBJ_POS_OFFSET, &bx) ||
        !SafeReadPod(bld + OBJ_POS_OFFSET + 8, &bz) ||
        !isfinite(bx) || !isfinite(bz) || fabsf(bx) >= 50000.0f || fabsf(bz) >= 50000.0f) {
        return 0;
    }
    (void)SafeReadPod(bld, &bldId);
    const int posKey = TwoStates_BuildingPosKey(bx, bz);
    if (posKey > 0 || bldId > 2) {
        EnsureOwnerLock();
        EnterCriticalSection(&g_ownerLock);
        int found = 0;
        if (posKey > 0) {
            auto itPos = g_buildingOwners.find(posKey);
            if (itPos != g_buildingOwners.end()) found = itPos->second;
        }
        if (found != 1 && found != 2 && bldId > 2 && bldId != posKey) {
            auto itId = g_buildingOwners.find(bldId);
            if (itId != g_buildingOwners.end()) found = itId->second;
        }
        LeaveCriticalSection(&g_ownerLock);
        if (found == 1 || found == 2) return found;
    }
    const int zone = TwoStates_GetZoneAt(bx, bz);
    return (zone == 1 || zone == 2) ? zone : 0;
}

static void CountStopVecStrictOwners(const BYTE* vecHdr, int* ioC1, int* ioC2, int* ioFirst)
{
    uintptr_t begin = 0;
    size_t rawCount = 0;
    if (!SafeReadPtrVecBounds(vecHdr, &begin, &rawCount, 65536u)) return;
    const size_t limit = rawCount < 2048u ? rawCount : 2048u;
    const BYTE* const* stops = reinterpret_cast<const BYTE* const*>(begin);
    for (size_t i = 0; i < limit; ++i) {
        const BYTE* bld = nullptr;
        if (!SafeReadPod(&stops[i], &bld) || !bld) continue;
        const int owner = GetStrictBuildingOwnerSafe(bld);
        if (owner == 1) {
            (*ioC1)++;
            if (*ioFirst == 0) *ioFirst = 1;
        } else if (owner == 2) {
            (*ioC2)++;
            if (*ioFirst == 0) *ioFirst = 2;
        }
    }
}

static void CollectVehicleStopOwnerCounts(const BYTE* veh, int* outC1, int* outC2, int* outFirst)
{
    *outC1 = 0;
    *outC2 = 0;
    *outFirst = 0;
    if (!veh || !IsPointerLikeX64((uintptr_t)veh)) return;
    CountStopVecStrictOwners(veh + VEH_STOP_BLD_PTR_VEC_OFF, outC1, outC2, outFirst);
    const BYTE* linePtr = nullptr;
    if (SafeReadPod(veh + VEH_ASSIGNED_LINE_PTR_OFF, &linePtr) &&
        linePtr && IsPointerLikeX64((uintptr_t)linePtr)) {
        CountStopVecStrictOwners(linePtr + LINE_STOPS_BLD_VEC_BEGIN_OFF, outC1, outC2, outFirst);
    }
}

static bool HasVisitedVeh(const BYTE* const* visited, int visitedCount, const BYTE* veh)
{
    for (int i = 0; i < visitedCount; ++i) {
        if (visited[i] == veh) return true;
    }
    return false;
}

static int InferUnambiguousLegacyVehOwnerImpl(const BYTE* veh, const BYTE** visited, int* ioVisitedCount)
{
    if (!veh || !IsPointerLikeX64((uintptr_t)veh)) return 0;
    if (*ioVisitedCount >= 16 || HasVisitedVeh(visited, *ioVisitedCount, veh)) return 0;
    visited[(*ioVisitedCount)++] = veh;

    const BYTE* home = nullptr;
    if (SafeReadPod(veh + VEH_HOME_OFFSET, &home) && home && IsPointerLikeX64((uintptr_t)home)) {
        const int homeOwner = GetStrictBuildingOwnerSafe(home);
        if (homeOwner == 1 || homeOwner == 2) return homeOwner;
        return 0; // Ambiguous border-zone home: never let a single customs stop flip it.
    }
    const BYTE* depot = nullptr;
    if (SafeReadPod(veh + VEH_DEPOT_OFFSET, &depot) && depot && IsPointerLikeX64((uintptr_t)depot)) {
        const int depotOwner = GetStrictBuildingOwnerSafe(depot);
        if (depotOwner == 1 || depotOwner == 2) return depotOwner;
        return 0;
    }
    int c1 = 0, c2 = 0, first = 0;
    CollectVehicleStopOwnerCounts(veh, &c1, &c2, &first);
    if (c1 > 0 && c2 == 0) return 1;
    if (c2 > 0 && c1 == 0) return 2;
    if (c1 > 0 && c2 > 0) return 0; // Cross-border route: leave ambiguous legacy entry untouched.

    static const size_t kParentVehOffs[3] = {
        VEH_PARENT_PTR_OFFSET, VEH_LINK_PTR_OFFSET, VEH_SPACE_DOCK_PARTNER_OFFSET
    };
    for (size_t i = 0; i < 3; ++i) {
        const BYTE* relVeh = nullptr;
        if (SafeReadPod(veh + kParentVehOffs[i], &relVeh) &&
            relVeh && IsPointerLikeX64((uintptr_t)relVeh) &&
            !HasVisitedVeh(visited, *ioVisitedCount, relVeh)) {
            const int relOwner = InferUnambiguousLegacyVehOwnerImpl(relVeh, visited, ioVisitedCount);
            if (relOwner == 1 || relOwner == 2) return relOwner;
        }
    }
    return 0;
}

int InferUnambiguousLegacyVehicleOwner(const BYTE* /*world*/, const BYTE* veh)
{
    const BYTE* visited[16] = {};
    int visitedCount = 0;
    return InferUnambiguousLegacyVehOwnerImpl(veh, visited, &visitedCount);
}

static int FindFirstZoneStopRaw(const BYTE* vecHdr)
{
    const uintptr_t beg = *(const uintptr_t*)vecHdr;
    const uintptr_t end = *(const uintptr_t*)((const BYTE*)vecHdr + 8);
    if (!beg || end <= beg || (beg & 7u) != 0 || (end & 7u) != 0 || !IsPointerLikeX64(beg)) return 0;
    const size_t rawCount = static_cast<size_t>((end - beg) / sizeof(BYTE*));
    if (rawCount == 0 || rawCount > 65536u) return 0;
    const size_t limit = rawCount < 2048u ? rawCount : 2048u;
    const BYTE* const* stops = reinterpret_cast<const BYTE* const*>(beg);
    for (size_t i = 0; i < limit; ++i) {
        const BYTE* bld = stops[i];
        if (!bld || !IsPointerLikeX64((uintptr_t)bld)) continue;
        const float bx = *(const float*)(bld + OBJ_POS_OFFSET);
        const float bz = *(const float*)(bld + OBJ_POS_OFFSET + 8);
        if (!isfinite(bx) || !isfinite(bz) || fabsf(bx) >= 50000.0f || fabsf(bz) >= 50000.0f) continue;
        const int zone = TwoStates_GetZoneAt(bx, bz);
        if (zone == 1 || zone == 2) return zone;
    }
    return 0;
}

static int ResolveVehPtrOwnerRawImpl(const BYTE* veh, const BldPtrOwnerSlot* bldSlots, size_t bldMask,
                                     const VehPtrOwnerSlot* vehSlots, size_t vehMask,
                                     const BYTE** visited, int* ioVisitedCount)
{
    if (!veh || !IsPointerLikeX64((uintptr_t)veh)) return 1;
    if (*ioVisitedCount >= 16 || HasVisitedVeh(visited, *ioVisitedCount, veh)) return 0;
    visited[(*ioVisitedCount)++] = veh;

    // Lock-free, raw-read-only: never acquires g_ownerLock or invokes SafeReadPod inside outer SEH.
    // Never consult transient VEH_CUR_BLD_OFFSET / VEH_STOPPED_BLD_OFFSET.
    const BYTE* home = *(const BYTE* const*)(veh + VEH_HOME_OFFSET);
    if (!home || !IsPointerLikeX64((uintptr_t)home)) {
        home = *(const BYTE* const*)(veh + VEH_DEPOT_OFFSET);
    }
    if (home && IsPointerLikeX64((uintptr_t)home)) {
        return LookupBldPtrOwnerInSlotsRawOnly(bldSlots, bldMask, home);
    }
    static const size_t kParentVehOffs[3] = {
        VEH_PARENT_PTR_OFFSET, VEH_LINK_PTR_OFFSET, VEH_SPACE_DOCK_PARTNER_OFFSET
    };
    for (size_t i = 0; i < 3; ++i) {
        const BYTE* relVeh = *(const BYTE* const*)(veh + kParentVehOffs[i]);
        if (relVeh && IsPointerLikeX64((uintptr_t)relVeh) &&
            !HasVisitedVeh(visited, *ioVisitedCount, relVeh)) {
            if (vehSlots) {
                const int ptrFound = LookupVehPtrOwnerInSlots(vehSlots, vehMask, relVeh);
                if (ptrFound == 1 || ptrFound == 2) return ptrFound;
            }
            const int relOwner = ResolveVehPtrOwnerRawImpl(relVeh, bldSlots, bldMask, vehSlots, vehMask,
                                                          visited, ioVisitedCount);
            if (relOwner == 1 || relOwner == 2) return relOwner;
        }
    }
    int stopOwner = FindFirstZoneStopRaw(veh + VEH_STOP_BLD_PTR_VEC_OFF);
    if (stopOwner == 1 || stopOwner == 2) return stopOwner;
    const BYTE* linePtr = *(const BYTE* const*)(veh + VEH_ASSIGNED_LINE_PTR_OFF);
    if (linePtr && IsPointerLikeX64((uintptr_t)linePtr)) {
        stopOwner = FindFirstZoneStopRaw(linePtr + LINE_STOPS_BLD_VEC_BEGIN_OFF);
        if (stopOwner == 1 || stopOwner == 2) return stopOwner;
    }
    const int32_t orbitIdx = *(const int32_t*)(veh + VEH_ORBIT_INDEX_OFFSET);
    if (orbitIdx >= 0) {
        const BYTE* vt = *(const BYTE* const*)(veh + VEH_TYPE_PTR_OFFSET);
        bool maybeSpace = !vt || !IsPointerLikeX64((uintptr_t)vt) ||
                          *(const uint8_t*)(vt + VEH_TYPE_ROCKET_FLAG_OFFSET) != 0 ||
                          *(const uint8_t*)(vt + VEH_TYPE_SPACECRAFT_FLAG_OFFSET) != 0 ||
                          *(const uint8_t*)(vt + VEH_TYPE_SPACE_REENTRY_FLAG_OFFSET) != 0 ||
                          *(const int32_t*)(veh + VEH_ROCKET_FLIGHT_STATE_OFFSET) != 0;
        if (maybeSpace && (size_t)orbitIdx < t_vehOwnerCache.orbitCount) {
            return (t_vehOwnerCache.orbitOwners[orbitIdx] == 2u) ? 2 : 1;
        }
    }
    const float vx = *(const float*)(veh + VEH_POS_OFFSET);
    const float vz = *(const float*)(veh + VEH_POS_OFFSET + 8);
    if (!isfinite(vx) || !isfinite(vz)) return 1;
    return (TwoStates_BorderSignedDistance(vx, vz) < 0.0f) ? 1 : 2;
}

int InferInitialVehicleOwner(const BYTE* world, const BYTE* veh)
{
    if (!veh || !IsPointerLikeX64((uintptr_t)veh)) return 1;
    const BYTE* w = world ? world : (g_exeBase ? (g_exeBase + WORLD_RVA) : nullptr);
    if (w) EnsureBldPtrOwnerCache(w);
    // Outside outer SEH: prefer explicit building owners for schedule stops before lock-free raw fallback.
    const BYTE* home = nullptr;
    if (!SafeReadPod(veh + VEH_HOME_OFFSET, &home) || !home || !IsPointerLikeX64((uintptr_t)home)) {
        home = nullptr;
        (void)SafeReadPod(veh + VEH_DEPOT_OFFSET, &home);
    }
    if (home && IsPointerLikeX64((uintptr_t)home)) {
        return LookupBuildingOwnerCached(home);
    }
    int c1 = 0, c2 = 0, firstStopOwner = 0;
    CollectVehicleStopOwnerCounts(veh, &c1, &c2, &firstStopOwner);
    if (firstStopOwner == 1 || firstStopOwner == 2) return firstStopOwner;

    EnsureVehIdOwnerCache();
    const BldPtrOwnerSlot* bldSlots = nullptr;
    size_t bldMask = 0;
    TwoStates_GetActiveBldPtrCacheView(&bldSlots, &bldMask);
    const VehPtrOwnerSlot* vehSlots = (!t_vehOwnerCache.ptrEmpty) ? t_vehOwnerCache.ptrSlots : nullptr;
    const size_t vehMask = t_vehOwnerCache.ptrMask;
    int owner = 1;
    DiagLog_BeginSafeSeh();
    __try {
        const BYTE* visited[16] = {};
        int visitedCount = 0;
        const int r = ResolveVehPtrOwnerRawImpl(veh, bldSlots, bldMask, vehSlots, vehMask, visited, &visitedCount);
        owner = (r == 2) ? 2 : 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        owner = 1;
    }
    DiagLog_EndSafeSeh();
    return owner;
}

static int ResolveVehicleOwnerFallbackRaw(const BYTE* veh, const BldPtrOwnerSlot* bldSlots, size_t bldMask)
{
    const VehPtrOwnerSlot* vehSlots = (!t_vehOwnerCache.ptrEmpty) ? t_vehOwnerCache.ptrSlots : nullptr;
    const size_t vehMask = t_vehOwnerCache.ptrMask;
    const BYTE* visited[16] = {};
    int visitedCount = 0;
    const int r = ResolveVehPtrOwnerRawImpl(veh, bldSlots, bldMask, vehSlots, vehMask, visited, &visitedCount);
    return (r == 2) ? 2 : 1;
}

enum class CitRawKind : uint8_t { PosOwner = 0, NormalBld = 1, TouristBld = 2, RidingVeh = 3 };

struct CitRawTarget {
    CitRawKind  kind;
    int         posOwner;
    const BYTE* ptr;
};

static CitRawTarget ExtractUnhousedCitizenTargetRaw(const BYTE* cit)
{
    const bool isTourist = (*(const int32_t*)(cit + CIT_INFANT_FLAG_OFFSET) != 0);
    static const size_t kCitFallbackBldOffs[7] = { 0x58, 0x28, 0x40, 0x38, 0x78, 0x80, 0x88 };
    for (size_t i = 0; i < 7; ++i) {
        const BYTE* b = *(const BYTE* const*)(cit + kCitFallbackBldOffs[i]);
        if (!IsPointerLikeX64((uintptr_t)b)) continue;
        const float bx = *(const float*)(b + OBJ_POS_OFFSET);
        const float bz = *(const float*)(b + OBJ_POS_OFFSET + 8);
        if (isfinite(bx) && isfinite(bz) && fabsf(bx) < 50000.0f && fabsf(bz) < 50000.0f) {
            return { isTourist ? CitRawKind::TouristBld : CitRawKind::NormalBld, 1, b };
        }
    }
    const BYTE* veh = *(const BYTE* const*)(cit + CIT_RIDING_VEHICLE_PTR_OFF);
    if (IsPointerLikeX64((uintptr_t)veh)) {
        return { CitRawKind::RidingVeh, 1, veh };
    }
    if (g_simLoopCurrentBuilding) {
        return { isTourist ? CitRawKind::TouristBld : CitRawKind::NormalBld, 1, g_simLoopCurrentBuilding };
    }
    const float x = *(const float*)(cit + CIT_POS_OFFSET);
    const float z = *(const float*)(cit + CIT_POS_OFFSET + 8);
    const int posOwner = (isfinite(x) && isfinite(z) && TwoStates_BorderSignedDistance(x, z) > 0.0f) ? 2 : 1;
    return { CitRawKind::PosOwner, posOwner, nullptr };
}

static CitRawTarget ExtractCitizenOwnerTargetSeh(const BYTE* cit)
{
    CitRawTarget out = { CitRawKind::PosOwner, 1, nullptr };
    DiagLog_BeginSafeSeh();
    __try {
        const BYTE* home = *(const BYTE* const*)(cit + CIT_HOME_BUILDING_OFFSET);
        if (home && IsPointerLikeX64((uintptr_t)home)) {
            out = { CitRawKind::NormalBld, 1, home };
        } else {
            const BYTE* parent = *(const BYTE* const*)(cit + CIT_PARENT_OFFSET);
            const BYTE* parentHome = (parent && IsPointerLikeX64((uintptr_t)parent))
                ? *(const BYTE* const*)(parent + CIT_HOME_BUILDING_OFFSET)
                : nullptr;
            if (parentHome && IsPointerLikeX64((uintptr_t)parentHome)) {
                out = { CitRawKind::NormalBld, 1, parentHome };
            } else {
                out = ExtractUnhousedCitizenTargetRaw(cit);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out = { CitRawKind::PosOwner, 1, nullptr };
    }
    DiagLog_EndSafeSeh();
    return out;
}

template <int (*ResolveBldFn)(const BYTE*)>
static int ResolveCitizenOwnerImpl(const BYTE* cit)
{
    if (!cit || !IsPointerLikeX64((uintptr_t)cit)) return 1;
    const CitRawTarget t = ExtractCitizenOwnerTargetSeh(cit);
    if (t.kind == CitRawKind::NormalBld)  return ResolveBldFn(t.ptr);
    if (t.kind == CitRawKind::TouristBld) return ResolveCustomsTourismOwner(t.ptr);
    if (t.kind == CitRawKind::RidingVeh)  return ResolveVehicleOwnerFast(t.ptr);
    return t.posOwner;
}

int ResolveCitizenOwnerRawUnsafe(const BYTE* cit, const BYTE* home, const BYTE* parent,
                                 const BldPtrOwnerSlot* slots, size_t mask)
{
    if (home && IsPointerLikeX64((uintptr_t)home)) {
        return LookupBldPtrOwnerInSlotsRawOnly(slots, mask, home);
    }
    const BYTE* parentHome = (parent && IsPointerLikeX64((uintptr_t)parent))
        ? *(const BYTE* const*)(parent + CIT_HOME_BUILDING_OFFSET)
        : nullptr;
    if (parentHome && IsPointerLikeX64((uintptr_t)parentHome)) {
        return LookupBldPtrOwnerInSlotsRawOnly(slots, mask, parentHome);
    }
    const CitRawTarget t = ExtractUnhousedCitizenTargetRaw(cit);
    if (t.kind == CitRawKind::NormalBld)  return LookupBldPtrOwnerInSlotsRawOnly(slots, mask, t.ptr);
    if (t.kind == CitRawKind::TouristBld) return ResolveCustomsTourismOwnerRawUnsafe(t.ptr, slots, mask);
    if (t.kind == CitRawKind::RidingVeh) {
        if (!t_vehOwnerCache.ptrEmpty && t_vehOwnerCache.ptrSlots) {
            const int found = LookupVehPtrOwnerInSlots(t_vehOwnerCache.ptrSlots, t_vehOwnerCache.ptrMask, t.ptr);
            if (found == 1 || found == 2) return found;
        }
        return ResolveVehicleOwnerFallbackRaw(t.ptr, slots, mask);
    }
    return t.posOwner;
}

int ResolveCitizenOwnerFast(const BYTE* cit)
{
    return ResolveCitizenOwnerImpl<&ResolveBuildingOwnerFast>(cit);
}

int ResolveCitizenOwnerCached(const BYTE* cit)
{
    return ResolveCitizenOwnerImpl<&LookupBuildingOwnerCached>(cit);
}

int TwoStates_ResolveCitizenOwnerCachedForTest(const BYTE* cit)
{
    if (g_exeBase) EnsureBldPtrOwnerCache(g_exeBase + WORLD_RVA);
    return ResolveCitizenOwnerCached(cit);
}

int TwoStates_ResolveCitizenOwnerForTest(const BYTE* citizen)
{
    return ResolveCitizenOwnerFast(citizen);
}

// ---------------------------------------------------------------------------
// Installation
// ---------------------------------------------------------------------------

int TwoStates_InstallInlineHookTable(const TwoStatesInlineHookSpec* specs, size_t count)
{
    if (!g_exeBase || !specs) return 0;
    int ok = 0;
    for (size_t i = 0; i < count; ++i) {
        const TwoStatesInlineHookSpec& s = specs[i];
        ok += InstallInlineHook(g_exeBase + s.rva, s.hook, s.orig, s.expect, s.expectLen, s.name);
    }
    return ok;
}

bool TwoStates_Install()
{
    EnsureOwnerLock();
    TwoStates_LoadSettings();
    TwoStates_MountSaveBank(false);
    TwoStates_InitTerrainHeightFn();

    int ok = TwoStates_InstallTerrainIatHooks();
    int saveOk = TwoStates_InstallPersistenceHooks();

    Logf("republicmp  TWO_STATES: startup hooks ready (terrain=%d/4, master_save=%d, 79 session hooks deferred for clean singleplayer, heightFn=%p)",
         ok, saveOk, (void*)g_collisionTerrainHeight);
    return ok == 4;
}

void TwoStates_RequestSessionHooksInstall()
{
    if (g_sessionHooksInstalled.load(std::memory_order_acquire) ||
        g_sessionHooksRequested.load(std::memory_order_acquire)) {
        return;
    }
    EnsureOwnerLock();
    EnterCriticalSection(&g_ownerLock);
    if (!g_sessionHooksInstalled.load(std::memory_order_acquire)) {
        g_sessionHooksRequested.store(true, std::memory_order_release);
    }
    LeaveCriticalSection(&g_ownerLock);
}

void TwoStates_CancelPendingSessionHooksInstall()
{
    if (g_sessionHooksInstalled.load(std::memory_order_acquire) ||
        !g_sessionHooksRequested.load(std::memory_order_acquire)) {
        return;
    }
    EnsureOwnerLock();
    EnterCriticalSection(&g_ownerLock);
    if (!g_sessionHooksInstalled.load(std::memory_order_acquire)) {
        g_sessionHooksRequested.store(false, std::memory_order_release);
    }
    LeaveCriticalSection(&g_ownerLock);
}

bool TwoStates_HasPendingSessionHooksInstall()
{
    return g_sessionHooksRequested.load(std::memory_order_acquire) &&
           !g_sessionHooksInstalled.load(std::memory_order_acquire);
}

bool TwoStates_AreSessionHooksInstalled()
{
    return g_sessionHooksInstalled.load(std::memory_order_acquire);
}

bool TwoStates_IsWorldLoadPrepared()
{
    return g_beforeLoadPrepared;
}

bool TwoStates_ShouldBlockUnloadedWorldAccess(bool persistenceHooksInstalled, bool econHooksInstalled, bool worldLoaded)
{
    return (persistenceHooksInstalled || econHooksInstalled) && !worldLoaded;
}

bool TwoStates_ShouldBlockUnloadedWorldAccessForTest(bool persistenceHooksInstalled, bool econHooksInstalled, bool worldLoaded)
{
    return TwoStates_ShouldBlockUnloadedWorldAccess(persistenceHooksInstalled, econHooksInstalled, worldLoaded);
}

bool TwoStates_IsUnloadedRealGameWorld()
{
    return TwoStates_ShouldBlockUnloadedWorldAccess(
        TwoStates_ArePersistenceHooksInstalled(),
        TwoStates_AreEconHooksInstalled(),
        SaveSync_IsWorldLoaded());
}

bool TwoStates_ShouldApplyLiveWorldOnJoin(bool hasExeBase, bool beforeLoadPrepared,
                                          bool worldLoading, bool unloadedRealWorld)
{
    return hasExeBase && !beforeLoadPrepared && !worldLoading && !unloadedRealWorld;
}

int TwoStates_InstallPendingSessionHooksOnMainThread()
{
    if (!g_exeBase) return 0;
    if (!TwoStates_HasPendingSessionHooksInstall()) {
        return g_sessionHooksInstalledCount.load(std::memory_order_acquire);
    }
    EnsureOwnerLock();
    EnterCriticalSection(&g_ownerLock);
    int econOk = g_sessionHooksInstalledCount.load(std::memory_order_acquire);
    if (g_exeBase != nullptr &&
        g_sessionHooksRequested.load(std::memory_order_acquire) &&
        !g_sessionHooksInstalled.load(std::memory_order_acquire)) {
        econOk = 0;
        econOk += TwoStates_InstallEconHooks();
        econOk += TwoStates_InstallSimHooks();
        econOk += TwoStates_InstallResearchHooks();
        econOk += TwoStates_InstallOverlayHooks();
        econOk += TwoStates_InstallSpaceHooks();
        g_sessionHooksInstalledCount.store(econOk, std::memory_order_release);
        g_sessionHooksInstalled.store(true, std::memory_order_release);
        g_sessionHooksRequested.store(false, std::memory_order_release);
        Logf("republicmp  TWO_STATES: lazy co-op session hooks installed (%d/79)", econOk);
    }
    LeaveCriticalSection(&g_ownerLock);
    return econOk;
}

void TwoStates_ResetLazyHooksStateForTest()
{
    EnsureOwnerLock();
    EnterCriticalSection(&g_ownerLock);
    g_sessionHooksRequested.store(false, std::memory_order_release);
    g_sessionHooksInstalled.store(false, std::memory_order_release);
    g_sessionHooksInstalledCount.store(0, std::memory_order_release);
    LeaveCriticalSection(&g_ownerLock);
}

// ---------------------------------------------------------------------------
// Configuration & Lifecycle
// ---------------------------------------------------------------------------

void TwoStates_SetMode(int mode)
{
    g_chosenMode = (mode == COOP_MODE_TWO_STATES) ? COOP_MODE_TWO_STATES : COOP_MODE_ONE_STATE;
    if (!g_inSession) g_sessionMode = g_chosenMode;
}

int TwoStates_GetMode()
{
    return g_inSession ? (int)g_sessionMode : (int)g_chosenMode;
}

bool TwoStates_IsActive()
{
    return g_inSession && g_sessionMode == COOP_MODE_TWO_STATES;
}

void TwoStates_SetMaxPlayers(int maxPlayers)
{
    if (maxPlayers < REPUBLICMP_TWO_STATES_PLAYERS) maxPlayers = REPUBLICMP_TWO_STATES_PLAYERS;
    if (maxPlayers > REPUBLICMP_MAX_ONE_STATE_PLAYERS) maxPlayers = REPUBLICMP_MAX_ONE_STATE_PLAYERS;
    g_maxPlayers = maxPlayers;
}

int TwoStates_GetMaxPlayers()
{
    int mp = g_maxPlayers;
    if (mp < REPUBLICMP_TWO_STATES_PLAYERS) return REPUBLICMP_TWO_STATES_PLAYERS;
    if (mp > REPUBLICMP_MAX_ONE_STATE_PLAYERS) return REPUBLICMP_MAX_ONE_STATE_PLAYERS;
    return mp;
}

int TwoStates_GetEffectiveMaxPlayers()
{
    if (TwoStates_GetMode() == COOP_MODE_TWO_STATES) {
        return REPUBLICMP_TWO_STATES_PLAYERS;
    }
    return TwoStates_GetMaxPlayers();
}

void TwoStates_SetAllowHotJoin(bool allow)
{
    g_allowHotJoin = allow;
}

bool TwoStates_GetAllowHotJoin()
{
    return g_allowHotJoin;
}

int TwoStates_GetSpeedControlMode()
{
    return ClampCoopSpeedControlMode(g_speedControlMode.load(std::memory_order_acquire));
}

void TwoStates_SetSpeedControlMode(int mode)
{
    const int clamped = ClampCoopSpeedControlMode(mode);
    g_speedControlMode.store(clamped, std::memory_order_release);
    if (!g_inSession || g_isHost) {
        LockstepNet_SetSpeedControlMode(clamped);
    }
}

int TwoStates_CycleSpeedControlMode()
{
    const int next = ClampCoopSpeedControlMode(
        (TwoStates_GetSpeedControlMode() + 1) % (COOP_SPEED_FULL_EQUAL + 1));
    TwoStates_SetSpeedControlMode(next);
    TwoStates_SaveSettings();
    return next;
}

bool TwoStates_ApplyAutoSpeedModeEnv()
{
    char envBuf[32] = {};
    const DWORD n = GetEnvironmentVariableA("REPUBLICMP_AUTO_SPEED_MODE", envBuf, sizeof(envBuf));
    if (n == 0 || n >= sizeof(envBuf)) return false;
    const char* p = envBuf;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p == '\0') return false;
    char* endp = nullptr;
    const long parsed = strtol(p, &endp, 10);
    if (!endp || endp == p) return false;
    TwoStates_SetSpeedControlMode(static_cast<int>(parsed));
    return true;
}

void TwoStates_SetBorderHalfWidth(float meters)
{
    if (meters < 50.0f) meters = 50.0f;
    if (meters > 2000.0f) meters = 2000.0f;
    g_borderHalfWidth = meters;
    TwoStates_BumpOwnerMapGen();
}

float TwoStates_GetBorderHalfWidth()
{
    return g_borderHalfWidth;
}

void TwoStates_SetBorderOrientation(int orient)
{
    g_borderOrientation = (orient == COOP_BORDER_DIAGONAL)
        ? COOP_BORDER_DIAGONAL
        : COOP_BORDER_VERTICAL;
    TwoStates_BumpOwnerMapGen();
}

int TwoStates_GetBorderOrientation()
{
    return g_borderOrientation;
}

float TwoStates_BorderSignedDistance(float x, float z)
{
    if (g_borderOrientation == COOP_BORDER_DIAGONAL) {
        return (x - z) * 0.70710678f;
    }
    return x;
}

void TwoStates_NotePreloadBorderSettingEdited(bool editedOrient, bool editedWidth)
{
    if (editedOrient) g_menuBorderOrientOverride = true;
    if (editedWidth)  g_menuBorderWidthOverride = true;
}

void TwoStates_NotePreloadMaxPlayersEdited()
{
    g_menuMaxPlayersOverride = true;
}

void TwoStates_NotePreloadSpeedModeEdited()
{
    g_menuSpeedModeOverride = true;
}

bool TwoStates_TakePreloadSpeedModeEdited()
{
    const bool edited = g_menuSpeedModeOverride;
    g_menuSpeedModeOverride = false;
    return edited;
}

void TwoStates_SetFullStartingCapital(bool full)
{
    g_fullStartingCapital = full;
}

bool TwoStates_GetFullStartingCapital()
{
    return g_fullStartingCapital;
}

int TwoStates_LocalState()
{
    if (g_inSession) return g_isHost ? 1 : 2;
    SessionState st = SaveSync_GetState();
    if (st == SESSION_CLIENT_JOINING || st == SESSION_CLIENT_IN_GAME) return 2;
    return 1;
}

const char* TwoStates_StateName(int state)
{
    const bool isDiag = (g_borderOrientation == COOP_BORDER_DIAGONAL);
    if (state == 1) {
        return isDiag ? Tr("СЗ ССР (Хост)", "NW SSR (Host)")
                      : Tr("Западная ССР (Хост)", "West SSR (Host)");
    }
    if (state == 2) {
        return isDiag ? Tr("ЮВ ССР (Игрок 2)", "SE SSR (Player 2)")
                      : Tr("Восточная ССР (Игрок 2)", "East SSR (Player 2)");
    }
    return Tr("Общая пограничная зона", "Shared Border Zone");
}

void TwoStates_PrepareHostSave(bool isResync, double* outRub, double* outUsd)
{
    TwoStates_RestoreUiMoneySwap();
    DiagLog_BeginSafeSeh();
    __try {
        double worldRub = *WorldRubles();
        double worldUsd = *WorldDollars();
        if (!isResync && !g_loadedFromCoopSave && !g_haveLobbyBaseMoney) {
            g_lobbyBaseWorldRub = worldRub;
            g_lobbyBaseWorldUsd = worldUsd;
            g_haveLobbyBaseMoney = true;
        }
        if (TwoStates_GetMode() == COOP_MODE_TWO_STATES) {
            if (IsUnlimitedMoney()) {
                g_stateRub[0] = 100000000.0;
                g_stateRub[1] = 100000000.0;
                g_stateUsd[0] = 100000000.0;
                g_stateUsd[1] = 100000000.0;
                *WorldRubles()  = 100000000.0;
                *WorldDollars() = 100000000.0;
                g_treasuryInitialized = true;
            } else if (!isResync && !g_treasuryInitialized && !g_loadedFromCoopSave) {
                double baseRub = g_haveLobbyBaseMoney ? g_lobbyBaseWorldRub : worldRub;
                double baseUsd = g_haveLobbyBaseMoney ? g_lobbyBaseWorldUsd : worldUsd;
                if (g_fullStartingCapital) {
                    g_stateRub[0] = baseRub;
                    g_stateRub[1] = baseRub;
                    g_stateUsd[0] = baseUsd;
                    g_stateUsd[1] = baseUsd;
                    *WorldRubles()  = g_stateRub[0] + g_stateRub[1];
                    *WorldDollars() = g_stateUsd[0] + g_stateUsd[1];
                } else {
                    g_stateRub[0] = baseRub * 0.5;
                    g_stateRub[1] = baseRub - g_stateRub[0];
                    g_stateUsd[0] = baseUsd * 0.5;
                    g_stateUsd[1] = baseUsd - g_stateUsd[0];
                    *WorldRubles()  = baseRub;
                    *WorldDollars() = baseUsd;
                }
                g_treasuryInitialized = true;
            } else {
                // Already initialized (either from republicmp_coop.ini or while hosting/re-syncing):
                // attribute any pre-session singleplayer delta on Host to State 1.
                double diffRub = worldRub - (g_stateRub[0] + g_stateRub[1]);
                double diffUsd = worldUsd - (g_stateUsd[0] + g_stateUsd[1]);
                if (!Determinism_IsActive() && !g_loadedFromCoopSave && !g_inSession) {
                    g_stateRub[0] += diffRub;
                    g_stateUsd[0] += diffUsd;
                }
                *WorldRubles()  = g_stateRub[0] + g_stateRub[1];
                *WorldDollars() = g_stateUsd[0] + g_stateUsd[1];
            }
        } else {
            double baseRub = (!isResync && !g_loadedFromCoopSave && g_haveLobbyBaseMoney) ? g_lobbyBaseWorldRub : worldRub;
            double baseUsd = (!isResync && !g_loadedFromCoopSave && g_haveLobbyBaseMoney) ? g_lobbyBaseWorldUsd : worldUsd;
            g_stateRub[0] = baseRub;
            g_stateRub[1] = 0.0;
            g_stateUsd[0] = baseUsd;
            g_stateUsd[1] = 0.0;
            if (!IsUnlimitedMoney() && !isResync && !g_loadedFromCoopSave && g_haveLobbyBaseMoney) {
                *WorldRubles()  = baseRub;
                *WorldDollars() = baseUsd;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
    if (outRub) { outRub[0] = g_stateRub[0]; outRub[1] = g_stateRub[1]; }
    if (outUsd) { outUsd[0] = g_stateUsd[0]; outUsd[1] = g_stateUsd[1]; }
}

bool TwoStates_IsLoadedFromCoopSave()
{
    return g_loadedFromCoopSave;
}

void TwoStates_CaptureLobbyBaseMoney()
{
    TwoStates_RestoreUiMoneySwap();
    if (g_loadedFromCoopSave || g_inSession || SaveSync_IsWaitingForReconnect()) return;
    DiagLog_BeginSafeSeh();
    __try {
        g_lobbyBaseWorldRub = *WorldRubles();
        g_lobbyBaseWorldUsd = *WorldDollars();
        g_haveLobbyBaseMoney = true;
        g_treasuryInitialized = false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_haveLobbyBaseMoney = false;
    }
    DiagLog_EndSafeSeh();
}

void TwoStates_ReapplyWaitingLobbySettings()
{
    TwoStates_RestoreUiMoneySwap();
    g_sessionMode = g_chosenMode;
    if (g_loadedFromCoopSave || SaveSync_IsWaitingForReconnect()) return;
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        if (!g_haveLobbyBaseMoney) {
            g_lobbyBaseWorldRub = *WorldRubles();
            g_lobbyBaseWorldUsd = *WorldDollars();
            g_haveLobbyBaseMoney = true;
        }
        g_treasuryInitialized = false;
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    if (ok) {
        TwoStates_PrepareHostSave(false, nullptr, nullptr);
    }
}

static const char* CurrentBorderStatusLabel()
{
    if (g_borderOrientation == COOP_BORDER_DIAGONAL) {
        return Tr("Граница ЮЗ-СВ (X=Z)", "Border SW-NE (X=Z)");
    }
    return Tr("Граница X=0", "Border X=0");
}

void TwoStates_OnSessionJoined(bool isHost, int mode, float borderHalfWidth, bool expandBorders,
                               const double stateRub[2], const double stateUsd[2],
                               int borderOrientation)
{
    EnsureOwnerLock();
    TwoStates_RestoreUiMoneySwap();
    TwoStates_RequestSessionHooksInstall();

    g_isHost = isHost;
    g_sessionMode = (mode == COOP_MODE_TWO_STATES) ? COOP_MODE_TWO_STATES : COOP_MODE_ONE_STATE;
    if (borderOrientation == COOP_BORDER_VERTICAL || borderOrientation == COOP_BORDER_DIAGONAL) {
        TwoStates_SetBorderOrientation(borderOrientation);
    }
    if (borderHalfWidth >= 50.0f && borderHalfWidth <= 2000.0f)
        TwoStates_SetBorderHalfWidth(borderHalfWidth);
    else
        TwoStates_BumpOwnerMapGen();
    TwoStates_InvalidateMountCaches();
    TwoStates_ApplyClientSessionExpandBorders(expandBorders);
    g_stateRub[0] = stateRub[0];
    g_stateRub[1] = stateRub[1];
    g_stateUsd[0] = stateUsd[0];
    g_stateUsd[1] = stateUsd[1];
    g_treasuryInitialized = (g_sessionMode == COOP_MODE_TWO_STATES);
    g_inSession = true;
    if (isHost) {
        LockstepNet_SetSpeedControlMode(TwoStates_GetSpeedControlMode());
    } else {
        g_loadedFromCoopSave = false;
    }

    if (g_sessionMode == COOP_MODE_TWO_STATES) {
        const bool worldReady = TwoStates_ShouldApplyLiveWorldOnJoin(
            g_exeBase != nullptr, g_beforeLoadPrepared,
            Determinism_WorldLoading(), TwoStates_IsUnloadedRealGameWorld());
        if (worldReady) {
            bool worldMoneyOk = false;
            DiagLog_BeginSafeSeh();
            __try {
                if (IsUnlimitedMoney()) {
                    g_stateRub[0] = g_stateRub[1] = 100000000.0;
                    g_stateUsd[0] = g_stateUsd[1] = 100000000.0;
                    *WorldRubles()  = 100000000.0;
                    *WorldDollars() = 100000000.0;
                } else {
                    *WorldRubles()  = g_stateRub[0] + g_stateRub[1];
                    *WorldDollars() = g_stateUsd[0] + g_stateUsd[1];
                }
                worldMoneyOk = true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                worldMoneyOk = false;
            }
            DiagLog_EndSafeSeh();
            if (worldMoneyOk) {
                EnsureStateEconInitialized(g_exeBase + WORLD_RVA);
                EnsureSpaceMilestonesInitialized(g_exeBase + WORLD_RVA);
                EnsureEngineResearchInitialized(g_exeBase + WORLD_RVA);
                EnsureEngineVehLicensesInitialized(g_exeBase + WORLD_RVA);
                TwoStates_BindLoadedVehiclesFromSlots(g_exeBase + WORLD_RVA);
                TwoStates_ReconcileOrbitOwnersFromWorld(g_exeBase + WORLD_RVA);
                EnsureAutoReplaceRulesSeeded(g_exeBase + WORLD_RVA);
                Commands_RecordMoney();
            }
        }
        SaveStatus(Tr("[ДВА ГОСУДАРСТВА] Режим активен! Вы: %s | %s (общая зона ±%.0f м)",
                      "[TWO STATES] Mode active! You: %s | %s (shared zone ±%.0f m)"),
                   TwoStates_StateName(TwoStates_LocalState()), CurrentBorderStatusLabel(), g_borderHalfWidth);
        SaveStatus((g_borderOrientation == COOP_BORDER_DIAGONAL)
                       ? Tr("[ДВА ГОСУДАРСТВА] Казна СЗ: %.0f ₽ / %.0f $ | Казна ЮВ: %.0f ₽ / %.0f $",
                            "[TWO STATES] NW Treasury: %.0f RUB / %.0f USD | SE Treasury: %.0f RUB / %.0f USD")
                       : Tr("[ДВА ГОСУДАРСТВА] Казна Запада: %.0f ₽ / %.0f $ | Казна Востока: %.0f ₽ / %.0f $",
                            "[TWO STATES] West Treasury: %.0f RUB / %.0f USD | East Treasury: %.0f RUB / %.0f USD"),
                   g_stateRub[0], g_stateUsd[0], g_stateRub[1], g_stateUsd[1]);
        char toast[220];
        _snprintf_s(toast, sizeof(toast), _TRUNCATE,
                    Tr("Режим «Два государства»: Вы — %s (F7: 3D-граница, F6: к другу, Alt+ЛКМ: сигнал)",
                       "Two States Mode: You are %s (F7: 3D border, F6: jump to partner, Alt+LMB: ping)"),
                    TwoStates_StateName(TwoStates_LocalState()));
        TwoStates_AddToast(toast, 1);
    } else {
        SaveStatus(Tr("[ОДНО ГОСУДАРСТВО] Совместное управление единой республикой (общая казна)",
                      "[ONE STATE] Co-op management of a single republic (shared treasury)"));
        TwoStates_AddToast(Tr("Режим «Одно государство»: общая казна и территория (F6: к другу, Alt+ЛКМ: сигнал)",
                              "One State Mode: shared treasury & territory (F6: jump to partner, Alt+LMB: ping)"), 1);
    }
}

void TwoStates_OnWorldLoaded()
{
    TwoStates_RestoreUiMoneySwap();
    TwoStates_BumpOwnerMapGen();
    TwoStates_InvalidateMountCaches();
    if (g_expandBorders) {
        TwoStates_ApplyExpandedTerrainBorders();
    }
    if (!TwoStates_IsActive()) return;
    bool worldMoneyOk = false;
    DiagLog_BeginSafeSeh();
    __try {
        if (IsUnlimitedMoney()) {
            g_stateRub[0] = g_stateRub[1] = 100000000.0;
            g_stateUsd[0] = g_stateUsd[1] = 100000000.0;
            *WorldRubles()  = 100000000.0;
            *WorldDollars() = 100000000.0;
        } else {
            *WorldRubles()  = g_stateRub[0] + g_stateRub[1];
            *WorldDollars() = g_stateUsd[0] + g_stateUsd[1];
        }
        worldMoneyOk = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        worldMoneyOk = false;
    }
    DiagLog_EndSafeSeh();
    if (worldMoneyOk) {
        if (g_exeBase) {
            EnsureStateEconInitialized(g_exeBase + WORLD_RVA);
            EnsureSpaceMilestonesInitialized(g_exeBase + WORLD_RVA);
            EnsureEngineResearchInitialized(g_exeBase + WORLD_RVA);
            EnsureEngineVehLicensesInitialized(g_exeBase + WORLD_RVA);
            TwoStates_BindLoadedVehiclesFromSlots(g_exeBase + WORLD_RVA);
            TwoStates_ReconcileOrbitOwnersFromWorld(g_exeBase + WORLD_RVA);
            EnsureAutoReplaceRulesSeeded(g_exeBase + WORLD_RVA);
        }
        Commands_RecordMoney();
    }
}

void TwoStates_OnSessionEnded()
{
    TwoStates_RestoreUiMoneySwap();
    ResetStateHudPopCache();
    TwoStates_InvalidateUiCitizenCache();
    TwoStates_InvalidateUiHistBackupCache();
    TwoStates_InvalidateMountCaches();
    TwoStates_ClearPendingCameraRestore();
    g_inSession = false;
    g_inSimStep = false;
    g_stepUnlimitedMoney = false;
    TwoStates_ApplyClientSessionExpandBorders(TwoStates_GetChosenExpandBorders());
    LockstepNet_SetSpeedControlMode(TwoStates_GetSpeedControlMode());
    TwoStates_FlushEconHookPerf();
    if (!SaveSync_IsWorldLoaded()) {
        g_treasuryInitialized = false;
        g_haveLobbyBaseMoney = false;
        g_stateRub[0] = g_stateRub[1] = 0.0;
        g_stateUsd[0] = g_stateUsd[1] = 0.0;
        g_loadedFromCoopSave = false;
        ResetAllSavedPlayerCameras();
        TwoStates_ClearEntityOwners();
        TwoStates_ResetAutoReplaceSlices();
    } else if (!g_loadedFromCoopSave && g_haveLobbyBaseMoney && !SaveSync_HadPartnerInSession()) {
        // Server was stopped in the Waiting Lobby before any partner ever joined:
        // restore the exact pre-lobby Singleplayer world balance so 100%-each never doubles SP money.
        if (!IsUnlimitedMoney()) {
            SafeWriteWorldMoney(g_lobbyBaseWorldRub, g_lobbyBaseWorldUsd);
        }
        g_treasuryInitialized = false;
        g_haveLobbyBaseMoney = false;
        g_stateRub[0] = g_stateRub[1] = 0.0;
        g_stateUsd[0] = g_stateUsd[1] = 0.0;
        g_loadedFromCoopSave = false;
        ResetAllSavedPlayerCameras();
        TwoStates_ClearEntityOwners();
        TwoStates_ResetAutoReplaceSlices();
    } else if (g_treasuryInitialized && TwoStates_GetMode() == COOP_MODE_TWO_STATES && !IsUnlimitedMoney()) {
        SafeWriteWorldMoney(g_stateRub[0] + g_stateRub[1], g_stateUsd[0] + g_stateUsd[1]);
    }

    TwoStates_SetLocalPlayerSlotHint(0);
    g_localPingActive = false;
    TwoStates_ClearPreResyncCamera();

    // Preserve g_toasts across session teardown so join-failure, disconnect, and
    // copy notifications remain visible after returning to SESSION_IDLE.

    g_netTradeRub[0] = g_netTradeRub[1] = 0.0;
    g_netTradeUsd[0] = g_netTradeUsd[1] = 0.0;
    g_menuBorderOrientOverride = false;
    g_menuBorderWidthOverride = false;
    g_menuMaxPlayersOverride = false;
    g_menuSpeedModeOverride = false;

    TwoStates_MountSaveBank(false);
    TwoStates_CancelPendingSessionHooksInstall();
    NativeMenu_ClearHostOnNextLoad();
    TwoStates_ResetResearch();
    TwoStates_ResetAutoReplaceSlices();
    Achievements_ResetSessionMeta();
    ModSync_EndSession();
}

// ---------------------------------------------------------------------------
// Treasury & Deterministic Command / Step Hooks
// ---------------------------------------------------------------------------

static double GetStateTreasuryBalance(int state, const double balances[2], double* (*worldCurrencyPtr)())
{
    if (!TwoStates_IsActive() && !(g_treasuryInitialized && TwoStates_GetMode() == COOP_MODE_TWO_STATES)) {
        double v = 0.0;
        SafeReadPod(worldCurrencyPtr(), &v);
        return v;
    }
    if (state == 1) return balances[0];
    if (state == 2) return balances[1];
    return balances[0] + balances[1];
}

double TwoStates_GetRubles(int state)
{
    return GetStateTreasuryBalance(state, g_stateRub, WorldRubles);
}

double TwoStates_GetDollars(int state)
{
    return GetStateTreasuryBalance(state, g_stateUsd, WorldDollars);
}

double TwoStates_LocalRubles()
{
    return TwoStates_GetRubles(TwoStates_LocalState());
}

double TwoStates_LocalDollars()
{
    return TwoStates_GetDollars(TwoStates_LocalState());
}

void TwoStates_SyncBalancesFromHost(double r1, double r2, double u1, double u2)
{
    if (!TwoStates_IsActive() || IsUnlimitedMoney()) return;
    if (!isfinite(r1) || !isfinite(r2) || !isfinite(u1) || !isfinite(u2)) return;
    g_stateRub[0] = r1;
    g_stateRub[1] = r2;
    g_stateUsd[0] = u1;
    g_stateUsd[1] = u2;
    DiagLog_BeginSafeSeh();
    __try {
        *WorldRubles()  = g_stateRub[0] + g_stateRub[1];
        *WorldDollars() = g_stateUsd[0] + g_stateUsd[1];
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

void TwoStates_BeginCommand(int ownerState)
{
    TwoStates_RestoreUiMoneySwap();
    const bool twoStatesActive = TwoStates_IsActive();
    g_cmdOwner = (ownerState == 2) ? 2 : 1;
    g_cmdThread = GetCurrentThreadId();
    g_inCommand = true;
    g_cmdResSnapshot.active = false;
    if (!twoStatesActive) {
        g_cmdBuildingsBefore     = 0;
        g_cmdConstructionsBefore = 0;
        g_cmdVehiclesBefore      = 0;
        return;
    }
    g_cmdBuildingsBefore     = GetWorldBuildingCount();
    g_cmdConstructionsBefore = GetWorldConstructionCount();
    g_cmdVehiclesBefore      = GetWorldVehicleCount();
    if (g_exeBase) {
        BYTE* world = g_exeBase + WORLD_RVA;
        TwoStates_InvalidateMountCaches();
        EnsureSpaceMilestonesInitialized(world);
        WriteSliceToWorldSpaceMilestones(world, &g_spaceMilestones[g_cmdOwner - 1], g_cmdOwner);
        EnsureEngineResearchInitialized(world);
        WriteSliceToWorldResearch(world, &g_engineResearch[g_cmdOwner - 1]);
        EnsureEngineVehLicensesInitialized(world);
        WriteSliceToWorldVehLicenses(world, &g_engineVehLicenses[g_cmdOwner - 1]);
        TwoStates_MountAutoReplaceRulesForState(world, g_cmdOwner);
    }
    bool unlim = IsUnlimitedMoney();
    DiagLog_BeginSafeSeh();
    __try {
        if (g_exeBase) {
            BYTE* world = g_exeBase + WORLD_RVA;
            EnsureStateEconInitialized(world);
            SafeReadStatScalars(world + WORLD_STAT_CURRENT_OFFSET, &g_cmdBeforeScalars);
            SafeReadTrackerSlice(world, false, &g_cmdBeforeTrackerCur);
            BeginConstructResSnapshot(world, g_cmdOwner, &g_cmdResSnapshot);
        }
        if (!unlim) {
            *WorldRubles()  = g_stateRub[g_cmdOwner - 1];
            *WorldDollars() = g_stateUsd[g_cmdOwner - 1];
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

int TwoStates_GetCommandOwner()
{
    return g_inCommand ? g_cmdOwner : 0;
}

static void RegisterNewStructuresInVec(size_t beginRva, int countBefore, int countAfter, int owner)
{
    if (!g_exeBase || countAfter <= countBefore) return;
    DiagLog_BeginSafeSeh();
    __try {
        BYTE** arr = *(BYTE***)(g_exeBase + beginRva);
        for (int i = countBefore; arr && i < countAfter; i++) {
            if (arr[i]) {
                float x = *(const float*)(arr[i] + OBJ_POS_OFFSET);
                float z = *(const float*)(arr[i] + OBJ_POS_OFFSET + 8);
                TwoStates_RegisterBuildingOwner(TwoStates_BuildingPosKey(x, z), owner);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

void TwoStates_EndCommand(int ownerState)
{
    const bool twoStatesActive = TwoStates_IsActive();
    int owner = (twoStatesActive && ownerState == 2) ? 2 : 1;
    if (!twoStatesActive) {
        if (g_cmdResSnapshot.active && g_exeBase) {
            EndConstructResSnapshot(g_exeBase + WORLD_RVA, owner, g_cmdResSnapshot);
            g_cmdResSnapshot.active = false;
        }
        g_inCommand = false;
        g_cmdThread = 0;
        return;
    }
    // Register any new buildings and road/network construction sites placed during this command to `owner`
    // using their deterministic position key (since *(int*)b == 0 at creation time and is overwritten at 0x13CD0E).
    int bldAfter = GetWorldBuildingCount();
    int conAfter = GetWorldConstructionCount();
    RegisterNewStructuresInVec(VEC_BUILDINGS_BEGIN_RVA,     g_cmdBuildingsBefore,     bldAfter, owner);
    RegisterNewStructuresInVec(VEC_CONSTRUCTIONS_BEGIN_RVA, g_cmdConstructionsBefore, conAfter, owner);
    if (bldAfter != g_cmdBuildingsBefore || conAfter != g_cmdConstructionsBefore) {
        TwoStates_BumpOwnerMapGen();
    }

    // Register any new vehicles bought/spawned during this command to `owner` (unless already pinned by replace/prod).
    int vehAfter = GetWorldVehicleCount();
    if (vehAfter > g_cmdVehiclesBefore && g_exeBase) {
        BYTE** const* vArr = nullptr;
        int vCount = 0;
        if (ReadWorldVehiclesVec(g_exeBase + WORLD_RVA, &vArr, &vCount)) {
            const int hi = (vehAfter < vCount) ? vehAfter : vCount;
            for (int i = g_cmdVehiclesBefore; i < hi; i++) {
                BYTE* curVeh = nullptr;
                if (SafeReadPod(reinterpret_cast<const BYTE* const*>(vArr) + i, &curVeh) &&
                    curVeh && LookupVehPtrOwnerInCache(curVeh) == 0) {
                    TwoStates_RegisterVehiclePtrOwner(curVeh, owner);
                }
            }
        }
    }
    if (g_inCommand && TwoStates_IsActive() && g_exeBase) {
        BYTE* world = g_exeBase + WORLD_RVA;
        TwoStates_InvalidateMountCaches();
        CaptureWorldSpaceMilestonesToSlice(world, &g_spaceMilestones[owner - 1]);
        CaptureWorldResearchToSlice(world, &g_engineResearch[owner - 1], owner);
        CaptureWorldVehLicensesToSlice(world, &g_engineVehLicenses[owner - 1]);
        int localSt = TwoStates_LocalState();
        if (localSt != 1 && localSt != 2) localSt = 1;
        WriteSliceToWorldSpaceMilestones(world, &g_spaceMilestones[localSt - 1], localSt);
        WriteSliceToWorldResearch(world, &g_engineResearch[localSt - 1]);
        WriteSliceToWorldVehLicenses(world, &g_engineVehLicenses[localSt - 1]);
        TwoStates_MountAutoReplaceRulesForState(world, localSt);
    }
    if (!g_inCommand || !TwoStates_IsActive()) {
        if (g_cmdResSnapshot.active && g_exeBase) {
            EndConstructResSnapshot(g_exeBase + WORLD_RVA, owner, g_cmdResSnapshot);
            g_cmdResSnapshot.active = false;
        }
        g_inCommand = false;
        g_cmdThread = 0;
        return;
    }
    g_inCommand = false;
    g_cmdThread = 0;
    bool unlim = IsUnlimitedMoney();
    DiagLog_BeginSafeSeh();
    __try {
        if (g_exeBase) {
            BYTE* world = g_exeBase + WORLD_RVA;
            EndConstructResSnapshot(world, owner, g_cmdResSnapshot);
            g_cmdResSnapshot.active = false;
            StateEconScalars afterScalars = {};
            SafeReadStatScalars(world + WORLD_STAT_CURRENT_OFFSET, &afterScalars);
            AddStatScalarsDelta(&g_stateCurEcon[owner - 1].scalars, g_cmdBeforeScalars, afterScalars, 1.0f);
            g_lastWorldScalars = afterScalars;
            StateTrackerSlice afterTracker = {};
            SafeReadTrackerSlice(world, false, &afterTracker);
            AddTrackerSliceDelta(&g_stateTrackerCur[owner - 1], g_cmdBeforeTrackerCur, afterTracker, 1.0f);
            g_lastWorldTrackerCur = afterTracker;
        }
        if (!unlim) {
            double newRub = SanitizeMoneyStep(g_stateRub[owner - 1], *WorldRubles());
            double newUsd = SanitizeMoneyStep(g_stateUsd[owner - 1], *WorldDollars());
            g_netTradeRub[owner - 1] += (newRub - g_stateRub[owner - 1]);
            g_netTradeUsd[owner - 1] += (newUsd - g_stateUsd[owner - 1]);
            g_stateRub[owner - 1] = newRub;
            g_stateUsd[owner - 1] = newUsd;
            *WorldRubles()  = g_stateRub[0] + g_stateRub[1];
            *WorldDollars() = g_stateUsd[0] + g_stateUsd[1];
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        TwoStates_SetCurStatLedgerSuppressed(false);
        g_cmdResSnapshot.active = false;
    }
    DiagLog_EndSafeSeh();
}

bool TwoStates_ApplyTransferCommand(const LsStateTransfer& t)
{
    if (!TwoStates_IsActive()) return false;
    if ((t.fromState != 1 && t.fromState != 2) || (t.toState != 1 && t.toState != 2) || t.fromState == t.toState)
        return false;
    if (!isfinite(t.rubles) || !isfinite(t.dollars) || t.rubles < 0.0 || t.dollars < 0.0)
        return false;
    if (t.rubles == 0.0 && t.dollars == 0.0)
        return false;

    int src = t.fromState - 1;
    int dst = t.toState - 1;
    double sendRub = t.rubles <= g_stateRub[src] ? t.rubles : g_stateRub[src];
    double sendUsd = t.dollars <= g_stateUsd[src] ? t.dollars : g_stateUsd[src];
    if (sendRub <= 0.0 && sendUsd <= 0.0) return false;

    g_stateRub[src] -= sendRub;
    g_stateRub[dst] += sendRub;
    g_stateUsd[src] -= sendUsd;
    g_stateUsd[dst] += sendUsd;

    if (g_inCommand) {
        DiagLog_BeginSafeSeh();
        __try {
            *WorldRubles()  = g_stateRub[g_cmdOwner - 1];
            *WorldDollars() = g_stateUsd[g_cmdOwner - 1];
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        DiagLog_EndSafeSeh();
    }
    SaveStatus(Tr("[ДВА ГОСУДАРСТВА] Перевод из %s в %s: %.0f ₽, %.0f $",
                  "[TWO STATES] Transfer from %s to %s: %.0f RUB, %.0f USD"),
               TwoStates_StateName(t.fromState), TwoStates_StateName(t.toState), sendRub, sendUsd);
    char toast[200];
    _snprintf_s(toast, sizeof(toast), _TRUNCATE,
                Tr("★ Перевод из %s в %s: %.0f ₽ / %.0f $",
                   "★ Transfer from %s to %s: %.0f RUB / %.0f USD"),
                TwoStates_StateName(t.fromState), TwoStates_StateName(t.toState), sendRub, sendUsd);
    TwoStates_AddToast(toast, 1);
    return true;
}

void TwoStates_RequestTransfer(double rubles, double dollars)
{
    if (!TwoStates_IsActive()) return;
    if (rubles < 0.0) rubles = 0.0;
    if (dollars < 0.0) dollars = 0.0;
    if (rubles == 0.0 && dollars == 0.0) return;

    int me = TwoStates_LocalState();
    int other = (me == 1) ? 2 : 1;
    LsStateTransfer t = { me, other, rubles, dollars };
    if (Commands_Capturing()) {
        Commands_Submit(26 /* LS_CMD_STATE_TRANSFER */, &t, sizeof(t));
    } else {
        TwoStates_ApplyTransferCommand(t);
    }
}

static void PrepareStructureVectorBeforeStep(size_t beginRva, size_t endRva, bool unlim,
                                             const BldPtrOwnerSlot* slots, size_t mask)
{
    if (!g_exeBase) return;
    BYTE** it = *(BYTE***)(g_exeBase + beginRva);
    BYTE** end = *(BYTE***)(g_exeBase + endRva);
    if (!it || end <= it || (end - it) > 200000) return;
    for (; it < end; ++it) {
        BYTE* b = *it;
        if (!b) continue;
        int owner = LookupBldPtrOwnerInSlots(slots, mask, b);
        int idx = (owner == 2) ? 1 : 0;
        g_stepBldCount[idx]++;
        if (beginRva == VEC_BUILDINGS_BEGIN_RVA) {
            float cap = *(const float*)(b + BLD_EFFECTIVE_CAP_FLOAT_OFFSET);
            if (!isfinite(cap) || cap < 0.0f || cap > 1.0e6f) {
                *(float*)(b + BLD_EFFECTIVE_CAP_FLOAT_OFFSET) = 0.0f;
            }
        }
        if (!unlim) {
            float prog = *(float*)(b + BLD_PROGRESS_OFFSET);
            if (prog < 1.0f) {
                if (b[BLD_PAY_RUB_OFFSET] && g_stateRub[idx] <= 0.0) b[BLD_PAY_RUB_OFFSET] = 0;
                if (b[BLD_PAY_USD_OFFSET] && g_stateUsd[idx] <= 0.0) b[BLD_PAY_USD_OFFSET] = 0;
            }
        }
    }
}

void TwoStates_BeforeSubStep(BYTE* world, bool isEarly)
{
    TwoStates_RestoreUiMoneySwap();
    g_simLoopCurrentBuilding = nullptr;
    if (!TwoStates_IsActive() || !world) return;
    bool unlim = IsUnlimitedMoney();
    g_stepUnlimitedMoney = unlim;
    if (unlim) {
        g_stateRub[0] = g_stateRub[1] = 100000000.0;
        g_stateUsd[0] = g_stateUsd[1] = 100000000.0;
    }
    TwoStates_BeginSubStepEconRead(world);
    SeedUnownedVehiclesOnce(world);
    EnsureBldPtrOwnerCache(world);
    const BldPtrOwnerSlot* bldSlots = nullptr;
    size_t bldMask = 0;
    TwoStates_GetActiveBldPtrCacheView(&bldSlots, &bldMask);
    g_stepBldCount[0] = g_stepBldCount[1] = 0;

    DiagLog_BeginSafeSeh();
    __try {
        if (!unlim) {
            *WorldRubles()  = g_stateRub[0] + g_stateRub[1];
            *WorldDollars() = g_stateUsd[0] + g_stateUsd[1];
            g_lastWorldRub = *WorldRubles();
            g_lastWorldUsd = *WorldDollars();
            g_unattributedRub = 0.0;
            g_unattributedUsd = 0.0;
        }
        TwoStates_ResetEconBeforeCursor();
        const bool wasInSimStep = g_inSimStep;
        g_simStepThread = GetCurrentThreadId();

        if (IsTwoStatesResearchOrLicenseActive()) {
            const bool resReadyBefore = g_engineResearch[0].initialized && g_engineResearch[1].initialized &&
                                        !g_engineResearch[0].loadedFromMeta && !g_engineResearch[1].loadedFromMeta &&
                                        !g_engineResearch[0].hasUnresolvedBldPtr && !g_engineResearch[1].hasUnresolvedBldPtr;
            const bool licReadyBefore = g_engineVehLicenses[0].initialized && g_engineVehLicenses[1].initialized &&
                                        !g_engineVehLicenses[0].loadedFromMeta && !g_engineVehLicenses[1].loadedFromMeta;
            const bool spaceReadyBefore = g_spaceMilestones[0].initialized && g_spaceMilestones[1].initialized &&
                                          !g_spaceMilestones[0].loadedFromMeta && !g_spaceMilestones[1].loadedFromMeta;
            EnsureSpaceMilestonesInitialized(world);
            EnsureEngineResearchInitialized(world);
            EnsureEngineVehLicensesInitialized(world);
            TwoStates_ReconcileOrbitOwnersFromWorld(world);
            if (isEarly && !wasInSimStep && !Determinism_SessionRunning()) {
                int localSt = TwoStates_LocalState();
                if (localSt != 1 && localSt != 2) localSt = 1;
                if (spaceReadyBefore) {
                    CaptureWorldSpaceMilestonesToSlice(world, &g_spaceMilestones[localSt - 1]);
                }
                if (resReadyBefore) {
                    CaptureWorldResearchToSlice(world, &g_engineResearch[localSt - 1], localSt);
                }
                if (licReadyBefore) {
                    CaptureWorldVehLicensesToSlice(world, &g_engineVehLicenses[localSt - 1]);
                }
            }
            g_inSimStep = true;
            // Both Host and Client mount the identical canonical simulation baseline (State 1)
            // without any OR-merging or union mixing between the two republics' trees!
            WriteSliceToWorldSpaceMilestones(world, &g_spaceMilestones[0], 1);
            WriteSliceToWorldResearch(world, &g_engineResearch[0]);
            WriteSliceToWorldVehLicenses(world, &g_engineVehLicenses[0]);
        } else {
            g_inSimStep = true;
        }

        PrepareStructureVectorBeforeStep(VEC_BUILDINGS_BEGIN_RVA, VEC_BUILDINGS_END_RVA, unlim, bldSlots, bldMask);
        PrepareStructureVectorBeforeStep(VEC_CONSTRUCTIONS_BEGIN_RVA, VEC_CONSTRUCTIONS_END_RVA, unlim, bldSlots, bldMask);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
    TwoStates_MountAutoReplaceRulesForState(world, 1);
}

void TwoStates_BeforeStep(BYTE* world)
{
    TwoStates_BeforeSubStep(world, true);
}

double TwoStates_ComputeStepWeightState1(int countState1, int countState2)
{
    if (countState1 < 0) countState1 = 0;
    if (countState2 < 0) countState2 = 0;
    int total = countState1 + countState2;
    if (total <= 0) return 0.5;
    return (double)countState1 / (double)total;
}

void TwoStates_AfterSubStep(BYTE* world, bool isEarly)
{
    g_simLoopCurrentBuilding = nullptr;
    if (!TwoStates_IsActive() || !world) {
        g_inSimStep = false;
        TwoStates_FlushEconHookPerf();
        return;
    }
    g_inSimStep = false;
    bool unlim = g_stepUnlimitedMoney;
    __try {
        TwoStates_ResetEconBeforeCursor();
        float wCit0 = -1.0f;
        if (!isEarly) {
            if (Determinism_IsActive() && Determinism_SessionRunning()) {
                TwoStates_ComputeStepDemographicsAndPrimeUiCache(world, &g_stateCurEcon[0].scalars, &g_stateCurEcon[1].scalars, &wCit0);
            } else {
                ComputeBothStatesCitizenDemographics(world, &g_stateCurEcon[0].scalars, &g_stateCurEcon[1].scalars);
            }
        }
        FlushUnattributedScalarsToStates(world, false, wCit0);

        if (!unlim) {
            double nowRub = *WorldRubles();
            double nowUsd = *WorldDollars();
            double dRub = g_unattributedRub + (nowRub - g_lastWorldRub);
            double dUsd = g_unattributedUsd + (nowUsd - g_lastWorldUsd);
            g_unattributedRub = 0.0;
            g_unattributedUsd = 0.0;

            double w0 = TwoStates_ComputeStepWeightState1(g_stepBldCount[0], g_stepBldCount[1]);

            if (fabs(dRub) > 1e-6) {
                double d0 = dRub * w0;
                g_stateRub[0] += d0;
                g_stateRub[1] += (dRub - d0);
                g_netTradeRub[0] += d0;
                g_netTradeRub[1] += (dRub - d0);
            }
            if (fabs(dUsd) > 1e-6) {
                double d0 = dUsd * w0;
                g_stateUsd[0] += d0;
                g_stateUsd[1] += (dUsd - d0);
                g_netTradeUsd[0] += d0;
                g_netTradeUsd[1] += (dUsd - d0);
            }
            *WorldRubles()  = g_stateRub[0] + g_stateRub[1];
            *WorldDollars() = g_stateUsd[0] + g_stateUsd[1];
        }
        if (!isEarly) {
            int localSt = TwoStates_LocalState();
            if (localSt != 1 && localSt != 2) localSt = 1;
            if (IsTwoStatesResearchOrLicenseActive()) {
                WriteSliceToWorldSpaceMilestones(world, &g_spaceMilestones[localSt - 1], localSt);
                WriteSliceToWorldResearch(world, &g_engineResearch[localSt - 1]);
                WriteSliceToWorldVehLicenses(world, &g_engineVehLicenses[localSt - 1]);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    if (!isEarly) {
        int localSt = TwoStates_LocalState();
        if (localSt != 1 && localSt != 2) localSt = 1;
        TwoStates_MountAutoReplaceRulesForState(world, localSt);
    }
    TwoStates_FlushEconHookPerf();
}

void TwoStates_AfterStep(BYTE* world)
{
    TwoStates_AfterSubStep(world, false);
}

void TwoStates_ToolMoneyBegin(double* outSavedSimRub, double* outSavedSimUsd)
{
    TwoStates_RestoreUiMoneySwap();
    if (!TwoStates_IsActive() || IsUnlimitedMoney()) return;
    DiagLog_BeginSafeSeh();
    __try {
        *outSavedSimRub = *WorldRubles();
        *outSavedSimUsd = *WorldDollars();
        *WorldRubles()  = TwoStates_LocalRubles();
        *WorldDollars() = TwoStates_LocalDollars();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

void TwoStates_ToolMoneyEnd(double savedSimRub, double savedSimUsd)
{
    if (!TwoStates_IsActive() || IsUnlimitedMoney()) return;
    DiagLog_BeginSafeSeh();
    __try {
        *WorldRubles()  = savedSimRub;
        *WorldDollars() = savedSimUsd;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

// ---------------------------------------------------------------------------
// Territory, Building & Vehicle Ownership
// ---------------------------------------------------------------------------

int TwoStates_BuildingPosKey(float x, float z)
{
    if (!isfinite(x) || !isfinite(z)) return 0;
    uint32_t qx = (uint32_t)(int32_t)lroundf(x * 10.0f);
    uint32_t qz = (uint32_t)(int32_t)lroundf(z * 10.0f);
    uint32_t h = qx * 2654435761u ^ (qz * 2246822519u);
    h ^= (h >> 16);
    h *= 0x85EBCA6Bu;
    h ^= (h >> 13);
    return (int)(0x40000000u | (h & 0x3FFFFFFFu));
}

static void RegisterEntityOwner(std::unordered_map<int, int>& ownersMap, int entityId, int minId, int ownerState, bool bumpBldGen)
{
    if (entityId < minId || (ownerState != 1 && ownerState != 2)) return;
    EnsureOwnerLock();
    EnterCriticalSection(&g_ownerLock);
    ownersMap[entityId] = ownerState;
    if (bumpBldGen) TwoStates_BumpOwnerMapGen();
    else TwoStates_BumpVehOwnerMapGen();
    LeaveCriticalSection(&g_ownerLock);
}

void TwoStates_RegisterBuildingOwner(int buildingId, int ownerState)
{
    RegisterEntityOwner(g_buildingOwners, buildingId, 1, ownerState, true);
}

int TwoStates_GetBuildingOwner(int buildingId, float x, float z)
{
    int posKey = TwoStates_BuildingPosKey(x, z);
    if (posKey > 0 || buildingId > 2) {
        EnsureOwnerLock();
        EnterCriticalSection(&g_ownerLock);
        int found = 0;
        if (posKey > 0) {
            auto itPos = g_buildingOwners.find(posKey);
            if (itPos != g_buildingOwners.end()) found = itPos->second;
        }
        if (found != 1 && found != 2 && buildingId > 2 && buildingId != posKey) {
            auto itId = g_buildingOwners.find(buildingId);
            if (itId != g_buildingOwners.end()) found = itId->second;
        }
        LeaveCriticalSection(&g_ownerLock);
        if (found == 1 || found == 2) return found;
    }
    return (TwoStates_BorderSignedDistance(x, z) < 0.0f) ? 1 : 2;
}

void TwoStates_RegisterVehiclePtrOwner(const BYTE* vehiclePtr, int ownerState)
{
    if (!vehiclePtr || !IsPointerLikeX64((uintptr_t)vehiclePtr) || (ownerState != 1 && ownerState != 2)) return;
    int vehId = -1;
    (void)SafeReadPod(vehiclePtr + VEH_ID_OFFSET, &vehId);
    const int vecSlot = g_exeBase ? FindVehicleSlotInWorldVec(g_exeBase + WORLD_RVA, vehiclePtr) : -1;
    EnsureOwnerLock();
    EnterCriticalSection(&g_ownerLock);
    g_vehiclePtrOwners[vehiclePtr] = static_cast<uint8_t>(ownerState);
    if (vecSlot >= 0) {
        g_vehicleOwners[vecSlot] = ownerState;
    } else if (vehId >= 0) {
        g_vehicleOwners[vehId] = ownerState;
    }
    TwoStates_BumpVehOwnerMapGen();
    LeaveCriticalSection(&g_ownerLock);
}

static void CollectLiveVehiclePtrAndIds(const BYTE* world, std::vector<std::pair<const BYTE*, int>>& outLive,
                                        bool* outConfirmedAllocatedEmpty = nullptr)
{
    outLive.clear();
    if (outConfirmedAllocatedEmpty) *outConfirmedAllocatedEmpty = false;
    BYTE** const* arr = nullptr;
    int vecCount = 0;
    if (!ReadWorldVehiclesVec(world, &arr, &vecCount)) {
        if (outConfirmedAllocatedEmpty) {
            const BYTE* vecHdr = world ? (world + WORLD_VEHICLES_OFFSET)
                                       : (g_exeBase ? (g_exeBase + VEC_VEHICLES_BEGIN_RVA) : nullptr);
            uintptr_t bounds[2] = {};
            if (vecHdr && SafeMemcpyPod(bounds, vecHdr, sizeof(bounds))) {
                *outConfirmedAllocatedEmpty = (bounds[0] != 0 && bounds[0] == bounds[1] &&
                                               (bounds[0] & 7u) == 0 && IsPointerLikeX64(bounds[0]));
            }
        }
        return;
    }
    outLive.reserve((size_t)vecCount);
    for (int i = 0; i < vecCount; ++i) {
        const BYTE* cur = nullptr;
        int curId = -1;
        if (SafeReadPod(reinterpret_cast<const BYTE* const*>(arr) + i, &cur) && cur) {
            (void)SafeReadPod(cur + VEH_ID_OFFSET, &curId);
        }
        outLive.emplace_back(cur, curId);
    }
}

void TwoStates_ReconcileVehiclePtrsAfterSale(const BYTE* vehiclePtr, int fallbackErasedSlot, bool multipleRemoved)
{
    std::vector<std::pair<const BYTE*, int>> liveVec;
    bool confirmedEmpty = false;
    if (g_exeBase) CollectLiveVehiclePtrAndIds(g_exeBase + WORLD_RVA, liveVec, &confirmedEmpty);
    TwoStates_MarkVehiclePtrAuditNeeded();

    EnsureOwnerLock();
    EnterCriticalSection(&g_ownerLock);
    if (vehiclePtr) g_vehiclePtrOwners.erase(vehiclePtr);
    if (!liveVec.empty()) {
        // Keep g_vehicleOwners strictly slot-indexed from live pointers (immune to recursive sale shift).
        std::unordered_map<int, int> rebuilt;
        rebuilt.reserve(liveVec.size());
        std::unordered_set<const BYTE*> liveSet;
        if (multipleRemoved) liveSet.reserve(liveVec.size());
        for (size_t i = 0; i < liveVec.size(); ++i) {
            const BYTE* cur = liveVec[i].first;
            if (!cur) continue;
            if (multipleRemoved) liveSet.insert(cur);
            auto it = g_vehiclePtrOwners.find(cur);
            if (it != g_vehiclePtrOwners.end() && (it->second == 1 || it->second == 2)) {
                rebuilt[static_cast<int>(i)] = static_cast<int>(it->second);
            }
        }
        if (multipleRemoved) {
            for (auto it = g_vehiclePtrOwners.begin(); it != g_vehiclePtrOwners.end(); ) {
                if (liveSet.find(it->first) == liveSet.end()) it = g_vehiclePtrOwners.erase(it);
                else ++it;
            }
        }
        g_vehicleOwners.swap(rebuilt);
    } else if (confirmedEmpty && !g_vehiclePtrOwners.empty()) {
        g_vehiclePtrOwners.clear();
        g_vehicleOwners.clear();
    } else if (fallbackErasedSlot >= 0) {
        std::unordered_map<int, int> shifted;
        shifted.reserve(g_vehicleOwners.size());
        for (const auto& kv : g_vehicleOwners) {
            if (kv.first == fallbackErasedSlot) continue;
            const int newKey = (kv.first > fallbackErasedSlot) ? (kv.first - 1) : kv.first;
            if (newKey >= 0) shifted[newKey] = kv.second;
        }
        g_vehicleOwners.swap(shifted);
    }
    TwoStates_BumpVehOwnerMapGen();
    LeaveCriticalSection(&g_ownerLock);
}

void TwoStates_UnregisterVehiclePtrOwner(const BYTE* vehiclePtr, int erasedVecSlot)
{
    TwoStates_ReconcileVehiclePtrsAfterSale(vehiclePtr, erasedVecSlot, false);
}

void TwoStates_RegisterVehicleOwner(int vehicleId, int ownerState)
{
    if (vehicleId < 0 || (ownerState != 1 && ownerState != 2)) return;
    const BYTE* matchPtr = nullptr;
    BYTE** const* arr = nullptr;
    int vecCount = 0;
    if (g_exeBase && ReadWorldVehiclesVec(g_exeBase + WORLD_RVA, &arr, &vecCount)) {
        if (vehicleId < vecCount) {
            const BYTE* candidate = nullptr;
            int candId = -1;
            if (SafeReadPod(reinterpret_cast<const BYTE* const*>(arr) + vehicleId, &candidate) &&
                candidate && IsPointerLikeX64((uintptr_t)candidate) &&
                SafeReadPod(candidate + VEH_ID_OFFSET, &candId) && candId == vehicleId) {
                matchPtr = candidate;
            }
        }
        if (!matchPtr && vecCount <= 200000) {
            for (int i = 0; i < vecCount; ++i) {
                const BYTE* candidate = nullptr;
                int candId = -1;
                if (SafeReadPod(reinterpret_cast<const BYTE* const*>(arr) + i, &candidate) &&
                    candidate && IsPointerLikeX64((uintptr_t)candidate) &&
                    SafeReadPod(candidate + VEH_ID_OFFSET, &candId) && candId == vehicleId) {
                    matchPtr = candidate;
                    break;
                }
            }
        }
    }
    EnsureOwnerLock();
    EnterCriticalSection(&g_ownerLock);
    g_vehicleOwners[vehicleId] = ownerState;
    if (matchPtr) g_vehiclePtrOwners[matchPtr] = static_cast<uint8_t>(ownerState);
    TwoStates_BumpVehOwnerMapGen();
    LeaveCriticalSection(&g_ownerLock);
}

int TwoStates_GetVehicleOwner(int vehicleId, const BYTE* vehiclePtr)
{
    if (vehiclePtr) {
        const int ptrFound = LookupVehPtrOwnerInCache(vehiclePtr);
        if (ptrFound == 1 || ptrFound == 2) return ptrFound;
        int liveCount = 0;
        if (g_exeBase) {
            BYTE** const* arr = nullptr;
            (void)ReadWorldVehiclesVec(g_exeBase + WORLD_RVA, &arr, &liveCount);
        }
        // Only fall back to g_vehicleOwners when VEC_VEHICLES is empty (standalone mock vehicle tests)
        // or for synthetic IDs outside the engine's 0..N slot-index range (SOVIET64.exe 0x41E054 rewrites *(veh+4) = i).
        const bool isRealSlotId = (liveCount > 0) && (vehicleId <= liveCount + 64);
        if (!isRealSlotId && vehicleId >= 0) {
            const int idFound = LookupVehIdOwnerInCache(vehicleId);
            if (idFound == 1 || idFound == 2) return idFound;
        }
        if (g_exeBase) EnsureBldPtrOwnerCache(g_exeBase + WORLD_RVA);
        EnsureVehIdOwnerCache();
        int resolvedOwner = 0;
        DiagLog_BeginSafeSeh();
        __try {
            const BldPtrOwnerSlot* slots = nullptr;
            size_t mask = 0;
            TwoStates_GetActiveBldPtrCacheView(&slots, &mask);
            resolvedOwner = ResolveVehicleOwnerFallbackRaw(vehiclePtr, slots, mask);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            resolvedOwner = 0;
        }
        DiagLog_EndSafeSeh();
        return resolvedOwner;
    }
    if (vehicleId >= 0) {
        const int found = LookupVehIdOwnerInCache(vehicleId);
        if (found == 1 || found == 2) return found;
    }
    return 0;
}

void TwoStates_BindLoadedVehiclesFromSlots(const BYTE* world)
{
    std::vector<std::pair<const BYTE*, int>> liveVec;
    CollectLiveVehiclePtrAndIds(world, liveVec);
    if (liveVec.empty()) return;
    const int count = static_cast<int>(liveVec.size());

    EnsureBldPtrOwnerCache(world);
    std::unordered_map<int, int> loadedSlots;
    EnsureOwnerLock();
    EnterCriticalSection(&g_ownerLock);
    loadedSlots = g_vehicleOwners;
    const bool wasV2 = g_loadedVehicleOwnersV2;
    LeaveCriticalSection(&g_ownerLock);

    std::unordered_map<const BYTE*, uint8_t> boundPtrs;
    std::unordered_map<int, int> boundIdx;
    boundPtrs.reserve((size_t)count);
    boundIdx.reserve((size_t)count);
    int healedCount = 0;

    for (int i = 0; i < count; ++i) {
        const BYTE* veh = liveVec[i].first;
        const int vehId = liveVec[i].second;
        if (!veh || !IsPointerLikeX64((uintptr_t)veh)) continue;
        int slotOwner = 0;
        auto it = loadedSlots.find(i);
        if (it == loadedSlots.end() && vehId >= 0 && vehId != i) {
            it = loadedSlots.find(vehId);
        }
        if (it != loadedSlots.end() && (it->second == 1 || it->second == 2)) {
            slotOwner = it->second;
        }
        if (!wasV2 && (slotOwner == 1 || slotOwner == 2)) {
            const int strictOwner = InferUnambiguousLegacyVehicleOwner(world, veh);
            if ((strictOwner == 1 || strictOwner == 2) && strictOwner != slotOwner) {
                slotOwner = strictOwner;
                healedCount++;
            }
        }
        if (slotOwner != 1 && slotOwner != 2) {
            slotOwner = InferInitialVehicleOwner(world, veh);
            if (slotOwner != 1 && slotOwner != 2) slotOwner = 1;
        }
        boundPtrs[veh] = static_cast<uint8_t>(slotOwner);
        boundIdx[i] = slotOwner;
    }

    EnsureOwnerLock();
    EnterCriticalSection(&g_ownerLock);
    g_vehiclePtrOwners.swap(boundPtrs);
    g_vehicleOwners.swap(boundIdx);
    g_loadedVehicleOwnersV2 = true;
    g_lastSeededVehCount.store((size_t)count, std::memory_order_release);
    g_vehPtrOwnersNeedAudit.store(false, std::memory_order_release);
    TwoStates_BumpVehOwnerMapGen();
    LeaveCriticalSection(&g_ownerLock);

    if (healedCount > 0) {
        DiagLog_Printf("INFO", "[TWO_STATES] healed_legacy_vehicle_owners count=%d total=%d",
                       healedCount, count);
    }
}

void SeedUnownedVehiclesOnce(const BYTE* world)
{
    std::vector<std::pair<const BYTE*, int>> liveVec;
    bool confirmedEmpty = false;
    CollectLiveVehiclePtrAndIds(world, liveVec, &confirmedEmpty);
    const size_t count = liveVec.size();
    if (count == 0) {
        if (confirmedEmpty) {
            if (g_vehPtrOwnersNeedAudit.load(std::memory_order_acquire) ||
                g_lastSeededVehCount.load(std::memory_order_acquire) != 0) {
                EnsureOwnerLock();
                EnterCriticalSection(&g_ownerLock);
                if (!g_vehiclePtrOwners.empty() || !g_vehicleOwners.empty()) {
                    g_vehiclePtrOwners.clear();
                    g_vehicleOwners.clear();
                    TwoStates_BumpVehOwnerMapGen();
                }
                LeaveCriticalSection(&g_ownerLock);
            }
            g_lastSeededVehCount.store(0, std::memory_order_release);
            g_vehPtrOwnersNeedAudit.store(false, std::memory_order_release);
        }
        return;
    }
    if (!g_vehPtrOwnersNeedAudit.load(std::memory_order_acquire) &&
        g_lastSeededVehCount.load(std::memory_order_acquire) == count) {
        return;
    }

    EnsureBldPtrOwnerCache(world);
    std::unordered_set<const BYTE*> liveSet;
    liveSet.reserve(count);
    std::vector<std::pair<const BYTE*, std::pair<int, int>>> toPin;
    for (size_t i = 0; i < count; ++i) {
        const BYTE* veh = liveVec[i].first;
        if (!veh || !IsPointerLikeX64((uintptr_t)veh)) continue;
        liveSet.insert(veh);
        if (LookupVehPtrOwnerInCache(veh) != 0) continue;
        int owner = InferInitialVehicleOwner(world, veh);
        if (owner != 1 && owner != 2) owner = 1;
        toPin.emplace_back(veh, std::make_pair(static_cast<int>(i), owner));
    }

    EnsureOwnerLock();
    EnterCriticalSection(&g_ownerLock);
    bool changed = false;
    for (auto it = g_vehiclePtrOwners.begin(); it != g_vehiclePtrOwners.end(); ) {
        if (liveSet.find(it->first) == liveSet.end()) {
            it = g_vehiclePtrOwners.erase(it);
            changed = true;
        } else {
            ++it;
        }
    }
    for (const auto& item : toPin) {
        if (g_vehiclePtrOwners.find(item.first) == g_vehiclePtrOwners.end()) {
            g_vehiclePtrOwners[item.first] = static_cast<uint8_t>(item.second.second);
            g_vehicleOwners[item.second.first] = item.second.second;
            changed = true;
        }
    }
    if (changed) TwoStates_BumpVehOwnerMapGen();
    g_lastSeededVehCount.store(count, std::memory_order_release);
    g_vehPtrOwnersNeedAudit.store(false, std::memory_order_release);
    LeaveCriticalSection(&g_ownerLock);
}

int TwoStates_GetZoneAt(float x, float z)
{
    const float d = TwoStates_BorderSignedDistance(x, z);
    if (d < -g_borderHalfWidth) return 1; // West / NW Republic
    if (d >  g_borderHalfWidth) return 2; // East / SE Republic
    return 0;                             // Shared Border Zone
}

int TwoStates_GetStateAtWorldPos(float x, float z)
{
    return TwoStates_GetBuildingOwner(0, x, z);
}

bool TwoStates_CanBuildAt(float x, float z, int state)
{
    if (!TwoStates_IsActive()) return true;
    int s = (state == 1 || state == 2) ? state : TwoStates_LocalState();
    int zone = TwoStates_GetZoneAt(x, z);
    // Each state can build on its own side AND inside the shared border strip (zone == 0).
    return zone == 0 || zone == s;
}

bool TwoStates_CanDemolishAt(float x, float z, int state)
{
    if (!TwoStates_IsActive()) return true;
    int s = (state == 1 || state == 2) ? state : TwoStates_LocalState();
    int zone = TwoStates_GetZoneAt(x, z);
    if (zone == 0) {
        int owner = TwoStates_GetBuildingOwner(0, x, z);
        return owner == s;
    }
    return zone == s;
}

bool TwoStates_CanControlBuilding(int buildingId, float x, float z, int state)
{
    if (!TwoStates_IsActive()) return true;
    int s = (state == 1 || state == 2) ? state : TwoStates_LocalState();
    int owner = TwoStates_GetBuildingOwner(buildingId, x, z);
    return owner == s;
}

bool TwoStates_CanControlVehicle(const BYTE* vehiclePtr, int state)
{
    if (!TwoStates_IsActive() || !vehiclePtr) return true;
    int s = (state == 1 || state == 2) ? state : TwoStates_LocalState();
    int id = -1;
    bool readOk = false;
    DiagLog_BeginSafeSeh();
    __try {
        id = *(const int*)(vehiclePtr + VEH_ID_OFFSET);
        readOk = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        readOk = false;
    }
    DiagLog_EndSafeSeh();
    if (!readOk) return true;
    int owner = TwoStates_GetVehicleOwner(id, vehiclePtr);
    return owner == s;
}

static void NotifyTerritoryRefused(const char* actionDesc, float x, float z)
{
    ULONGLONG now = GetTickCount64();
    if (now - g_lastRefuseLogMs < 1500) return;
    g_lastRefuseLogMs = now;
    int other = (TwoStates_LocalState() == 1) ? 2 : 1;
    const char* act = actionDesc ? actionDesc : Tr("действие", "action");
    SaveStatus(Tr("[ДВА ГОСУДАРСТВА] Запрещено (%s на (X=%.0f, Z=%.0f)): это территория/собственность «%s»!",
                  "[TWO STATES] Forbidden (%s at (X=%.0f, Z=%.0f)): territory/property of '%s'!"),
               act, x, z, TwoStates_StateName(other));
    char toast[220];
    _snprintf_s(toast, sizeof(toast), _TRUNCATE,
                Tr("⛔ Запрещено (%s): собственность «%s»!",
                   "⛔ Forbidden (%s): property of '%s'!"),
                act, TwoStates_StateName(other));
    TwoStates_AddToast(toast, 3);
}

bool TwoStates_CheckBuildAllowed(float x, float z, const char* actionDesc)
{
    if (TwoStates_CanBuildAt(x, z)) return true;
    NotifyTerritoryRefused(actionDesc, x, z);
    return false;
}

bool TwoStates_CheckDemolishAllowed(float x, float z, const char* actionDesc)
{
    if (TwoStates_CanDemolishAt(x, z)) return true;
    NotifyTerritoryRefused(actionDesc, x, z);
    return false;
}

bool TwoStates_CheckBuildingControlAllowed(int buildingId, float x, float z, const char* actionDesc)
{
    if (TwoStates_CanControlBuilding(buildingId, x, z)) return true;
    NotifyTerritoryRefused(actionDesc, x, z);
    return false;
}

bool TwoStates_CheckBuildingControlAllowed(const BYTE* buildingPtr, const char* actionDesc)
{
    if (!TwoStates_IsActive() || !buildingPtr) return true;
    float x = 0.0f, z = 0.0f;
    bool readOk = false;
    DiagLog_BeginSafeSeh();
    __try {
        x = *(const float*)(buildingPtr + OBJ_POS_OFFSET);
        z = *(const float*)(buildingPtr + OBJ_POS_OFFSET + 8);
        readOk = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        readOk = false;
    }
    DiagLog_EndSafeSeh();
    if (!readOk) return true;
    return TwoStates_CheckBuildingControlAllowed(TwoStates_BuildingPosKey(x, z), x, z,
                                                 actionDesc ? actionDesc : Tr("настройка чужого здания", "configuring foreign building"));
}

bool TwoStates_CheckVehicleControlAllowed(const BYTE* vehiclePtr, const char* actionDesc)
{
    if (TwoStates_CanControlVehicle(vehiclePtr)) return true;
    float vx = 0.0f, vz = 0.0f;
    DiagLog_BeginSafeSeh();
    __try {
        if (vehiclePtr) {
            vx = *(const float*)(vehiclePtr + VEH_POS_OFFSET);
            vz = *(const float*)(vehiclePtr + VEH_POS_OFFSET + 8);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    DiagLog_EndSafeSeh();
    NotifyTerritoryRefused(actionDesc, vx, vz);
    return false;
}

// ---------------------------------------------------------------------------
// Entity Pruning (Feature 35 & 36)
// ---------------------------------------------------------------------------

static void CollectLiveStructures(size_t beginRva, int count, std::unordered_set<int>& outLive)
{
    uintptr_t vecBegin = 0;
    if (count <= 0 || !SafeReadPod(g_exeBase + beginRva, &vecBegin) || vecBegin == 0) return;
    for (int i = 0; i < count; ++i) {
        uintptr_t ptr = 0;
        if (SafeReadPod((const void*)(vecBegin + (size_t)i * sizeof(void*)), &ptr) && ptr != 0) {
            float x = 0.0f, z = 0.0f;
            SafeReadPod((const void*)(ptr + OBJ_POS_OFFSET), &x);
            SafeReadPod((const void*)(ptr + OBJ_POS_OFFSET + 8), &z);
            outLive.insert(TwoStates_BuildingPosKey(x, z));
            int id = 0;
            if (SafeReadPod((const void*)ptr, &id) && id > 0) {
                outLive.insert(id);
            }
        }
    }
}

void TwoStates_PruneDeadEntities(bool checkWorldLoaded)
{
    if (!g_exeBase) return;
    if (checkWorldLoaded && !SafeIsWorldLoaded(g_exeBase)) return;

    std::unordered_set<const BYTE*> liveVehPtrs;
    std::vector<std::pair<const BYTE*, int>> liveVehOrder;
    std::unordered_set<int> liveBuildings;

    // Snapshot live vehicles and IDs outside g_ownerLock via SafeReadPod
    CollectLiveVehiclePtrAndIds(g_exeBase + WORLD_RVA, liveVehOrder);
    const int vehCount = static_cast<int>(liveVehOrder.size());
    liveVehPtrs.reserve(liveVehOrder.size());
    for (const auto& item : liveVehOrder) {
        if (item.first != nullptr) liveVehPtrs.insert(item.first);
    }

    // Collect live buildings & constructions via SafeReadPod
    CollectLiveStructures(VEC_BUILDINGS_BEGIN_RVA, GetWorldBuildingCount(), liveBuildings);
    CollectLiveStructures(VEC_CONSTRUCTIONS_BEGIN_RVA, GetWorldConstructionCount(), liveBuildings);

    EnsureOwnerLock();
    EnterCriticalSection(&g_ownerLock);
    bool erasedVeh = false;
    for (auto it = g_vehiclePtrOwners.begin(); it != g_vehiclePtrOwners.end(); ) {
        if (liveVehPtrs.find(it->first) == liveVehPtrs.end()) {
            it = g_vehiclePtrOwners.erase(it);
            erasedVeh = true;
        } else {
            ++it;
        }
    }
    if (!liveVehOrder.empty()) {
        std::unordered_map<int, int> rebuilt;
        rebuilt.reserve(g_vehiclePtrOwners.size() + liveVehOrder.size());
        for (size_t i = 0; i < liveVehOrder.size(); ++i) {
            const BYTE* vp = liveVehOrder[i].first;
            if (!vp) continue;
            const int vehId = liveVehOrder[i].second;
            int owner = 0;
            auto it = g_vehiclePtrOwners.find(vp);
            if (it != g_vehiclePtrOwners.end() && (it->second == 1 || it->second == 2)) {
                owner = static_cast<int>(it->second);
            } else if (vehId > vehCount + 64) {
                auto itId = g_vehicleOwners.find(vehId);
                if (itId != g_vehicleOwners.end() && (itId->second == 1 || itId->second == 2)) {
                    owner = itId->second;
                    g_vehiclePtrOwners[vp] = static_cast<uint8_t>(owner);
                    erasedVeh = true;
                }
            }
            if (owner == 1 || owner == 2) {
                rebuilt[static_cast<int>(i)] = owner;
                if (vehId > vehCount + 64 && g_vehicleOwners.find(vehId) != g_vehicleOwners.end()) {
                    rebuilt[vehId] = owner;
                }
            }
        }
        if (rebuilt != g_vehicleOwners) {
            g_vehicleOwners.swap(rebuilt);
            erasedVeh = true;
        }
    } else if (!g_vehicleOwners.empty()) {
        g_vehicleOwners.clear();
        erasedVeh = true;
    }
    if (erasedVeh) TwoStates_BumpVehOwnerMapGen();
    bool erasedBld = false;
    for (auto it = g_buildingOwners.begin(); it != g_buildingOwners.end(); ) {
        if (liveBuildings.find(it->first) == liveBuildings.end()) {
            it = g_buildingOwners.erase(it);
            erasedBld = true;
        } else {
            ++it;
        }
    }
    if (erasedBld) TwoStates_BumpOwnerMapGen();
    LeaveCriticalSection(&g_ownerLock);
}

// ---------------------------------------------------------------------------
// Per-State Auto-Replace Rule Slices & Pathfinder Candidate Depot Filtering
// ---------------------------------------------------------------------------

struct RawAutoReplaceEntry {
    BYTE* targetType;
    BYTE* newType;
    BYTE* slotAddr;
};

static thread_local std::vector<RawAutoReplaceEntry> t_autoReplaceRawScratch;

static bool ReadAutoReplaceEntriesRawSeh(const BYTE* mgr, RawAutoReplaceEntry* outEntries,
                                         int maxEntries, int* outCount, bool* outHasUiRows)
{
    if (!outEntries || maxEntries <= 0 || !outCount || !outHasUiRows) return false;
    *outCount = 0;
    *outHasUiRows = false;
    if (!mgr || !IsPointerLikeX64((uintptr_t)mgr)) return false;
    DiagLog_BeginSafeSeh();
    bool ok = false;
    __try {
        const BYTE* catsBuf = *(const BYTE* const*)(mgr + AUTO_REPLACE_MGR_CATS_PTR_OFF);
        int32_t catCount = *(const int32_t*)(mgr + AUTO_REPLACE_MGR_CAT_COUNT_OFF);
        const BYTE* uiBeg = *(const BYTE* const*)(mgr + AUTO_REPLACE_MGR_UI_ROWS_BEGIN_OFF);
        const BYTE* uiEnd = *(const BYTE* const*)(mgr + AUTO_REPLACE_MGR_UI_ROWS_END_OFF);
        *outHasUiRows = (uiBeg && uiEnd > uiBeg);
        if (catsBuf && IsPointerLikeX64((uintptr_t)catsBuf) && catCount > 0) {
            if (catCount > (int32_t)AUTO_REPLACE_MAX_CATS) catCount = (int32_t)AUTO_REPLACE_MAX_CATS;
            int n = 0;
            for (int32_t c = 0; c < catCount && n < maxEntries; ++c) {
                const BYTE* cat = catsBuf + AUTO_REPLACE_CAT_BASE_OFF + (size_t)c * AUTO_REPLACE_CAT_STRIDE;
                if (!IsPointerLikeX64((uintptr_t)cat)) continue;
                const BYTE* beg = *(const BYTE* const*)(cat + AUTO_REPLACE_CAT_RULES_BEGIN_OFF);
                const BYTE* end = *(const BYTE* const*)(cat + AUTO_REPLACE_CAT_RULES_END_OFF);
                if (!beg || !end || ((uintptr_t)beg & 7u) != 0 || ((uintptr_t)end & 7u) != 0 ||
                    (uintptr_t)end <= (uintptr_t)beg || !IsPointerLikeX64((uintptr_t)beg)) {
                    continue;
                }
                const size_t ruleBytes = static_cast<size_t>((uintptr_t)end - (uintptr_t)beg);
                if (ruleBytes > 4096u * AUTO_REPLACE_RULE_STRIDE) continue;
                const size_t ruleCount = ruleBytes / AUTO_REPLACE_RULE_STRIDE;
                for (size_t r = 0; r < ruleCount && n < maxEntries; ++r) {
                    const BYTE* entry = beg + r * AUTO_REPLACE_RULE_STRIDE;
                    BYTE* tType = *(BYTE* const*)(entry + 0);
                    BYTE* nType = *(BYTE* const*)(entry + 8);
                    if (!tType || !IsPointerLikeX64((uintptr_t)tType)) continue;
                    outEntries[n].targetType = tType;
                    outEntries[n].newType = nType;
                    outEntries[n].slotAddr = const_cast<BYTE*>(entry + 8);
                    ++n;
                }
            }
            *outCount = n;
            ok = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static bool ReadVehTypeNormScript(const BYTE* vt, char* outNorm, size_t outCap)
{
    outNorm[0] = '\0';
    if (!vt || !IsPointerLikeX64((uintptr_t)vt)) return false;
    char raw[160] = {};
    if (!SafeMemcpyPod(raw, vt + VEH_TYPE_SCRIPT_NAME_OFFSET, sizeof(raw) - 1)) return false;
    raw[sizeof(raw) - 1] = '\0';
    if (!raw[0]) return false;
    Ref_NormalizeVehicleScriptName(raw, outNorm, outCap);
    return outNorm[0] != '\0';
}

static void EnsureAutoReplaceRulesSeededLocked(const BYTE* world)
{
    if (g_stateAutoReplaceSeeded || g_stateAutoReplaceLoadedFromMeta || !world) return;
    BYTE* mgr = nullptr;
    if (!SafeReadPod(world + WORLD_AUTO_REPLACE_MGR_OFFSET, &mgr) || !mgr) return;
    if (t_autoReplaceRawScratch.size() < 4096u) t_autoReplaceRawScratch.resize(4096u);
    int rawCount = 0;
    bool hasUiRows = false;
    if (!ReadAutoReplaceEntriesRawSeh(mgr, t_autoReplaceRawScratch.data(), (int)t_autoReplaceRawScratch.size(),
                                      &rawCount, &hasUiRows)) {
        return;
    }
    for (int i = 0; i < rawCount; ++i) {
        if (!t_autoReplaceRawScratch[i].newType) continue;
        char tNorm[160] = {}, nNorm[160] = {};
        if (ReadVehTypeNormScript(t_autoReplaceRawScratch[i].targetType, tNorm, sizeof(tNorm)) &&
            ReadVehTypeNormScript(t_autoReplaceRawScratch[i].newType, nNorm, sizeof(nNorm))) {
            for (int s = 0; s < 2; ++s) {
                if (g_stateAutoReplaceCleared[s].find(tNorm) == g_stateAutoReplaceCleared[s].end()) {
                    g_stateAutoReplaceRules[s].emplace(tNorm, nNorm);
                }
            }
        }
    }
    g_stateAutoReplaceSeeded = true;
}

void EnsureAutoReplaceRulesSeeded(const BYTE* world)
{
    TwoStates_EnsureAutoReplaceLock();
    EnterCriticalSection(&g_autoReplaceLock);
    EnsureAutoReplaceRulesSeededLocked(world);
    LeaveCriticalSection(&g_autoReplaceLock);
}

void TwoStates_RecordAutoReplaceRule(int stateOwner, const char* targetScript, const char* newScript)
{
    if ((stateOwner != 1 && stateOwner != 2) || !targetScript || !targetScript[0]) return;
    char tNorm[160] = {};
    Ref_NormalizeVehicleScriptName(targetScript, tNorm, sizeof(tNorm));
    if (!tNorm[0]) return;
    char nNorm[160] = {};
    if (newScript && newScript[0]) {
        Ref_NormalizeVehicleScriptName(newScript, nNorm, sizeof(nNorm));
    }
    TwoStates_EnsureAutoReplaceLock();
    EnterCriticalSection(&g_autoReplaceLock);
    auto& slice = g_stateAutoReplaceRules[stateOwner - 1];
    auto& cleared = g_stateAutoReplaceCleared[stateOwner - 1];
    if (nNorm[0]) {
        slice[tNorm] = nNorm;
        cleared.erase(tNorm);
    } else {
        slice.erase(tNorm);
        cleared.insert(tNorm);
    }
    g_mountedAutoReplaceState = 0;
    g_mountedAutoReplaceMgr = nullptr;
    ++g_autoReplaceRuleGen;
    LeaveCriticalSection(&g_autoReplaceLock);
}

static bool ApplyAutoReplacePatchesSeh(BYTE* mgr, const RawAutoReplaceEntry* patches,
                                       int count, bool useEngineSetter)
{
    if (!mgr || !patches || count <= 0) return true;
    typedef void (__fastcall* SetAutoReplaceFn)(BYTE* mgr, BYTE* targetType, BYTE* newType);
    BYTE firstByte = 0;
    SetAutoReplaceFn setter = (useEngineSetter && g_exeBase &&
                               SafeReadPod(g_exeBase + RVA_SET_AUTO_REPLACE, &firstByte) && firstByte != 0)
        ? reinterpret_cast<SetAutoReplaceFn>(g_exeBase + RVA_SET_AUTO_REPLACE)
        : nullptr;
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        for (int i = 0; i < count; ++i) {
            if (setter) {
                setter(mgr, patches[i].targetType, patches[i].newType);
            } else {
                *(BYTE**)(patches[i].slotAddr) = patches[i].newType;
            }
        }
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

void TwoStates_MountAutoReplaceRulesForState(BYTE* world, int stateOwner)
{
    if (!TwoStates_IsActive() || !world || (stateOwner != 1 && stateOwner != 2)) return;
    BYTE* mgr = nullptr;
    if (!SafeReadPod(world + WORLD_AUTO_REPLACE_MGR_OFFSET, &mgr) || !mgr) return;
    TwoStates_EnsureAutoReplaceLock();
    EnterCriticalSection(&g_autoReplaceLock);
    EnsureAutoReplaceRulesSeededLocked(world);
    const bool isPureUi = !g_inSimStep && !g_inCommand;
    if (g_mountedAutoReplaceState == stateOwner && g_mountedAutoReplaceMgr == mgr &&
        !(isPureUi && g_autoReplaceUiRowsDirty)) {
        LeaveCriticalSection(&g_autoReplaceLock);
        return;
    }

    if (t_autoReplaceRawScratch.size() < 4096u) t_autoReplaceRawScratch.resize(4096u);
    int rawCount = 0;
    bool hasUiRows = false;
    if (!ReadAutoReplaceEntriesRawSeh(mgr, t_autoReplaceRawScratch.data(), (int)t_autoReplaceRawScratch.size(),
                                      &rawCount, &hasUiRows)) {
        LeaveCriticalSection(&g_autoReplaceLock);
        return;
    }

    const auto& slice = g_stateAutoReplaceRules[stateOwner - 1];
    const uint64_t snapGen = g_autoReplaceRuleGen;
    std::vector<RawAutoReplaceEntry> patches;
    const bool forceUiRefresh = isPureUi && hasUiRows && g_autoReplaceUiRowsDirty;
    for (int i = 0; i < rawCount; ++i) {
        char tNorm[160] = {};
        if (!ReadVehTypeNormScript(t_autoReplaceRawScratch[i].targetType, tNorm, sizeof(tNorm))) continue;
        BYTE* desired = nullptr;
        auto it = slice.find(tNorm);
        if (it != slice.end() && !it->second.empty()) {
            desired = Ref_FindVehicleTypeByScriptName(world, it->second.c_str());
        }
        if (t_autoReplaceRawScratch[i].newType != desired || forceUiRefresh) {
            RawAutoReplaceEntry p = t_autoReplaceRawScratch[i];
            p.newType = desired;
            patches.push_back(p);
        }
    }
    if (!patches.empty()) {
        const bool useEngineSetter = hasUiRows && isPureUi;
        const uint64_t myMountSeq = ++g_autoReplaceMountSeq;
        LeaveCriticalSection(&g_autoReplaceLock);
        const bool patchOk = ApplyAutoReplacePatchesSeh(mgr, patches.data(), (int)patches.size(), useEngineSetter);
        EnterCriticalSection(&g_autoReplaceLock);
        if (g_autoReplaceMountSeq == myMountSeq) {
            if (patchOk && g_autoReplaceRuleGen == snapGen) {
                if (hasUiRows && !isPureUi) {
                    g_autoReplaceUiRowsDirty = true;
                } else if (useEngineSetter) {
                    g_autoReplaceUiRowsDirty = false;
                }
                g_mountedAutoReplaceState = stateOwner;
                g_mountedAutoReplaceMgr = mgr;
            } else if (!patchOk) {
                g_mountedAutoReplaceState = 0;
                g_mountedAutoReplaceMgr = nullptr;
            }
        }
        LeaveCriticalSection(&g_autoReplaceLock);
        return;
    } else if (isPureUi) {
        g_autoReplaceUiRowsDirty = false;
    }
    g_mountedAutoReplaceState = stateOwner;
    g_mountedAutoReplaceMgr = mgr;
    LeaveCriticalSection(&g_autoReplaceLock);
}

std::string SerializeAutoReplaceRulesForState(int stateOwner)
{
    if (stateOwner != 1 && stateOwner != 2) return "";
    TwoStates_EnsureAutoReplaceLock();
    EnterCriticalSection(&g_autoReplaceLock);
    const auto& slice = g_stateAutoReplaceRules[stateOwner - 1];
    std::string out;
    for (const auto& kv : slice) {
        if (kv.first.empty() || kv.second.empty()) continue;
        if (!out.empty()) out.push_back(';');
        out.append(kv.first);
        out.push_back('=');
        out.append(kv.second);
    }
    LeaveCriticalSection(&g_autoReplaceLock);
    return out;
}

void ParseAutoReplaceRulesForState(int stateOwner, const std::string& val)
{
    if (stateOwner != 1 && stateOwner != 2) return;
    TwoStates_EnsureAutoReplaceLock();
    EnterCriticalSection(&g_autoReplaceLock);
    auto& slice = g_stateAutoReplaceRules[stateOwner - 1];
    slice.clear();
    g_stateAutoReplaceCleared[stateOwner - 1].clear();
    size_t pos = 0;
    while (pos < val.size()) {
        size_t semi = val.find(';', pos);
        if (semi == std::string::npos) semi = val.size();
        const std::string item = val.substr(pos, semi - pos);
        const size_t eq = item.find('=');
        if (eq != std::string::npos && eq > 0 && eq + 1 < item.size()) {
            char tNorm[160] = {}, nNorm[160] = {};
            Ref_NormalizeVehicleScriptName(item.substr(0, eq).c_str(), tNorm, sizeof(tNorm));
            Ref_NormalizeVehicleScriptName(item.substr(eq + 1).c_str(), nNorm, sizeof(nNorm));
            if (tNorm[0] && nNorm[0]) slice[tNorm] = nNorm;
        }
        pos = semi + 1;
    }
    g_stateAutoReplaceLoadedFromMeta = true;
    g_stateAutoReplaceSeeded = true;
    g_mountedAutoReplaceState = 0;
    g_mountedAutoReplaceMgr = nullptr;
    ++g_autoReplaceRuleGen;
    LeaveCriticalSection(&g_autoReplaceLock);
}

void TwoStates_FilterAutoReplacePfResultNodes(BYTE* pf, int owner)
{
    if (!pf || (owner != 1 && owner != 2) || !IsPointerLikeX64((uintptr_t)pf)) return;
    const BldPtrOwnerSlot* slots = nullptr;
    size_t mask = 0;
    TwoStates_GetActiveBldPtrCacheView(&slots, &mask);
    DiagLog_BeginSafeSeh();
    __try {
        BYTE** beg = *(BYTE***)(pf + PF_RESULT_NODES_BEGIN_OFF);
        BYTE** end = *(BYTE***)(pf + PF_RESULT_NODES_END_OFF);
        if (beg && end && ((uintptr_t)beg & 7u) == 0 && ((uintptr_t)end & 7u) == 0 &&
            (uintptr_t)end > (uintptr_t)beg && IsPointerLikeX64((uintptr_t)beg)) {
            const size_t count = static_cast<size_t>(end - beg);
            if (count <= 65536u) {
                size_t writeIdx = 0;
                for (size_t i = 0; i < count; ++i) {
                    BYTE* node = beg[i];
                    if (!node || !IsPointerLikeX64((uintptr_t)node)) continue;
                    const BYTE* bld = *(const BYTE* const*)(node + PF_NODE_BLD_PTR_OFF);
                    if (!bld || !IsPointerLikeX64((uintptr_t)bld)) continue;
                    if (LookupBldPtrOwnerInSlots(slots, mask, bld) == owner) {
                        beg[writeIdx++] = node;
                    }
                }
                *(BYTE***)(pf + PF_RESULT_NODES_END_OFF) = beg + writeIdx;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

void TwoStates_BindLoadedVehiclesForTest(const BYTE* world)
{
    TwoStates_BindLoadedVehiclesFromSlots(world);
}

void TwoStates_FilterAutoReplacePfResultNodesForTest(BYTE* pf, int owner)
{
    TwoStates_FilterAutoReplacePfResultNodes(pf, owner);
}

void TwoStates_SetReplaceSpawnOwnerForTest(int owner)
{
    TwoStates_SetReplaceSpawnOwnerForScope(owner);
}

void TwoStates_ResetAutoReplaceSlicesForTest()
{
    TwoStates_ResetAutoReplaceSlices();
}
