// SPDX-License-Identifier: GPL-3.0-only
// See placement_collision.h.
#include "placement_collision.h"
#include "build_sync.h"
#include "../../core/engine_rva.h"
#include "../../determinism/determinism.h"
#include "../../session/save_sync.h"
#include "../networks/road_sync.h"
#include <intrin.h>
#pragma intrinsic(_ReturnAddress)

// 0x590250: mov rax,rsp / movss [rax+20h],xmm3 / mov [rax+10h],rdx / mov [rax+8],rcx -
// 16 bytes (the loader's jump needs 14), none RIP-relative.
static const unsigned char kQueryExpect[16] = {
    0x48, 0x8B, 0xC4, 0xF3, 0x0F, 0x11, 0x58, 0x20, 0x48, 0x89, 0x50, 0x10, 0x48, 0x89, 0x48, 0x08
};

// 0x58FF30 (FN_NET_COLLISION_A_RVA): push rbx / push rsi / push r14 / sub rsp,70h / mov rax,[rcx+0B08h]
static const unsigned char kCollisionAExpect[16] = {
    0x40, 0x53, 0x56, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x70, 0x48, 0x8B, 0x81, 0x08, 0x0B, 0x00, 0x00
};

// 0x58F870 (FN_NET_COLLISION_POWER_RVA): mov rax,rsp / push rbp / push r12..r15 / lea rbp,[rax-57h]
static const unsigned char kCollisionPowerExpect[16] = {
    0x48, 0x8B, 0xC4, 0x55, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x68, 0xA9
};

// Return addresses (RVA) of UniversalPlacement's 22 network collision calls (CALL + 5):
// 19 x 0x590250 + 1 x 0x58FF30 (0x2E617E) + 2 x 0x58F870 (0x2E698C, 0x2E69F2).
static const unsigned int kToolReturnRvas[22] = {
    0x2e617e, 0x2e629c, 0x2e6376, 0x2e6446, 0x2e6516, 0x2e65e6, 0x2e66b6, 0x2e6786, 0x2e6856, 0x2e6926,
    0x2e698c, 0x2e69f2, 0x2e6ac2, 0x2e6c34, 0x2e6ec1, 0x2e6f91, 0x2e7061, 0x2e7131, 0x2e7201, 0x2e72d1,
    0x2e73a1, 0x2e7471
};

// network, position, two floats in xmm2/xmm3, sixteen stack slots forwarded
// bit for bit (argument 10 is the sixth of them).
typedef bool (*QueryFn)(__int64 network, __int64 position, float a3, float a4,
                        __int64 a5, __int64 a6, __int64 a7, __int64 a8, __int64 a9, __int64 a10,
                        __int64 a11, __int64 a12, __int64 a13, __int64 a14, __int64 a15, __int64 a16,
                        __int64 a17, __int64 a18, __int64 a19, __int64 a20);
typedef bool (__fastcall* CollisionAFn)(__int64 network, __int64 aabb, __int64 transform,
                                        unsigned char a4, unsigned char a5);
typedef bool (__fastcall* CollisionPowerFn)(__int64 network, __int64 position, float a3, float a4,
                                            unsigned char useViewList);

static QueryFn g_origQuery = nullptr;
static CollisionAFn g_origCollisionA = nullptr;
static CollisionPowerFn g_origCollisionPower = nullptr;

void PlacementCollision_Bind(const TsmHost* host)
{
    TsmBind(host);
}

static bool IsPlacementCollisionSessionActive()
{
    return SaveSync_GetState() != SESSION_IDLE ||
           Determinism_SessionRunning() ||
           SaveSync_IsDualTestbed();
}

static bool IsToolCall(void* ret)
{
    unsigned long long rva = (unsigned long long)((BYTE*)ret - g_exeBase);
    for (size_t i = 0; i < sizeof(kToolReturnRvas) / sizeof(kToolReturnRvas[0]); i++)
        if (rva == kToolReturnRvas[i]) return true;
    return false;
}

