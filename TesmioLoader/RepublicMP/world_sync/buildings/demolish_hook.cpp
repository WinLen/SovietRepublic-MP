// SPDX-License-Identifier: GPL-3.0-only
// See demolish_hook.h.
#include "demolish_hook.h"
#include "../local_builds.h"          // LocalBuilds_InBuildingPlacement
#include "../terrain/terrain_hook.h"          // g_terrainApplyingRemote
#include "build_sync.h"     // BuildSync_SendDemolish, BuildSync_IsApplyingRemote
#include "../networks/road_sync.h"      // RoadSync_IsApplyingSegment
#include "../../lockstep/commands.h"
#include "../../determinism/determinism.h"
#include "../../session/two_states.h"
#include "../../session/save_sync.h"
#include "../../core/engine_rva.h"
#include "../../core/safe_mem.h"
#include "../../ui/native_menu.h"
#include "../../ui/sync_block.h"
#include "../../ui/lang.h"
#include <intrin.h>
#include <algorithm>
#include <vector>
#pragma intrinsic(_ReturnAddress)
#pragma intrinsic(_AddressOfReturnAddress)

#define OBJ_TYPE_OFFSET 0x318          // building type record
#define TYPE_CATEGORY_OFFSET 0x368     // int category in the type record
#define OBJ_DEMOLISH_FLAG_OFFSET 0xeb1 // zeroed by some player paths before the call, 1 in building window
#ifndef BLD_IS_DEMOLITION_SITE_OFFSET
#define BLD_IS_DEMOLITION_SITE_OFFSET 0xEA8u
#endif

static constexpr unsigned long long kCallerDialog424Rva    = 0x83DA62ull;
static constexpr unsigned long long kDialog424SkipWriteRva = 0x83DAB1ull; // closes dialog + sound/shake
static constexpr unsigned long long kDialog424SkipAllRva   = 0x83DB68ull; // skips +0x879/+0x630, shake & sounds
static constexpr unsigned long long kCallerDemolOfficeReg  = 0x1F53A8ull;
static constexpr unsigned long long kCallerDemolOfficeNet  = 0x1F592Eull;

struct PendingDemolishEntry {
    int       bldId;
    ULONGLONG sentMs;
    bool      used;
};
static constexpr int       kPendingDemolishCapacity = 8;
static constexpr ULONGLONG kPendingDemolishTtlMs    = 350ull;
static INIT_ONCE            g_pendingLockOnce       = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION     g_pendingLock;
static PendingDemolishEntry g_pendingDemolish[kPendingDemolishCapacity] = {};

// mov rax,rsp / mov [rax+20],r9b / mov [rax+18],r8b / mov [rax+10],rdx -
// 15 bytes, none RIP-relative (SOVIET64.exe, 2026-09-07).
static const unsigned char kDemolishExpect[15] = {
    0x48, 0x8B, 0xC4, 0x44, 0x88, 0x48, 0x20, 0x44,
    0x88, 0x40, 0x18, 0x48, 0x89, 0x50, 0x10
};

typedef void (*DemolishFn)(__int64 thisPtr, __int64 building,
                           unsigned long long p3, unsigned long long p4,
                           unsigned long long p5, unsigned long long p6,
                           unsigned long long p7);
static DemolishFn g_origDemolish = nullptr;

static volatile long g_depth = 0;
static volatile LONG64 g_scrubbedCits = 0;
static volatile LONG64 g_scrubbedSiteLinks = 0;

void DemolishHook_Bind(const TsmHost* host)
{
    TsmBind(host);
}

bool DemolishHook_InDemolish()
{
    return g_depth > 0;
}

unsigned long long DemolishHook_GetScrubbedCitsCount()
{
    return static_cast<unsigned long long>(InterlockedCompareExchange64(&g_scrubbedCits, 0, 0));
}

unsigned long long DemolishHook_GetScrubbedSiteLinksCount()
{
    return static_cast<unsigned long long>(InterlockedCompareExchange64(&g_scrubbedSiteLinks, 0, 0));
}

// Captured in the hook, sent from DemolishHook_Tick (game thread, after the
// frame's terrain batch is closed, so the fence stamp covers it).
struct DemolishCapture {
    BuildSyncMsg msg;
    unsigned long long callerRva;
};
#define MAX_DEMOLISH_CAPTURES 32
static DemolishCapture g_captures[MAX_DEMOLISH_CAPTURES];
static int g_captureCount = 0;

void DemolishHook_Reset()
{
    TsmScopedCsLock lock(&g_pendingLockOnce, &g_pendingLock);
    memset(g_pendingDemolish, 0, sizeof(g_pendingDemolish));
    g_captureCount = 0;
    InterlockedExchange64(&g_scrubbedCits, 0);
    InterlockedExchange64(&g_scrubbedSiteLinks, 0);
}

static bool CheckAndRecordPendingDemolish(int bldId, ULONGLONG nowMs)
{
    TsmScopedCsLock lock(&g_pendingLockOnce, &g_pendingLock);
    int freeIdx = -1;
    int oldestIdx = 0;
    ULONGLONG oldestMs = (ULONGLONG)-1;
    for (int i = 0; i < kPendingDemolishCapacity; ++i) {
        PendingDemolishEntry& e = g_pendingDemolish[i];
        if (e.used && (nowMs < e.sentMs || (nowMs - e.sentMs) >= kPendingDemolishTtlMs)) {
            e.used = false;
        }
        if (e.used) {
            if (e.bldId == bldId) {
                return true;
            }
            if (e.sentMs < oldestMs) {
                oldestMs = e.sentMs;
                oldestIdx = i;
            }
        } else if (freeIdx < 0) {
            freeIdx = i;
        }
    }
    const int slot = (freeIdx >= 0) ? freeIdx : oldestIdx;
    g_pendingDemolish[slot] = { bldId, nowMs, true };
    return false;
}

bool DemolishHook_CheckAndRecordPendingForTest(int bldId, ULONGLONG nowMs)
{
    return CheckAndRecordPendingDemolish(bldId, nowMs);
}

static bool CanTakeDemolishCaller(unsigned long long callerRva)
{
    const bool fromUi = (callerRva == kCallerDialog424Rva);
    return fromUi ? Commands_TakeUi() : Commands_TakeLocal();
}

bool DemolishHook_CanTakeCallerForTest(unsigned long long callerRva)
{
    return CanTakeDemolishCaller(callerRva);
}

static bool IsInBuildingsVector(__int64 building)
{
    const unsigned int kBeginRvas[2] = { VEC_BUILDINGS_BEGIN_RVA, VEC_CONSTRUCTIONS_BEGIN_RVA };
    const unsigned int kEndRvas[2]   = { VEC_BUILDINGS_END_RVA,   VEC_CONSTRUCTIONS_END_RVA };
    for (int v = 0; v < 2; ++v) {
        __int64* it = *(__int64**)(g_exeBase + kBeginRvas[v]);
        __int64* end = *(__int64**)(g_exeBase + kEndRvas[v]);
        for (; it && it < end; ++it)
            if (*it == building) return true;
    }
    return false;
}

