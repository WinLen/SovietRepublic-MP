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
#include "../../ui/native_menu.h"
#include "../../ui/sync_block.h"
#include "../../ui/lang.h"
#include <intrin.h>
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

void DemolishHook_Bind(const TsmHost* host)
{
    TsmBind(host);
}

bool DemolishHook_InDemolish()
{
    return g_depth > 0;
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

bool InstallDemolishHook()
{
    return InstallInlineHook(g_exeBase + HOOK_DEMOLISH_RVA, (void*)HookedDemolish,
                             (void**)&g_origDemolish, kDemolishExpect, sizeof(kDemolishExpect),
                             "republicmp demolish");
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
    __try {
        const bool alreadyDemolishing = (*(unsigned char*)(building + BLD_IS_DEMOLITION_SITE_OFFSET) != 0);
        if (alreadyDemolishing) {
            if (msg.assignFromTool && IsInBuildingsVector(building)) {
                AssignDemolishOfficeIfRequested(thisPtr, building, msg);
            }
            return true;
        }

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
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Logf("republicmp  DEMOLISH: <exception replaying demolition>");
        return false;
    }
}