static bool ShouldSuppressShortlist(void* ret, bool buildApplying, bool roadApplying, bool sessionActive)
{
    return buildApplying || roadApplying || (sessionActive && IsToolCall(ret));
}

bool PlacementCollision_IsSessionActiveForTest()
{
    return IsPlacementCollisionSessionActive();
}

bool PlacementCollision_ShouldSuppressShortlistExForTest(void* ret, bool buildApplying,
                                                         bool roadApplying, bool sessionActive)
{
    return ShouldSuppressShortlist(ret, buildApplying, roadApplying, sessionActive);
}

bool PlacementCollision_ShouldSuppressShortlistForTest(void* ret, bool buildApplying, bool roadApplying)
{
    return ShouldSuppressShortlist(ret, buildApplying, roadApplying, true);
}

// Temporarily replaces [network + 0xB00..0xB08] either with an empty range
// (useWhole == false, for 0x590250 & 0x58F870 which fall back to +0x2B0 when
// shortlist is empty and useViewList == 0) or with [network + 0x2B0..0x2B8]
// (useWhole == true, for 0x58FF30 which reads exclusively from +0xB00..0xB08).
static bool SwapShortlistRange(__int64 network, bool useWhole,
                               __int64* savedBegin, __int64* savedEnd,
                               __int64* appliedBegin, __int64* appliedEnd)
{
    __try {
        __int64 sb = *(__int64*)(network + NET_SHORTLIST_BEGIN_OFFSET);
        __int64 se = *(__int64*)(network + NET_SHORTLIST_END_OFFSET);
        if (se < sb || ((se - sb) & 7)) return false;
        __int64 nb = sb;
        __int64 ne = sb;
        if (useWhole) {
            nb = *(__int64*)(network + MGR_SEGMENTS_BEGIN_OFFSET);
            ne = *(__int64*)(network + MGR_SEGMENTS_END_OFFSET);
            if (ne < nb || ((ne - nb) & 7)) return false;
        }
        *savedBegin = sb;
        *savedEnd = se;
        *appliedBegin = nb;
        *appliedEnd = ne;
        *(__int64*)(network + NET_SHORTLIST_BEGIN_OFFSET) = nb;
        *(__int64*)(network + NET_SHORTLIST_END_OFFSET) = ne;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Restores the original shortlist bounds unless the engine replaced them meanwhile.
static void RestoreShortlistRange(__int64 network, __int64 savedBegin, __int64 savedEnd,
                                  __int64 appliedBegin, __int64 appliedEnd)
{
    __try {
        if (*(__int64*)(network + NET_SHORTLIST_BEGIN_OFFSET) == appliedBegin &&
            *(__int64*)(network + NET_SHORTLIST_END_OFFSET) == appliedEnd) {
            *(__int64*)(network + NET_SHORTLIST_BEGIN_OFFSET) = savedBegin;
            *(__int64*)(network + NET_SHORTLIST_END_OFFSET) = savedEnd;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

static bool HookedQuery(__int64 network, __int64 position, float a3, float a4,
                        __int64 a5, __int64 a6, __int64 a7, __int64 a8, __int64 a9, __int64 a10,
                        __int64 a11, __int64 a12, __int64 a13, __int64 a14, __int64 a15, __int64 a16,
                        __int64 a17, __int64 a18, __int64 a19, __int64 a20)
{
    __int64 sb = 0, se = 0, ab = 0, ae = 0;
    const bool suppress = ShouldSuppressShortlist(
        _ReturnAddress(), BuildSync_IsApplyingRemote(), RoadSync_IsApplyingSegment(),
        IsPlacementCollisionSessionActive());
    if (!network || !suppress || !SwapShortlistRange(network, false, &sb, &se, &ab, &ae))
        return g_origQuery(network, position, a3, a4, a5, a6, a7, a8, a9, a10,
                           a11, a12, a13, a14, a15, a16, a17, a18, a19, a20);

    bool result = false;
    __try {
        result = g_origQuery(network, position, a3, a4, a5, a6, a7, a8, a9, 0, // the whole network, not the view
                             a11, a12, a13, a14, a15, a16, a17, a18, a19, a20);
    } __finally {
        RestoreShortlistRange(network, sb, se, ab, ae);
    }
    return result;
}

static bool RunCollisionAWithWholeNetwork(CollisionAFn fn, __int64 network, __int64 aabb,
                                          __int64 transform, unsigned char a4, unsigned char a5,
                                          bool normalize)
{
    __int64 sb = 0, se = 0, ab = 0, ae = 0;
    if (!network || !normalize || !SwapShortlistRange(network, true, &sb, &se, &ab, &ae)) {
        return fn(network, aabb, transform, a4, a5);
    }
    bool result = false;
    __try {
        result = fn(network, aabb, transform, a4, a5);
    } __finally {
        RestoreShortlistRange(network, sb, se, ab, ae);
    }
    return result;
}

static bool HookedCollisionA(__int64 network, __int64 aabb, __int64 transform,
                             unsigned char a4, unsigned char a5)
{
    const bool normalize = ShouldSuppressShortlist(
        _ReturnAddress(), BuildSync_IsApplyingRemote(), RoadSync_IsApplyingSegment(),
        IsPlacementCollisionSessionActive());
    return RunCollisionAWithWholeNetwork(g_origCollisionA, network, aabb, transform, a4, a5, normalize);
}

static bool RunCollisionPowerWithWholeNetwork(CollisionPowerFn fn, __int64 network, __int64 position,
                                              float a3, float a4, unsigned char useViewList,
                                              bool normalize)
{
    __int64 sb = 0, se = 0, ab = 0, ae = 0;
    if (!network || !normalize || !SwapShortlistRange(network, false, &sb, &se, &ab, &ae)) {
        return fn(network, position, a3, a4, useViewList);
    }
    bool result = false;
    __try {
        result = fn(network, position, a3, a4, 0); // whole power network (+0x2B0), not +0xAA0
    } __finally {
        RestoreShortlistRange(network, sb, se, ab, ae);
    }
    return result;
}

static bool HookedCollisionPower(__int64 network, __int64 position, float a3, float a4,
                                 unsigned char useViewList)
{
    const bool normalize = ShouldSuppressShortlist(
        _ReturnAddress(), BuildSync_IsApplyingRemote(), RoadSync_IsApplyingSegment(),
        IsPlacementCollisionSessionActive());
    return RunCollisionPowerWithWholeNetwork(g_origCollisionPower, network, position, a3, a4, useViewList, normalize);
}

bool PlacementCollision_TestCollisionARedirect(__int64 network,
                                               bool (*mockOrigFn)(__int64, __int64, __int64, unsigned char, unsigned char))
{
    return mockOrigFn && RunCollisionAWithWholeNetwork(mockOrigFn, network, 0, 0, 1, 0, true);
}

bool PlacementCollision_TestCollisionPowerSuppress(__int64 network,
                                                   bool (*mockOrigFn)(__int64, __int64, float, float, unsigned char))
{
    return mockOrigFn && RunCollisionPowerWithWholeNetwork(mockOrigFn, network, 0, 10.0f, 5.0f, 1, true);
}

bool InstallPlacementCollisionHook()
{
    const bool okMain = InstallInlineHook(g_exeBase + HOOK_COLLISION_QUERY_RVA, (void*)HookedQuery,
                                          (void**)&g_origQuery, kQueryExpect, sizeof(kQueryExpect),
                                          "republicmp placement collision");
    const bool okColA = InstallInlineHook(g_exeBase + FN_NET_COLLISION_A_RVA, (void*)HookedCollisionA,
                                          (void**)&g_origCollisionA, kCollisionAExpect, sizeof(kCollisionAExpect),
                                          "republicmp placement collision A");
    const bool okPower = InstallInlineHook(g_exeBase + FN_NET_COLLISION_POWER_RVA, (void*)HookedCollisionPower,
                                           (void**)&g_origCollisionPower, kCollisionPowerExpect, sizeof(kCollisionPowerExpect),
                                           "republicmp placement collision power");
    return okMain && okColA && okPower;
}