static int BuildingCategory(__int64 building)
{
    __int64 type = *(__int64*)(building + OBJ_TYPE_OFFSET);
    return type ? *(int*)(type + TYPE_CATEGORY_OFFSET) : -1;
}

static void PopulateDemolishMsg(__int64 thisPtr, __int64 building, const unsigned long long args[5],
                                unsigned long long callerRva, BuildSyncMsg& msg)
{
    const float* p = (const float*)(building + OBJ_POS_OFFSET);
    msg.kind = BUILD_SYNC_KIND_DEMOLISH;
    msg.mode = BuildMode_Read();
    msg.x = p[0];
    msg.y = p[1];
    msg.z = p[2];
    msg.demolishCategory = BuildingCategory(building);
    for (int k = 0; k < 5; k++) msg.demolishArgs[k] = args[k];
    msg.demolishEb1 = *(unsigned char*)(building + OBJ_DEMOLISH_FLAG_OFFSET);
    msg.demolishShift = (msg.mode.rub != 0) ? 1 : 0;
    msg.demolishCtrl  = (msg.mode.usd != 0) ? 1 : 0;
    msg.fromDialog424 = (callerRva == kCallerDialog424Rva) ? 1 : 0;
    msg.autoSearchOffices = *(unsigned char*)(thisPtr + 0xC838);
    msg.assignFromTool = (callerRva == kCallerDemolOfficeReg || callerRva == kCallerDemolOfficeNet) ? 1 : 0;
    msg.assignPriority = (*(unsigned char*)(g_exeBase + 0xA9EC6D) != 0) ? 1 : 0;
    msg.assignIsDemolishOffice = 0;
    msg.sliderValue = 0;
    void* sliderWidget = *(void**)(thisPtr + 0xC830);
    if (sliderWidget && (msg.demolishEb1 != 0 || msg.fromDialog424)) {
        typedef float (*ReadSliderFn)(void*);
        msg.sliderValue = (int)((ReadSliderFn)(g_exeBase + 0x117120))(sliderWidget);
    }
    msg.assignOffice = kNoRef;
    msg.assignDist = 0.0f;
    if (msg.assignFromTool) {
        U64 office = *(U64*)(thisPtr + 0xD338);
        if (office && Ref_Building(office, msg.assignOffice)) {
            // Native 0x1F53A8 (regular building) always passes 0;
            // native 0x1F592E (network/rail) passes (office->cat == 0x1C [RCO]) ? 1 : 0.
            msg.assignIsDemolishOffice =
                (callerRva == kCallerDemolOfficeNet && BuildingCategory((__int64)office) == (int)BLD_CAT_RAIL_CO) ? 1 : 0;
        }
        if (callerRva == kCallerDemolOfficeNet)
            msg.assignDist = *(float*)(thisPtr + 0xF660);
    }
}

static void Capture(__int64 thisPtr, __int64 building, const unsigned long long args[5], void* ret)
{
    unsigned long long callerRva = (unsigned long long)((BYTE*)ret - g_exeBase);
    __try {
        if (thisPtr != (__int64)(g_exeBase + WORLD_THIS_RVA)) {
            Logf("republicmp  DEMOLISH: call from 0x%llX with a foreign thisPtr - not sent", callerRva);
            return;
        }
        if (!building || !IsInBuildingsVector(building)) {
            Logf("republicmp  DEMOLISH: object %p (caller 0x%llX) is not in the buildings vector - not sent",
                 (void*)building, callerRva);
            return;
        }
        if (g_captureCount == MAX_DEMOLISH_CAPTURES) {
            Logf("republicmp  DEMOLISH: capture buffer full - demolition at caller 0x%llX not sent", callerRva);
            return;
        }
        DemolishCapture& c = g_captures[g_captureCount++];
        memset(&c, 0, sizeof(c));
        PopulateDemolishMsg(thisPtr, building, args, callerRva, c.msg);
        c.callerRva = callerRva;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Logf("republicmp  DEMOLISH: <exception capturing demolition at caller 0x%llX>", callerRva);
    }
}

enum DemolishTakeResult {
    DEMOLISH_TAKE_PASSTHROUGH = 0,
    DEMOLISH_TAKE_SUBMITTED   = 1,
    DEMOLISH_TAKE_REJECTED    = 2,
};

// Lockstep (lockstep/commands): a local demolition becomes a command and is
// not made here; every PC demolishes the building at the next tick boundary
// (BuildSync_ApplyDemolishCommand finds it by position and category, as the
// replay does).
static DemolishTakeResult DemolishAsCommand(__int64 thisPtr, __int64 building, const unsigned long long args[5],
                                            unsigned long long callerRva, bool fromUi)
{
    BuildSyncMsg msg = {};
    int bldId = 0;
    __try {
        if (thisPtr != (__int64)(g_exeBase + WORLD_THIS_RVA) || !building || !IsInBuildingsVector(building))
            return DEMOLISH_TAKE_PASSTHROUGH;
        bldId = *(int*)building;
        PopulateDemolishMsg(thisPtr, building, args, callerRva, msg);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return DEMOLISH_TAKE_PASSTHROUGH;
    }
    if (!TwoStates_CheckBuildingControlAllowed(bldId, msg.x, msg.z, Tr("снос здания", "building demolition")))
        return DEMOLISH_TAKE_REJECTED; // swallow demolition of another state's building
    if (!fromUi && !msg.assignFromTool && CheckAndRecordPendingDemolish(bldId, GetTickCount64()))
        return DEMOLISH_TAKE_SUBMITTED; // suppress rapid Shift+LMB repeats while still swallowing 0x181190
    Commands_Submit(LS_CMD_DEMOLISH, &msg, sizeof(msg));
    return DEMOLISH_TAKE_SUBMITTED;
}

static void HookedDemolish(__int64 thisPtr, __int64 building,
                           unsigned long long p3, unsigned long long p4,
                           unsigned long long p5, unsigned long long p6,
                           unsigned long long p7)
{
    if (SaveSync_GetState() == SESSION_IDLE && !Determinism_SessionRunning() && !IsDualTestbed()) {
        InterlockedIncrement(&g_depth);
        g_origDemolish(thisPtr, building, p3, p4, p5, p6, p7);
        InterlockedDecrement(&g_depth);
        return;
    }

    void* ret = _ReturnAddress();
    void** retSlot = (void**)_AddressOfReturnAddress();
    unsigned long long callerRva = (unsigned long long)((BYTE*)ret - g_exeBase);
    long depth = InterlockedIncrement(&g_depth);

    // Only outermost calls by local play; everything else is either a
    // side effect of one, or remote work being replayed.
    if (depth == 1 && !LocalBuilds_InBuildingPlacement() && !BuildSync_IsApplyingRemote() &&
        !RoadSync_IsApplyingSegment() && g_terrainApplyingRemote == 0) {
        const bool fromUi = (callerRva == kCallerDialog424Rva);
        if (SyncBlock_IsActive() || SaveSync_IsWaitingLobbyActive() ||
            (NativeMenu_IsHostOnNextLoad() && SaveSync_GetState() != SESSION_IDLE)) {
            if (fromUi) {
                *retSlot = g_exeBase + kDialog424SkipAllRva;
            }
            SaveSync_NotifyWaitingLobbyActionBlocked();
            InterlockedDecrement(&g_depth);
            return;
        }
        unsigned long long args[5] = { p3, p4, p5, p6, p7 };
        const bool canTake = CanTakeDemolishCaller(callerRva);
        if (canTake) {
            const DemolishTakeResult taken = DemolishAsCommand(thisPtr, building, args, callerRva, fromUi);
            if (taken != DEMOLISH_TAKE_PASSTHROUGH) {
                if (fromUi) {
                    // Accepted: skip 0x83DA62..0x83DAB0 (+0x879/+0x630 writes) on UI thread while closing dialog.
                    // Rejected (TwoStates): also skip 0x83DAB1..0x83DB67 (camera shake + demolish sounds).
                    *retSlot = g_exeBase + (taken == DEMOLISH_TAKE_REJECTED ? kDialog424SkipAllRva : kDialog424SkipWriteRva);
                }
                InterlockedDecrement(&g_depth);
                return;
            }
        }
        // The replay channels are not used with the determinism layer on.
        if (!Determinism_IsActive()) Capture(thisPtr, building, args, ret);
    }

    g_origDemolish(thisPtr, building, p3, p4, p5, p6, p7);
    InterlockedDecrement(&g_depth);
}

typedef void (*DestroyBuildingFn)(void* world, BYTE* bld, unsigned char flag);
typedef void (*BuildingDtorFn)(BYTE* bld);
typedef void (*UnlinkBldCitizensFn)(void* world, BYTE* bld);
typedef void (*CitLeaveBldFn)(void* world, BYTE* cit, unsigned char a3, unsigned char forceIgnorePending, unsigned char a5);

static DestroyBuildingFn o_destroyBuilding = nullptr;
static BuildingDtorFn o_buildingDtor = nullptr;
static thread_local void* t_destroyingWorld = nullptr;
static thread_local BYTE* t_destroyingBld = nullptr;
static thread_local bool t_inDestroyBuildingTest = false;

#ifndef MGR_VIEWLIST_BEGIN_OFFSET
#define MGR_VIEWLIST_BEGIN_OFFSET 0xAA0
#endif
#ifndef MGR_VIEWLIST_SECONDARY_BEGIN_OFFSET
#define MGR_VIEWLIST_SECONDARY_BEGIN_OFFSET 0xAB8
#endif
static constexpr unsigned int kDemolishRendererRva    = 0x9E03A0u;
static constexpr unsigned int kDemolishRendererCsOff  = 0x80u;
static constexpr size_t       kDemolishViewListSlack  = 64u;
static constexpr int          kMaxDemolishNetworkMgrs = ROAD_SYNC_CATEGORY_COUNT + 2;

struct SavedDemolishViewHeader {
    __int64 begin;
    __int64 end;
    __int64 cap;
    __int64 mountedBuf;
};

struct SavedDemolishMgrScope {
    __int64 mgr;
    SavedDemolishViewHeader lists[2];
    std::vector<__int64> scratch[2];
};

struct DemolishWholeMapScopeState {
    int depth = 0;
    CRITICAL_SECTION* rendererCs = nullptr;
    SavedDemolishMgrScope mgrs[kMaxDemolishNetworkMgrs];
    int mgrCount = 0;
};

static thread_local DemolishWholeMapScopeState t_demolishViewScope;

static bool TryAcquireDemolishRendererLockLeaf(CRITICAL_SECTION** outCs)
{
    *outCs = nullptr;
    if (!g_exeBase) return true;
    bool ok = false;
    CRITICAL_SECTION* locked = nullptr;
    DiagLog_BeginSafeSeh();
    __try {
        const __int64 renderer = *reinterpret_cast<const __int64*>(g_exeBase + kDemolishRendererRva);
        if (!renderer) {
            ok = true; // unit tests / headless buffer without a live renderer
        } else if (IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(renderer))) {
            CRITICAL_SECTION* cs = reinterpret_cast<CRITICAL_SECTION*>(renderer + kDemolishRendererCsOff);
            const ULONGLONG deadline = GetTickCount64() + (Determinism_IsActive() ? 500ull : 100ull);
            do {
                if (TryEnterCriticalSection(cs)) {
                    locked = cs;
                    ok = true;
                    break;
                }
                SwitchToThread();
            } while (GetTickCount64() < deadline);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        locked = nullptr;
        ok = false;
    }
    DiagLog_EndSafeSeh();
    *outCs = locked;
    return ok;
}

static bool ReadManagerSegmentsAndViewsLeaf(__int64 mgr,
                                            const __int64** outSegBegin,
                                            size_t* outSegCount,
                                            SavedDemolishViewHeader outHeaders[2])
{
    *outSegBegin = nullptr;
    *outSegCount = 0;
    memset(outHeaders, 0, sizeof(SavedDemolishViewHeader) * 2);
    if (!mgr || !IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(mgr))) return false;

    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        const __int64 wb = *reinterpret_cast<const __int64*>(mgr + MGR_SEGMENTS_BEGIN_OFFSET);
        const __int64 we = *reinterpret_cast<const __int64*>(mgr + MGR_SEGMENTS_END_OFFSET);
        if (we >= wb && ((we - wb) & 7) == 0) {
            const size_t n = static_cast<size_t>((we - wb) >> 3);
            if (n <= 500000u && (n == 0u || IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(wb)))) {
                const int offs[2] = { MGR_VIEWLIST_BEGIN_OFFSET, MGR_VIEWLIST_SECONDARY_BEGIN_OFFSET };
                for (int k = 0; k < 2; ++k) {
                    outHeaders[k].begin = *reinterpret_cast<const __int64*>(mgr + offs[k]);
                    outHeaders[k].end   = *reinterpret_cast<const __int64*>(mgr + offs[k] + 8);
                    outHeaders[k].cap   = *reinterpret_cast<const __int64*>(mgr + offs[k] + 16);
                }
                *outSegBegin = reinterpret_cast<const __int64*>(wb);
                *outSegCount = n;
                ok = true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static bool MountManagerScratchViewsLeaf(__int64 mgr,
                                         __int64* buf0, size_t count, size_t cap0,
                                         __int64* buf1, size_t cap1,
                                         SavedDemolishViewHeader ioHeaders[2])
{
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        __int64* const bufs[2] = { buf0, buf1 };
        const size_t caps[2]   = { cap0, cap1 };
        const int offs[2]      = { MGR_VIEWLIST_BEGIN_OFFSET, MGR_VIEWLIST_SECONDARY_BEGIN_OFFSET };
        for (int k = 0; k < 2; ++k) {
            const __int64 b = reinterpret_cast<__int64>(bufs[k]);
            *reinterpret_cast<__int64*>(mgr + offs[k])      = b;
            *reinterpret_cast<__int64*>(mgr + offs[k] + 8)  = reinterpret_cast<__int64>(bufs[k] + count);
            *reinterpret_cast<__int64*>(mgr + offs[k] + 16) = reinterpret_cast<__int64>(bufs[k] + caps[k]);
            ioHeaders[k].mountedBuf = b;
        }
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static void RestoreManagerViewHeaderLeaf(__int64 mgr, int headerOff,
                                         const SavedDemolishViewHeader& saved,
                                         const __int64* sortedLive, size_t liveCount,
                                         bool scrubDeleted)
{
    DiagLog_BeginSafeSeh();
    __try {
        if (*reinterpret_cast<const __int64*>(mgr + headerOff) == saved.mountedBuf) {
            __int64 restoredEnd = saved.end;
            if (scrubDeleted && saved.begin != 0 && saved.end > saved.begin &&
                ((saved.end - saved.begin) & 7) == 0 &&
                IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(saved.begin))) {
                __int64* arr = reinterpret_cast<__int64*>(saved.begin);
                const size_t oldCount = static_cast<size_t>((saved.end - saved.begin) >> 3);
                if (oldCount <= 500000u) {
                    size_t writeIdx = 0;
                    for (size_t i = 0; i < oldCount; ++i) {
                        if (std::binary_search(sortedLive, sortedLive + liveCount, arr[i])) {
                            if (writeIdx != i) arr[writeIdx] = arr[i];
                            ++writeIdx;
                        }
                    }
                    restoredEnd = reinterpret_cast<__int64>(arr + writeIdx);
                }
            }
            *reinterpret_cast<__int64*>(mgr + headerOff)      = saved.begin;
            *reinterpret_cast<__int64*>(mgr + headerOff + 8)  = restoredEnd;
            *reinterpret_cast<__int64*>(mgr + headerOff + 16) = saved.cap;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

static void CollectWorldNetworkManagers(__int64 worldPtr, __int64 outMgrs[kMaxDemolishNetworkMgrs], int* outCount)
{
    *outCount = 0;
    if (!worldPtr || !IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(worldPtr))) return;
    int offsets[kMaxDemolishNetworkMgrs] = {};
    int offCount = 0;
    for (int c = 0; c < ROAD_SYNC_CATEGORY_COUNT; ++c) {
        const RoadSyncCategoryInfo* info = RoadSync_GetCategoryInfo(c);
        if (info && info->managerOffset > 0) offsets[offCount++] = info->managerOffset;
    }
    offsets[offCount++] = SECOND_RAIL_NETWORK_OFFSET;
    offsets[offCount++] = WORLD_AIRTAXI_MGR_OFFSET;

    for (int i = 0; i < offCount && *outCount < kMaxDemolishNetworkMgrs; ++i) {
        __int64 mgr = 0;
        if (!SafeReadPod(reinterpret_cast<const void*>(worldPtr + offsets[i]), &mgr)) continue;
        if (!mgr || !IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(mgr))) continue;
        bool dup = false;
        for (int j = 0; j < *outCount; ++j) {
            if (outMgrs[j] == mgr) { dup = true; break; }
        }
        if (!dup) outMgrs[(*outCount)++] = mgr;
    }
}

bool DemolishHook_BeginWholeMapViewListScope(__int64 worldPtr)
{
    if (!worldPtr || !IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(worldPtr))) return false;
    DemolishWholeMapScopeState& st = t_demolishViewScope;
    if (st.depth > 0) {
        ++st.depth;
        return true;
    }

    __int64 mgrPtrs[kMaxDemolishNetworkMgrs] = {};
    int foundMgrs = 0;
    CollectWorldNetworkManagers(worldPtr, mgrPtrs, &foundMgrs);
    if (foundMgrs <= 0) return false;

    CRITICAL_SECTION* lockedCs = nullptr;
    if (!TryAcquireDemolishRendererLockLeaf(&lockedCs)) {
        return false; // live renderer busy / timed out: never mutate +0xAA0/+0xAB8 unlocked
    }
    st.rendererCs = lockedCs;
    st.mgrCount = 0;
    for (int i = 0; i < foundMgrs; ++i) {
        const __int64* segBegin = nullptr;
        size_t segCount = 0;
        SavedDemolishViewHeader headers[2] = {};
        if (!ReadManagerSegmentsAndViewsLeaf(mgrPtrs[i], &segBegin, &segCount, headers)) continue;

        SavedDemolishMgrScope& slot = st.mgrs[st.mgrCount];
        slot.mgr = mgrPtrs[i];
        slot.lists[0] = headers[0];
        slot.lists[1] = headers[1];
        slot.scratch[0].assign(segCount + kDemolishViewListSlack, 0);
        slot.scratch[1].assign(segCount + kDemolishViewListSlack, 0);
        if (segCount > 0u) {
            if (!SafeMemcpyPod(slot.scratch[0].data(), segBegin, segCount * sizeof(__int64))) continue;
            memcpy(slot.scratch[1].data(), slot.scratch[0].data(), segCount * sizeof(__int64));
        }
        if (MountManagerScratchViewsLeaf(slot.mgr,
                                         slot.scratch[0].data(), segCount, slot.scratch[0].size(),
                                         slot.scratch[1].data(), slot.scratch[1].size(),
                                         slot.lists)) {
            ++st.mgrCount;
        }
    }

    if (st.mgrCount == 0) {
        if (st.rendererCs) {
            LeaveCriticalSection(st.rendererCs);
            st.rendererCs = nullptr;
        }
        return false;
    }
    st.depth = 1;
    return true;
}

void DemolishHook_EndWholeMapViewListScope()
{
    DemolishWholeMapScopeState& st = t_demolishViewScope;
    if (st.depth <= 0) return;
    if (--st.depth > 0) return;

    std::vector<__int64> sortedLive;
    for (int i = st.mgrCount - 1; i >= 0; --i) {
        SavedDemolishMgrScope& slot = st.mgrs[i];
        const __int64* liveBegin = nullptr;
        size_t liveCount = 0;
        SavedDemolishViewHeader unusedHeaders[2] = {};
        const bool readAfter = ReadManagerSegmentsAndViewsLeaf(slot.mgr, &liveBegin, &liveCount, unusedHeaders);
        bool scrubDeleted = readAfter;
        sortedLive.clear();
        if (scrubDeleted && liveCount > 0u) {
            sortedLive.resize(liveCount);
            if (SafeMemcpyPod(sortedLive.data(), liveBegin, liveCount * sizeof(__int64))) {
                std::sort(sortedLive.begin(), sortedLive.end());
            } else {
                sortedLive.clear();
                scrubDeleted = false;
            }
        }
        RestoreManagerViewHeaderLeaf(slot.mgr, MGR_VIEWLIST_BEGIN_OFFSET, slot.lists[0],
                                     sortedLive.data(), sortedLive.size(), scrubDeleted);
        RestoreManagerViewHeaderLeaf(slot.mgr, MGR_VIEWLIST_SECONDARY_BEGIN_OFFSET, slot.lists[1],
                                     sortedLive.data(), sortedLive.size(), scrubDeleted);
        slot.scratch[0].clear();
        slot.scratch[1].clear();
        slot.mgr = 0;
    }
    st.mgrCount = 0;
    if (st.rendererCs) {
        LeaveCriticalSection(st.rendererCs);
        st.rendererCs = nullptr;
    }
}

struct ScopedDemolishWholeMapViewLists {
    bool active;
    explicit ScopedDemolishWholeMapViewLists(__int64 worldPtr, bool enable)
        : active(enable && DemolishHook_BeginWholeMapViewListScope(worldPtr))
    {
    }
    ~ScopedDemolishWholeMapViewLists()
    {
        if (active) DemolishHook_EndWholeMapViewListScope();
    }
    ScopedDemolishWholeMapViewLists(const ScopedDemolishWholeMapViewLists&) = delete;
    ScopedDemolishWholeMapViewLists& operator=(const ScopedDemolishWholeMapViewLists&) = delete;
};

static bool ReadBuildingCitizenVecRange(const BYTE* bld, unsigned vecOff, uintptr_t* outBegin, uintptr_t* outEnd)
{
    uintptr_t begin = 0, end = 0;
    if (!SafeReadPod(bld + vecOff, &begin) || !SafeReadPod(bld + vecOff + 8u, &end)) return false;
    if (!begin || end <= begin || ((end - begin) % sizeof(uintptr_t)) != 0) return false;
    const size_t count = static_cast<size_t>((end - begin) / sizeof(uintptr_t));
    if (count == 0 || count > 65536u) return false;
    if (!IsPointerLikeX64(static_cast<uint64_t>(begin)) ||
        !IsPointerLikeX64(static_cast<uint64_t>(end - sizeof(uintptr_t)))) {
        return false;
    }
    *outBegin = begin;
    *outEnd = end;
    return true;
}

static bool BuildingHasAnyLinkedCitizens(const BYTE* bld)
{
    static const unsigned kVecOffs[5] = {
        BLD_WORKERS_OFFSET, BLD_VISITORS_OFFSET, BLD_STUDENTS_OFFSET,
        BLD_PASSENGERS_OFFSET, BLD_RESIDENTS_OFFSET
    };
    for (unsigned off : kVecOffs) {
        uintptr_t b = 0, e = 0;
        if (ReadBuildingCitizenVecRange(bld, off, &b, &e)) return true;
    }
    return false;
}

struct SeenCitizenSet {
    std::vector<BYTE*> slots;
    size_t count = 0;

    static size_t HashPtr(const BYTE* p, size_t mask)
    {
        return (static_cast<size_t>(reinterpret_cast<uintptr_t>(p) >> 4) * 11400714819323198485ull) & mask;
    }

    void InsertDirect(std::vector<BYTE*>& tbl, BYTE* ptr) const
    {
        const size_t cap = tbl.size();
        const size_t mask = cap - 1u;
        const size_t base = HashPtr(ptr, mask);
        for (size_t step = 0; step < cap; ++step) {
            const size_t idx = (base + step) & mask;
            if (!tbl[idx]) {
                tbl[idx] = ptr;
                return;
            }
        }
    }

    void PromoteOrGrow(const std::vector<BYTE*>& existing)
    {
        if (slots.empty()) {
            slots.assign(64u, nullptr);
            for (BYTE* ptr : existing) {
                InsertDirect(slots, ptr);
                ++count;
            }
            return;
        }
        if ((count + 1u) * 2u < slots.size()) return;
        std::vector<BYTE*> next(slots.size() * 2u, nullptr);
        for (BYTE* ptr : slots) {
            if (ptr) InsertDirect(next, ptr);
        }
        slots.swap(next);
    }

    bool TryInsert(BYTE* cit, const std::vector<BYTE*>& outCits)
    {
        if (slots.empty()) {
            for (BYTE* existing : outCits) {
                if (existing == cit) return false;
            }
            if (outCits.size() < 16u) return true;
        }
        PromoteOrGrow(outCits);
        const size_t cap = slots.size();
        const size_t mask = cap - 1u;
        const size_t base = HashPtr(cit, mask);
        for (size_t step = 0; step < cap; ++step) {
            const size_t idx = (base + step) & mask;
            BYTE* cur = slots[idx];
            if (cur == cit) return false;
            if (!cur) {
                slots[idx] = cit;
                ++count;
                return true;
            }
        }
        return false;
    }
};

static void CollectRemainingBuildingCitizens(const BYTE* bld, std::vector<BYTE*>& outCits)
{
    outCits.clear();
    static const unsigned kVecOffs[5] = {
        BLD_WORKERS_OFFSET, BLD_VISITORS_OFFSET, BLD_STUDENTS_OFFSET,
        BLD_PASSENGERS_OFFSET, BLD_RESIDENTS_OFFSET
    };
    SeenCitizenSet seen;
    for (unsigned off : kVecOffs) {
        uintptr_t begin = 0, end = 0;
        if (!ReadBuildingCitizenVecRange(bld, off, &begin, &end)) continue;
        size_t count = (size_t)((end - begin) / sizeof(uintptr_t));
        if (count > 65536u) count = 65536u;
        for (size_t i = 0; i < count; ++i) {
            uintptr_t citAddr = 0;
            if (!SafeReadPod((const void*)(begin + i * sizeof(uintptr_t)), &citAddr)) break;
            if (!citAddr || !IsPointerLikeX64((uint64_t)citAddr)) continue;
            BYTE* cit = (BYTE*)citAddr;
            uintptr_t citProbe = 0;
            if (!SafeReadPod(cit, &citProbe) || !SafeReadPod(cit + CIT_DEST_BLD_OFFSET, &citProbe)) continue;
            if (seen.TryInsert(cit, outCits)) outCits.push_back(cit);
        }
    }
}

static int ClearStaleCitizenBackRefs(BYTE* cit, const BYTE* bld)
{
    static const unsigned kBackRefOffs[6] = {
        CIT_HOME_BUILDING_OFFSET, CIT_CUR_BLD_OFFSET, CIT_WORK_BLD_OFFSET,
        CIT_SERVICE_BLD1_OFFSET, CIT_SERVICE_BLD2_OFFSET, CIT_DEST_BLD_OFFSET
    };
    const uintptr_t bldVal = (uintptr_t)bld;
    const uintptr_t zero = 0;
    int cleared = 0;
    for (unsigned off : kBackRefOffs) {
        uintptr_t cur = 0;
        if (SafeReadPod(cit + off, &cur) && cur == bldVal) {
            if (SafeWritePod(cit + off, zero)) {
                ++cleared;
            }
        }
    }
    return cleared;
}

static int FindBuildingIndexInSliceBatchPod(uintptr_t begin, size_t count, const BYTE* bld)
{
    int found = -1;
    DiagLog_BeginSafeSeh();
    __try {
        const uintptr_t target = reinterpret_cast<uintptr_t>(bld);
        const uintptr_t* arr = reinterpret_cast<const uintptr_t*>(begin);
        for (size_t i = 0; i < count; ++i) {
            if (arr[i] == target) {
                found = static_cast<int>(i);
                break;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
        found = -1;
    }
    DiagLog_EndSafeSeh();
    return found;
}

static int FindBuildingIndexInWorld(const BYTE* bld)
{
    if (!g_exeBase || !bld) return -1;
    static const unsigned int kBeginRvas[2] = { VEC_BUILDINGS_BEGIN_RVA, VEC_CONSTRUCTIONS_BEGIN_RVA };
    static const unsigned int kEndRvas[2]   = { VEC_BUILDINGS_END_RVA,   VEC_CONSTRUCTIONS_END_RVA };
    for (int v = 0; v < 2; ++v) {
        uintptr_t begin = 0, end = 0;
        if (!SafeReadPod(g_exeBase + kBeginRvas[v], &begin) ||
            !SafeReadPod(g_exeBase + kEndRvas[v], &end)) {
            continue;
        }
        if (!begin || end <= begin || !IsPointerLikeX64((uint64_t)begin) || ((end - begin) % sizeof(uintptr_t)) != 0) {
            continue;
        }
        size_t count = static_cast<size_t>((end - begin) / sizeof(uintptr_t));
        if (count > 262144u) count = 262144u;
        const int idx = FindBuildingIndexInSliceBatchPod(begin, count, bld);
        if (idx >= 0) return idx;
    }
    return -1;
}

static void SafeReadBuildingIdAndCat(const BYTE* bld, int* outId, int* outCat)
{
    *outId = -1;
    *outCat = -1;
    if (!bld) return;
    (void)SafeReadPod(bld, outId);
    uintptr_t typePtr = 0;
    if (SafeReadPod(bld + OBJ_TYPE_OFFSET, &typePtr) && typePtr && IsPointerLikeX64((uint64_t)typePtr)) {
        (void)SafeReadPod(reinterpret_cast<const void*>(typePtr + TYPE_CATEGORY_OFFSET), outCat);
    }
}

static bool SafeCallUnlinkBldCitizensPod(void* world, BYTE* bld)
{
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        ((UnlinkBldCitizensFn)(g_exeBase + RVA_UNLINK_BLD_CITIZENS))(world, bld);
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static bool SafeCallForceLeaveBldPod(void* world, BYTE* cit)
{
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        ((CitLeaveBldFn)(g_exeBase + RVA_FOREIGN_LABOR_STEP))(world, cit, 0, 1, 0);
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

// Before 0x17D500 (~BUILDING) frees the building's 5 citizen vectors and 0x17D4BA frees
// the 0x1420-byte BUILDING, ensure no live citizen retains a dangling back-pointer to `bld`
// (caused when DestroyBuilding 0x17D0DE skips 0x179D70 on unbuilt sites or when 0x17FE30
// calls 0x871F40(..., r9b=0) and [cit+0x660]!=0 early-returns). Prevents UAF at 0x864933.
static void ScrubBuildingCitizensBeforeDtor(void* world, BYTE* bld)
{
    if (!world || !bld || !g_exeBase || !BuildingHasAnyLinkedCitizens(bld)) return;
    std::vector<BYTE*> beforeCits;
    CollectRemainingBuildingCitizens(bld, beforeCits);
    (void)SafeCallUnlinkBldCitizensPod(world, bld);
    std::vector<BYTE*> remaining;
    CollectRemainingBuildingCitizens(bld, remaining);
    const size_t via17FE30 = (beforeCits.size() > remaining.size()) ? (beforeCits.size() - remaining.size()) : 0u;
    int scrubbedRefs = 0;
    for (BYTE* cit : remaining) {
        uintptr_t probe = 0;
        if (!SafeReadPod(cit, &probe) || !SafeReadPod(cit + CIT_DEST_BLD_OFFSET, &probe)) continue;
        (void)SafeCallForceLeaveBldPod(world, cit);
        scrubbedRefs += ClearStaleCitizenBackRefs(cit, bld);
    }
    const size_t totalCaught = via17FE30 + remaining.size();
    if (totalCaught > 0u) {
        InterlockedAdd64(&g_scrubbedCits, static_cast<LONG64>(totalCaught));
        int bldId = -1;
        int cat = -1;
        SafeReadBuildingIdAndCat(bld, &bldId, &cat);
        const int bldIdx = FindBuildingIndexInWorld(bld);
        Logf("republicmp  [DEMOLISH] dtor_scrub bldIdx=%d bldId=%d cat=%d via17FE30=%zu forcedPending=%zu scrubbedRefs=%d",
             bldIdx, bldId, cat, via17FE30, remaining.size(), scrubbedRefs);
    }
}

// Removes `bld` from peer `[site + 0xDA8]` and `[child + 0xF90]/[child + 0xFA8]`
// vectors before ~BUILDING frees `bld` (prevents dangling BUILDING* UAF at 0x1B8320).
static size_t ScrubPeerVectorLinksForDtor(BYTE* bld, unsigned localVecOff,
                                          unsigned peerVecOff, unsigned peerAux4VecOff)
{
    uintptr_t begin = 0, end = 0;
    if (!ReadBuildingCitizenVecRange(bld, localVecOff, &begin, &end)) return 0;
    size_t count = static_cast<size_t>((end - begin) / sizeof(uintptr_t));
    if (count > 65536u) count = 65536u;

    size_t scrubbed = 0;
    const uintptr_t bldAddr = reinterpret_cast<uintptr_t>(bld);
    for (size_t i = 0; i < count; ++i) {
        uintptr_t peerAddr = 0;
        if (!SafeReadPod(reinterpret_cast<const void*>(begin + i * sizeof(uintptr_t)), &peerAddr)) break;
        if (!peerAddr || peerAddr == bldAddr || !IsPointerLikeX64(static_cast<uint64_t>(peerAddr))) continue;
        BYTE* peer = reinterpret_cast<BYTE*>(peerAddr);
        void* aux = peerAux4VecOff ? reinterpret_cast<void*>(peer + peerAux4VecOff) : nullptr;
        scrubbed += SafeErasePtrFromVector(peer + peerVecOff, bldAddr, 65536u, aux);
    }
    return scrubbed;
}

static void ScrubBuildingSiteOfficeLinksBeforeDtor(BYTE* bld)
{
    if (!bld || !IsPointerLikeX64(reinterpret_cast<uint64_t>(bld))) return;
    const size_t removedFromSites = ScrubPeerVectorLinksForDtor(
        bld, BLD_ASSIGNED_SITES_BEGIN_OFF, BLD_SITE_OFFICES_BEGIN_OFF, 0u);
    const size_t removedFromOffices = ScrubPeerVectorLinksForDtor(
        bld, BLD_SITE_OFFICES_BEGIN_OFF, BLD_ASSIGNED_SITES_BEGIN_OFF, BLD_ASSIGNED_DISTS_BEGIN_OFF);
    const size_t total = removedFromSites + removedFromOffices;
    if (total > 0u) {
        InterlockedAdd64(&g_scrubbedSiteLinks, static_cast<LONG64>(total));
        Logf("republicmp  [DEMOLISH] site_link_scrub bld=%p removedFromSites=%zu removedFromOffices=%zu",
             bld, removedFromSites, removedFromOffices);
    }
}

static size_t PruneVectorAgainstLiveSet(BYTE* owner, unsigned vecOff, unsigned aux4VecOff,
                                        const std::vector<uintptr_t>& liveSorted)
{
    uintptr_t begin = 0, end = 0;
    if (!ReadBuildingCitizenVecRange(owner, vecOff, &begin, &end)) return 0;
    size_t count = static_cast<size_t>((end - begin) / sizeof(uintptr_t));
    if (count > 65536u) count = 65536u;

    std::vector<uintptr_t> stale;
    for (size_t i = 0; i < count; ++i) {
        uintptr_t target = 0;
        if (!SafeReadPod(reinterpret_cast<const void*>(begin + i * sizeof(uintptr_t)), &target)) break;
        if (!std::binary_search(liveSorted.begin(), liveSorted.end(), target)) {
            if (std::find(stale.begin(), stale.end(), target) == stale.end()) {
                stale.push_back(target);
            }
        }
    }
    size_t pruned = 0;
    void* aux = aux4VecOff ? reinterpret_cast<void*>(owner + aux4VecOff) : nullptr;
    for (uintptr_t badPtr : stale) {
        pruned += SafeErasePtrFromVector(owner + vecOff, badPtr, 65536u, aux);
    }
    return pruned;
}

size_t DemolishHook_PruneStaleSiteOfficeLinks(unsigned char* exeBase)
{
    unsigned char* base = exeBase ? exeBase : g_exeBase;
    if (!base || !SafeIsWorldLoaded(base)) return 0;

    static const unsigned int kBeginRvas[2] = { VEC_BUILDINGS_BEGIN_RVA, VEC_CONSTRUCTIONS_BEGIN_RVA };
    static const unsigned int kEndRvas[2]   = { VEC_BUILDINGS_END_RVA,   VEC_CONSTRUCTIONS_END_RVA };
    std::vector<uintptr_t> liveBlds;
    for (int v = 0; v < 2; ++v) {
        uintptr_t begin = 0, end = 0;
        if (!SafeReadPod(base + kBeginRvas[v], &begin) || !SafeReadPod(base + kEndRvas[v], &end)) continue;
        if (!begin || end <= begin || ((end - begin) % sizeof(uintptr_t)) != 0 ||
            !IsPointerLikeX64(static_cast<uint64_t>(begin))) {
            continue;
        }
        size_t count = static_cast<size_t>((end - begin) / sizeof(uintptr_t));
        if (count > 262144u) count = 262144u;
        for (size_t i = 0; i < count; ++i) {
            uintptr_t bAddr = 0;
            if (!SafeReadPod(reinterpret_cast<const void*>(begin + i * sizeof(uintptr_t)), &bAddr)) break;
            if (bAddr && IsPointerLikeX64(static_cast<uint64_t>(bAddr))) {
                liveBlds.push_back(bAddr);
            }
        }
    }
    if (liveBlds.empty()) return 0;
    std::sort(liveBlds.begin(), liveBlds.end());
    liveBlds.erase(std::unique(liveBlds.begin(), liveBlds.end()), liveBlds.end());

    size_t totalPruned = 0;
    for (uintptr_t bAddr : liveBlds) {
        BYTE* b = reinterpret_cast<BYTE*>(bAddr);
        totalPruned += PruneVectorAgainstLiveSet(b, BLD_SITE_OFFICES_BEGIN_OFF, 0u, liveBlds);
        totalPruned += PruneVectorAgainstLiveSet(b, BLD_ASSIGNED_SITES_BEGIN_OFF, BLD_ASSIGNED_DISTS_BEGIN_OFF, liveBlds);
    }
    if (totalPruned > 0u) {
        Logf("republicmp  [DEMOLISH] load_prune_site_links pruned=%zu across %zu buildings",
             totalPruned, liveBlds.size());
    }
    return totalPruned;
}

static thread_local bool t_scrubbingBld = false;

static void HookedBuildingDtor(BYTE* bld)
{
    if (bld) {
        Commands_NotifyBuildingDestroyed(reinterpret_cast<uintptr_t>(bld));
    }
    if (!t_scrubbingBld && bld && g_exeBase &&
        SafeIsWorldLoaded(g_exeBase) && !SaveSync_IsWorldLoadInProgress() &&
        !SaveSync_IsShuttingDown()) {
        struct ScopedScrubGuard {
            bool& flag;
            explicit ScopedScrubGuard(bool& f) : flag(f) { flag = true; }
            ~ScopedScrubGuard() { flag = false; }
            ScopedScrubGuard(const ScopedScrubGuard&) = delete;
            ScopedScrubGuard& operator=(const ScopedScrubGuard&) = delete;
        } scrubGuard(t_scrubbingBld);
        if (t_destroyingWorld && t_destroyingBld == bld &&
            t_destroyingWorld == (void*)(g_exeBase + WORLD_RVA)) {
            ScrubBuildingCitizensBeforeDtor(t_destroyingWorld, bld);
        }
        ScrubBuildingSiteOfficeLinksBeforeDtor(bld);
    }
    if (o_buildingDtor) o_buildingDtor(bld);
}

static void HookedDestroyBuilding(void* world, BYTE* bld, unsigned char flag)
{
    if (bld) {
        Commands_NotifyBuildingDestroyed(reinterpret_cast<uintptr_t>(bld));
    }
    const bool sessionOrTestActive =
        t_inDestroyBuildingTest ||
        ((SaveSync_GetState() != SESSION_IDLE || Determinism_SessionRunning() || IsDualTestbed()) &&
         !SaveSync_IsWorldLoadInProgress() && !SaveSync_IsShuttingDown());
    const bool worldMatchesGlobal =
        t_inDestroyBuildingTest ||
        (g_exeBase != nullptr &&
         reinterpret_cast<uintptr_t>(world) == reinterpret_cast<uintptr_t>(g_exeBase + WORLD_THIS_RVA));
    ScopedDemolishWholeMapViewLists wholeViewScope(
        reinterpret_cast<__int64>(world), sessionOrTestActive && worldMatchesGlobal);
    struct ScopedDestroyCtx {
        void* prevWorld;
        BYTE* prevBld;
        ScopedDestroyCtx(void* w, BYTE* b) : prevWorld(t_destroyingWorld), prevBld(t_destroyingBld)
        {
            t_destroyingWorld = w;
            t_destroyingBld = b;
        }
        ~ScopedDestroyCtx()
        {
            t_destroyingWorld = prevWorld;
            t_destroyingBld = prevBld;
        }
    } ctx(world, bld);
    if (o_destroyBuilding) o_destroyBuilding(world, bld, flag);
}

void DemolishHook_InvokeDestroyBuildingForTest(void* world, unsigned char* bld,
                                               void (*mockDestroy)(void*, unsigned char*, unsigned char))
{
    DestroyBuildingFn prev = o_destroyBuilding;
    const bool prevTestFlag = t_inDestroyBuildingTest;
    o_destroyBuilding = reinterpret_cast<DestroyBuildingFn>(mockDestroy);
    t_inDestroyBuildingTest = true;
    HookedDestroyBuilding(world, bld, 1);
    t_inDestroyBuildingTest = prevTestFlag;
    o_destroyBuilding = prev;
}

void DemolishHook_InvokeBuildingDtorForTest(unsigned char* bld, void (*mockDtor)(unsigned char*))
{
    BuildingDtorFn prev = o_buildingDtor;
    o_buildingDtor = reinterpret_cast<BuildingDtorFn>(mockDtor);
    HookedBuildingDtor(bld);
    o_buildingDtor = prev;
}

bool InstallDemolishHook()
{
    static const BYTE kDestroyBuildingExpect[15] = {
        0x48, 0x8B, 0xC4, 0x44, 0x88, 0x40, 0x18, 0x48, 0x89, 0x48, 0x08, 0x55, 0x53, 0x56, 0x57
    };
    static const BYTE kBuildingDtorExpect[15] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20
    };
    bool okDemolish = InstallInlineHook(g_exeBase + HOOK_DEMOLISH_RVA, (void*)HookedDemolish,
                                        (void**)&g_origDemolish, kDemolishExpect, sizeof(kDemolishExpect),
                                        "republicmp demolish");
    bool okDestroyBld = InstallInlineHook(g_exeBase + RVA_DESTROY_BUILDING, (void*)&HookedDestroyBuilding,
                                          (void**)&o_destroyBuilding, kDestroyBuildingExpect,
                                          sizeof(kDestroyBuildingExpect), "republicmp destroy building");
    bool okBldDtor = InstallInlineHook(g_exeBase + RVA_BUILDING_DTOR, (void*)&HookedBuildingDtor,
                                       (void**)&o_buildingDtor, kBuildingDtorExpect,
                                       sizeof(kBuildingDtorExpect), "republicmp building dtor");
    return okDemolish && okDestroyBld && okBldDtor;
}

void DemolishHook_Tick()
{
    for (int k = 0; k < g_captureCount; k++) {
        const DemolishCapture& c = g_captures[k];
        Logf("republicmp  DEMOLISH: local demolition at (%.2f,%.2f,%.2f) category=%d caller=0x%llX "
             "args=[%llx,%llx,%llx,%llx,%llx] eb1=%u shift=%u ctrl=%u - sending",
             c.msg.x, c.msg.y, c.msg.z, c.msg.demolishCategory, c.callerRva,
             c.msg.demolishArgs[0] & 0xff, c.msg.demolishArgs[1] & 0xff, c.msg.demolishArgs[2] & 0xff,
             c.msg.demolishArgs[3] & 0xff, c.msg.demolishArgs[4] & 0xff,
             c.msg.demolishEb1, c.msg.demolishShift, c.msg.demolishCtrl);
        BuildSync_SendDemolish(c.msg);
    }
    g_captureCount = 0;
}

static void AssignDemolishOfficeIfRequested(__int64 thisPtr, __int64 building, const BuildSyncMsg& msg)
{
    if (!msg.assignFromTool || *(unsigned char*)(building + BLD_IS_DEMOLITION_SITE_OFFSET) == 0)
        return;
    U64 office = Ref_BuildingAt(msg.assignOffice);
    if (!office) return;
    typedef void (*AssignOfficeFn)(__int64 world, __int64 office, __int64 target,
                                   float dist, unsigned char p5, unsigned char isDemolishOffice);
    ((AssignOfficeFn)(g_exeBase + 0x17A5E0))(thisPtr, (__int64)office, building,
                                             msg.assignDist, 0, msg.assignIsDemolishOffice);
    if (msg.assignPriority) {
        typedef void (*SetPriorityFn)(__int64 world, __int64 target, unsigned char prio);
        ((SetPriorityFn)(g_exeBase + 0x1B91B0))(thisPtr, building, 1);
    }
}

bool DemolishHook_CallOriginal(__int64 thisPtr, __int64 building, const BuildSyncMsg& msg)
{
    DemolishFn fn = g_origDemolish ? g_origDemolish : (DemolishFn)(g_exeBase + HOOK_DEMOLISH_RVA);
    const bool viewScoped = DemolishHook_BeginWholeMapViewListScope(thisPtr);
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        __try {
            const bool alreadyDemolishing = (*(unsigned char*)(building + BLD_IS_DEMOLITION_SITE_OFFSET) != 0);
            if (alreadyDemolishing) {
                if (msg.assignFromTool && IsInBuildingsVector(building)) {
                    AssignDemolishOfficeIfRequested(thisPtr, building, msg);
                }
                ok = true;
            } else {
                BuildMode savedMode = BuildMode_Read();
                BuildMode applyMode = msg.mode;
                if (msg.assignFromTool) {
                    applyMode.rub = 0;
                    applyMode.usd = 0;
                }
                BuildMode_Write(applyMode);
                *(unsigned char*)(building + OBJ_DEMOLISH_FLAG_OFFSET) = msg.demolishEb1;

                InterlockedIncrement(&g_depth);
                __try {
                    fn(thisPtr, building, msg.demolishArgs[0], msg.demolishArgs[1], msg.demolishArgs[2],
                       msg.demolishArgs[3], msg.demolishArgs[4]);
                } __finally {
                    InterlockedDecrement(&g_depth);
                    BuildMode_Write(savedMode);
                }

                if (IsInBuildingsVector(building)) {
                    if (msg.demolishEb1 != 0) {
                        *(int*)(building + 0x630) = msg.sliderValue;
                    }
                    if (msg.fromDialog424 && *(int*)(thisPtr + 0x5E0) > 1) {
                        if (msg.autoSearchOffices == 0)
                            *(unsigned char*)(building + 0x879) = 0;
                        int maxW = *(int*)(building + 0x62C);
                        *(int*)(building + 0x630) = (msg.sliderValue < maxW) ? msg.sliderValue : maxW;
                    }
                    AssignDemolishOfficeIfRequested(thisPtr, building, msg);
                }
                ok = true;
            }
        } __finally {
            if (viewScoped) DemolishHook_EndWholeMapViewListScope();
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Logf("republicmp  DEMOLISH: <exception replaying demolition>");
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}
