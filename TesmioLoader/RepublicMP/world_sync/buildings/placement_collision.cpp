// SPDX-License-Identifier: GPL-3.0-only
// See placement_collision.h.
#include "placement_collision.h"
#include "build_sync.h"
#include "../../core/diag_log.h"
#include "../../core/engine_rva.h"
#include "../../core/safe_mem.h"
#include "../../determinism/determinism.h"
#include "../../session/save_sync.h"
#include "../networks/road_sync.h"
#include <intrin.h>
#include <string.h>
#pragma intrinsic(_ReturnAddress)

static constexpr unsigned int kShortlistPushBackRva = 0x54960u;
static constexpr int kSegAabbMinXOff = 0x308;
static constexpr int kSegAabbMinYOff = 0x30C;
static constexpr int kSegAabbMinZOff = 0x310;
static constexpr int kSegAabbMaxXOff = 0x314;
static constexpr int kSegAabbMaxYOff = 0x318;
static constexpr int kSegAabbMaxZOff = 0x31C;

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

// 0x5942B0 (HOOK_BUILD_SHORTLIST_RVA): mov [rsp+10h],rbx / mov [rsp+18h],rbp / push rsi,rdi,r15 / sub rsp,30h
static const unsigned char kBuildShortlistExpect[18] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18,
    0x56, 0x57, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x30
};

// 0x54960 (std::vector<SEG*>::push_back): mov [rsp+8],rbx / push rdi / sub rsp,20h
static const unsigned char kShortlistPushBackExpect[10] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20
};

// Return addresses (RVA) of UniversalPlacement's shortlist build + 22 network collision calls (CALL + 5):
// 1 x 0x5942B0 (0x2E5BDC) + 19 x 0x590250 + 1 x 0x58FF30 (0x2E617E) + 2 x 0x58F870 (0x2E698C, 0x2E69F2).
static const unsigned int kToolReturnRvas[23] = {
    0x2e5bdc,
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
typedef void (__fastcall* BuildShortlistFn)(__int64 network, float* minPt, float* maxPt, float margin);
typedef void (__fastcall* ShortlistPushBackFn)(void* vecHeader, const __int64* elemAddr);

static QueryFn g_origQuery = nullptr;
static CollisionAFn g_origCollisionA = nullptr;
static CollisionPowerFn g_origCollisionPower = nullptr;
static BuildShortlistFn g_origBuildShortlist = nullptr;
static volatile LONG g_inPlacementScope = 0;
static PlacementCollisionHitDiag g_lastHitDiag = {};

struct ShortlistStamp {
    __int64 network;
    __int64 sb;
    __int64 se;
    __int64 wb;
    __int64 we;
    bool valid;
};

static constexpr int kShortlistStampSlots = 16;
static constexpr unsigned int kGroundworksShortlistBeginRva = 0x14B8B6u;
static constexpr unsigned int kGroundworksShortlistEndRva   = 0x14BDC0u;

static thread_local ShortlistStamp t_shortlistStamps[kShortlistStampSlots] = {};
static thread_local int t_shortlistStampCursor = 0;
static volatile LONG64 g_shortlistEmptySkips = 0;
static volatile LONG64 g_shortlistHits = 0;
static volatile LONG64 g_shortlistFullFallbacks = 0;

static void ClearAllShortlistStamps()
{
    memset(t_shortlistStamps, 0, sizeof(t_shortlistStamps));
    t_shortlistStampCursor = 0;
}

static void InvalidateShortlistStamp(__int64 network)
{
    if (!network) return;
    for (int i = 0; i < kShortlistStampSlots; ++i) {
        if (t_shortlistStamps[i].valid && t_shortlistStamps[i].network == network) {
            t_shortlistStamps[i].valid = false;
        }
    }
}

static void RecordShortlistStamp(__int64 network, __int64 sb, __int64 se, __int64 wb, __int64 we)
{
    if (!network) return;
    for (int i = 0; i < kShortlistStampSlots; ++i) {
        if (t_shortlistStamps[i].valid && t_shortlistStamps[i].network == network) {
            t_shortlistStamps[i] = { network, sb, se, wb, we, true };
            return;
        }
    }
    for (int i = 0; i < kShortlistStampSlots; ++i) {
        if (!t_shortlistStamps[i].valid) {
            t_shortlistStamps[i] = { network, sb, se, wb, we, true };
            return;
        }
    }
    t_shortlistStamps[t_shortlistStampCursor] = { network, sb, se, wb, we, true };
    t_shortlistStampCursor = (t_shortlistStampCursor + 1) & (kShortlistStampSlots - 1);
}

void PlacementCollision_GetShortlistFastPathStatsForTest(
    unsigned long long* outEmptySkips,
    unsigned long long* outShortlistHits,
    unsigned long long* outFullFallbacks)
{
    if (outEmptySkips) {
        *outEmptySkips = static_cast<unsigned long long>(InterlockedCompareExchange64(&g_shortlistEmptySkips, 0, 0));
    }
    if (outShortlistHits) {
        *outShortlistHits = static_cast<unsigned long long>(InterlockedCompareExchange64(&g_shortlistHits, 0, 0));
    }
    if (outFullFallbacks) {
        *outFullFallbacks = static_cast<unsigned long long>(InterlockedCompareExchange64(&g_shortlistFullFallbacks, 0, 0));
    }
}

void PlacementCollision_ResetShortlistFastPathStatsForTest()
{
    ClearAllShortlistStamps();
    InterlockedExchange64(&g_shortlistEmptySkips, 0);
    InterlockedExchange64(&g_shortlistHits, 0);
    InterlockedExchange64(&g_shortlistFullFallbacks, 0);
}

void PlacementCollision_Bind(const TsmHost* host)
{
    TsmBind(host);
}

void PlacementCollision_BeginScope(bool active)
{
    if (active) {
        InterlockedIncrement(&g_inPlacementScope);
    }
}

void PlacementCollision_EndScope(bool active)
{
    if (!active) return;
    const LONG rem = InterlockedDecrement(&g_inPlacementScope);
    if (rem <= 0) {
        if (rem < 0) {
            InterlockedExchange(&g_inPlacementScope, 0);
        }
        ClearAllShortlistStamps();
    }
}

bool PlacementCollision_InScope()
{
    return InterlockedCompareExchange(&g_inPlacementScope, 0, 0) > 0;
}

void PlacementCollision_ResetLastHitDiag()
{
    memset(&g_lastHitDiag, 0, sizeof(g_lastHitDiag));
    g_lastHitDiag.category = -1;
    g_lastHitDiag.segIndex = -1;
}

bool PlacementCollision_GetLastHitDiag(PlacementCollisionHitDiag* out)
{
    if (!out || !g_lastHitDiag.valid) return false;
    *out = g_lastHitDiag;
    return true;
}

static bool IsPlacementCollisionSessionActive()
{
    return SaveSync_GetState() != SESSION_IDLE ||
           Determinism_SessionRunning() ||
           SaveSync_IsDualTestbed();
}

static unsigned int CallerRvaFromRet(void* ret)
{
    if (!g_exeBase || !ret) return 0u;
    const uintptr_t base = reinterpret_cast<uintptr_t>(g_exeBase);
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ret);
    return (addr >= base && (addr - base) <= 0x7FFFFFFFu) ? static_cast<unsigned int>(addr - base) : 0u;
}

static bool IsToolCall(void* ret)
{
    const unsigned int rva = CallerRvaFromRet(ret);
    if (rva == 0u) return false;
    for (size_t i = 0; i < sizeof(kToolReturnRvas) / sizeof(kToolReturnRvas[0]); i++)
        if (rva == kToolReturnRvas[i]) return true;
    return false;
}

static bool ShouldSuppressShortlist(void* ret, bool buildApplying, bool roadApplying, bool sessionActive)
{
    return buildApplying || roadApplying || PlacementCollision_InScope() ||
           (sessionActive && IsToolCall(ret));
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

static bool ShouldRecordHitDiag()
{
    return PlacementCollision_InScope() || BuildSync_IsApplyingRemote();
}

static void ResolveNetworkManagerLeaf(__int64 network, int* outCategory, unsigned int* outMgrOffset)
{
    *outCategory = -1;
    *outMgrOffset = 0u;
    if (!g_exeBase || !IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(network))) return;
    DiagLog_BeginSafeSeh();
    __try {
        const __int64 world = reinterpret_cast<__int64>(g_exeBase + WORLD_THIS_RVA);
        bool resolved = false;
        for (int c = 0; c < ROAD_SYNC_CATEGORY_COUNT; ++c) {
            const RoadSyncCategoryInfo* info = RoadSync_GetCategoryInfo(c);
            if (info && *reinterpret_cast<const __int64*>(world + info->managerOffset) == network) {
                *outCategory = c;
                *outMgrOffset = static_cast<unsigned int>(info->managerOffset);
                resolved = true;
                break;
            }
        }
        if (!resolved && *reinterpret_cast<const __int64*>(world + SECOND_RAIL_NETWORK_OFFSET) == network) {
            *outCategory = ROAD_SYNC_CATEGORY_RAIL;
            *outMgrOffset = static_cast<unsigned int>(SECOND_RAIL_NETWORK_OFFSET);
            resolved = true;
        }
        if (!resolved && *reinterpret_cast<const __int64*>(world + WORLD_AIRTAXI_MGR_OFFSET) == network) {
            *outCategory = -2;
            *outMgrOffset = static_cast<unsigned int>(WORLD_AIRTAXI_MGR_OFFSET);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

static float ClampToRange(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static int FindMatchingSegmentIndexLeaf(__int64 network, const float pos[3], float clearH, float clearV)
{
    if (!IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(network))) return -1;
    int bestYIdx = -1;
    int bestXZIdx = -1;
    float bestYD2 = 1e30f;
    float bestXZD2 = 1e30f;
    const float padH = (clearH > 0.0f ? clearH : 0.0f) + 0.5f;
    const float padV = (clearV > 0.0f ? clearV : 0.0f) + 0.5f;
    bool faulted = false;
    DiagLog_BeginSafeSeh();
    __try {
        const __int64 wb = *reinterpret_cast<const __int64*>(network + MGR_SEGMENTS_BEGIN_OFFSET);
        const __int64 we = *reinterpret_cast<const __int64*>(network + MGR_SEGMENTS_END_OFFSET);
        if (wb != 0 && IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(wb)) &&
            we > wb && ((we - wb) & 7) == 0) {
            const long long count = (we - wb) / 8;
            const __int64* segs = reinterpret_cast<const __int64*>(wb);
            for (long long i = 0; i < count && i < 65536; ++i) {
                const __int64 seg = segs[i];
                if (!IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(seg))) continue;
                const float minX = *reinterpret_cast<const float*>(seg + kSegAabbMinXOff);
                const float minY = *reinterpret_cast<const float*>(seg + kSegAabbMinYOff);
                const float minZ = *reinterpret_cast<const float*>(seg + kSegAabbMinZOff);
                const float maxX = *reinterpret_cast<const float*>(seg + kSegAabbMaxXOff);
                const float maxY = *reinterpret_cast<const float*>(seg + kSegAabbMaxYOff);
                const float maxZ = *reinterpret_cast<const float*>(seg + kSegAabbMaxZOff);
                if (pos[0] < minX - padH || pos[0] > maxX + padH ||
                    pos[2] < minZ - padH || pos[2] > maxZ + padH) {
                    continue;
                }
                const float dx = pos[0] - ClampToRange(pos[0], minX, maxX);
                const float dz = pos[2] - ClampToRange(pos[2], minZ, maxZ);
                const float d2 = dx * dx + dz * dz;
                if (d2 < bestXZD2) {
                    bestXZD2 = d2;
                    bestXZIdx = static_cast<int>(i);
                }
                if (pos[1] >= minY - padV && pos[1] <= maxY + padV && d2 < bestYD2) {
                    bestYD2 = d2;
                    bestYIdx = static_cast<int>(i);
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        faulted = true;
    }
    DiagLog_EndSafeSeh();
    if (faulted) return -1;
    return bestYIdx >= 0 ? bestYIdx : bestXZIdx;
}

static void ExtractHitQueryGeomLeaf(__int64 posOrAabbPtr, bool isAabb, float inClearH, float inClearV,
                                    float outPos[3], float* outClearH, float* outClearV)
{
    outPos[0] = outPos[1] = outPos[2] = 0.0f;
    *outClearH = inClearH;
    *outClearV = inClearV;
    if (!IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(posOrAabbPtr), 4u)) return;
    DiagLog_BeginSafeSeh();
    __try {
        const float* p = reinterpret_cast<const float*>(posOrAabbPtr);
        if (isAabb) {
            outPos[0] = 0.5f * (p[0] + p[3]);
            outPos[1] = 0.5f * (p[1] + p[4]);
            outPos[2] = 0.5f * (p[2] + p[5]);
            const float hx = 0.5f * (p[3] - p[0]);
            const float hz = 0.5f * (p[5] - p[2]);
            *outClearH = (hx > hz ? hx : hz);
            *outClearV = 0.5f * (p[4] - p[1]);
        } else {
            outPos[0] = p[0];
            outPos[1] = p[1];
            outPos[2] = p[2];
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

static void RecordCollisionHitLeaf(void* retAddr, unsigned int hookRva, __int64 network,
                                   __int64 posOrAabbPtr, bool isAabb, float clearH, float clearV)
{
    if (!ShouldRecordHitDiag()) return;
    const bool directTool = IsToolCall(retAddr);
    const int nextHitCount = g_lastHitDiag.hitCount + 1;
    if (g_lastHitDiag.valid && g_lastHitDiag.isDirectToolHit && !directTool) {
        g_lastHitDiag.hitCount = nextHitCount;
        return;
    }
    float qPos[3] = {};
    float effH = clearH;
    float effV = clearV;
    ExtractHitQueryGeomLeaf(posOrAabbPtr, isAabb, clearH, clearV, qPos, &effH, &effV);
    int cat = -1;
    unsigned int mgrOff = 0u;
    ResolveNetworkManagerLeaf(network, &cat, &mgrOff);

    g_lastHitDiag.valid = true;
    g_lastHitDiag.isDirectToolHit = directTool;
    g_lastHitDiag.hitCount = nextHitCount;
    g_lastHitDiag.callerRva = CallerRvaFromRet(retAddr);
    g_lastHitDiag.hookRva = hookRva;
    g_lastHitDiag.networkPtr = network;
    g_lastHitDiag.category = cat;
    g_lastHitDiag.managerOffset = mgrOff;
    g_lastHitDiag.segIndex = FindMatchingSegmentIndexLeaf(network, qPos, effH, effV);
    g_lastHitDiag.queryPos[0] = qPos[0];
    g_lastHitDiag.queryPos[1] = qPos[1];
    g_lastHitDiag.queryPos[2] = qPos[2];
    g_lastHitDiag.clearanceH = effH;
    g_lastHitDiag.clearanceV = effV;
}

static ShortlistPushBackFn GetEngineShortlistPushBack()
{
    if (!g_exeBase) return nullptr;
    const unsigned char* target = g_exeBase + kShortlistPushBackRva;
    if (!SafeOriginalBytesMatch(target, kShortlistPushBackExpect, sizeof(kShortlistPushBackExpect))) {
        return nullptr;
    }
    return reinterpret_cast<ShortlistPushBackFn>(const_cast<unsigned char*>(target));
}

static bool AppendShortlistItemLeaf(__int64 network, __int64 seg, ShortlistPushBackFn pushFn)
{
    __int64 end = *reinterpret_cast<__int64*>(network + NET_SHORTLIST_END_OFFSET);
    const __int64 cap = *reinterpret_cast<const __int64*>(network + NET_SHORTLIST_END_OFFSET + 8);
    if (end && cap >= end + 8) {
        *reinterpret_cast<__int64*>(end) = seg;
        *reinterpret_cast<__int64*>(network + NET_SHORTLIST_END_OFFSET) = end + 8;
        return true;
    }
    if (!pushFn) return false;
    pushFn(reinterpret_cast<void*>(network + NET_SHORTLIST_BEGIN_OFFSET), &seg);
    return true;
}

static void ResetShortlistEndToCurrentBeginLeaf(__int64 network)
{
    __try {
        const __int64 curBegin = *reinterpret_cast<const __int64*>(network + NET_SHORTLIST_BEGIN_OFFSET);
        *reinterpret_cast<__int64*>(network + NET_SHORTLIST_END_OFFSET) = curBegin;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Rebuilds [network + 0xB00..+0xB08] from the committed whole-network vector
// [network + 0x2B0..+0x2B8] instead of the camera view list [network + 0xAA0],
// so UniversalPlacement's 21 empty-+0xB00 checks (0x2E61FC..0x2E73D5) never skip
// underground pipes or off-camera roads/wires.
static bool BuildShortlistFromWholeNetworkLeaf(__int64 network, float* minPt, float* maxPt,
                                               float margin, ShortlistPushBackFn pushFn)
{
    if (!IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(network)) ||
        !IsCanonicalAlignedPtrX64(minPt, 4u) ||
        !IsCanonicalAlignedPtrX64(maxPt, 4u)) {
        return false;
    }
    bool ok = false;
    bool clearedShortlist = false;
    DiagLog_BeginSafeSeh();
    __try {
        const __int64 sb = *reinterpret_cast<const __int64*>(network + NET_SHORTLIST_BEGIN_OFFSET);
        const __int64 se = *reinterpret_cast<const __int64*>(network + NET_SHORTLIST_END_OFFSET);
        const __int64 wb = *reinterpret_cast<const __int64*>(network + MGR_SEGMENTS_BEGIN_OFFSET);
        const __int64 we = *reinterpret_cast<const __int64*>(network + MGR_SEGMENTS_END_OFFSET);
        const bool badShort = (sb == 0 && se != 0) || se < sb || ((se - sb) & 7) != 0 ||
                              (sb != 0 && !IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(sb)));
        const bool badWhole = (wb == 0 && we != 0) || we < wb || ((we - wb) & 7) != 0 ||
                              (wb != 0 && !IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(wb)));
        const long long count = badWhole ? 0 : ((we - wb) / 8);
        if (!badShort && !badWhole && count <= 500000) {
            if (minPt[0] > maxPt[0]) { const float t = minPt[0]; minPt[0] = maxPt[0]; maxPt[0] = t; }
            if (minPt[2] > maxPt[2]) { const float t = minPt[2]; minPt[2] = maxPt[2]; maxPt[2] = t; }
            *reinterpret_cast<__int64*>(network + NET_SHORTLIST_END_OFFSET) = sb;
            clearedShortlist = true;

            ok = true;
            const __int64* segs = reinterpret_cast<const __int64*>(wb);
            for (long long i = count - 1; i >= 0; --i) {
                const __int64 seg = segs[i];
                if (!seg) continue;
                if (!IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(seg))) {
                    ok = false;
                    break;
                }
                if ((maxPt[0] + margin) > *reinterpret_cast<const float*>(seg + kSegAabbMinXOff) &&
                    (maxPt[2] + margin) > *reinterpret_cast<const float*>(seg + kSegAabbMinZOff) &&
                    *reinterpret_cast<const float*>(seg + kSegAabbMaxXOff) > (minPt[0] - margin) &&
                    *reinterpret_cast<const float*>(seg + kSegAabbMaxZOff) > (minPt[2] - margin)) {
                    if (!AppendShortlistItemLeaf(network, seg, pushFn)) {
                        ok = false;
                        break;
                    }
                }
            }
            if (ok) {
                const __int64 finalSb = *reinterpret_cast<const __int64*>(network + NET_SHORTLIST_BEGIN_OFFSET);
                const __int64 finalSe = *reinterpret_cast<const __int64*>(network + NET_SHORTLIST_END_OFFSET);
                RecordShortlistStamp(network, finalSb, finalSe, wb, we);
            } else {
                // Re-read current _Myfirst in case pushFn reallocated [network + 0xB00..+0xB10].
                ResetShortlistEndToCurrentBeginLeaf(network);
                InvalidateShortlistStamp(network);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
        if (clearedShortlist) {
            ResetShortlistEndToCurrentBeginLeaf(network);
        }
        InvalidateShortlistStamp(network);
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static bool RunBuildShortlistWithWholeNetwork(BuildShortlistFn origFn, __int64 network,
                                              float* minPt, float* maxPt, float margin, bool suppress,
                                              ShortlistPushBackFn pushFnOverride = nullptr)
{
    ShortlistPushBackFn pushFn = pushFnOverride ? pushFnOverride : GetEngineShortlistPushBack();
    if (suppress && BuildShortlistFromWholeNetworkLeaf(network, minPt, maxPt, margin, pushFn)) {
        return true;
    }
    InvalidateShortlistStamp(network);
    if (origFn) {
        origFn(network, minPt, maxPt, margin);
    }
    return false;
}

static void __fastcall HookedBuildShortlist(__int64 network, float* minPt, float* maxPt, float margin)
{
    const bool suppress = ShouldSuppressShortlist(
        _ReturnAddress(), BuildSync_IsApplyingRemote(), RoadSync_IsApplyingSegment(),
        IsPlacementCollisionSessionActive());
    (void)RunBuildShortlistWithWholeNetwork(g_origBuildShortlist, network, minPt, maxPt, margin, suppress);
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

static bool CanUseShortlistStampForCaller(void* ret)
{
    const unsigned int rva = CallerRvaFromRet(ret);
    return rva == 0u || IsToolCall(ret) ||
           (rva >= kGroundworksShortlistBeginRva && rva < kGroundworksShortlistEndRva);
}

static bool TryMatchShortlistStampLeaf(__int64 network, bool* outIsEmpty)
{
    *outIsEmpty = false;
    if (!network || !IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(network))) return false;
    int slot = -1;
    for (int i = 0; i < kShortlistStampSlots; ++i) {
        if (t_shortlistStamps[i].valid && t_shortlistStamps[i].network == network) {
            slot = i;
            break;
        }
    }
    if (slot < 0) return false;

    bool matched = false;
    DiagLog_BeginSafeSeh();
    __try {
        const __int64 curSb = *reinterpret_cast<const __int64*>(network + NET_SHORTLIST_BEGIN_OFFSET);
        const __int64 curSe = *reinterpret_cast<const __int64*>(network + NET_SHORTLIST_END_OFFSET);
        const __int64 curWb = *reinterpret_cast<const __int64*>(network + MGR_SEGMENTS_BEGIN_OFFSET);
        const __int64 curWe = *reinterpret_cast<const __int64*>(network + MGR_SEGMENTS_END_OFFSET);
        const ShortlistStamp& st = t_shortlistStamps[slot];
        if (curSb == st.sb && curSe == st.se && curWb == st.wb && curWe == st.we &&
            curSe >= curSb && ((curSe - curSb) & 7) == 0) {
            *outIsEmpty = (curSb == curSe);
            matched = true;
        } else {
            t_shortlistStamps[slot].valid = false;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        t_shortlistStamps[slot].valid = false;
        matched = false;
    }
    DiagLog_EndSafeSeh();
    return matched;
}

enum ShortlistDispatchAction {
    SHORTLIST_DISPATCH_PASSTHROUGH = 0,
    SHORTLIST_DISPATCH_EMPTY_SKIP  = 1,
    SHORTLIST_DISPATCH_STAMP_HIT   = 2,
    SHORTLIST_DISPATCH_FULL_SWAP   = 3,
};

static ShortlistDispatchAction DecideShortlistDispatch(
    __int64 network, bool normalize, bool shortlistEligible, void* retAddr)
{
    if (!network || !normalize) return SHORTLIST_DISPATCH_PASSTHROUGH;
    const bool eligibleCaller = shortlistEligible && CanUseShortlistStampForCaller(retAddr);
    bool isEmpty = false;
    if (eligibleCaller && TryMatchShortlistStampLeaf(network, &isEmpty)) {
        if (isEmpty) {
            InterlockedIncrement64(&g_shortlistEmptySkips);
            return SHORTLIST_DISPATCH_EMPTY_SKIP;
        }
        InterlockedIncrement64(&g_shortlistHits);
        return SHORTLIST_DISPATCH_STAMP_HIT;
    }
    if (eligibleCaller) {
        InterlockedIncrement64(&g_shortlistFullFallbacks);
    }
    return SHORTLIST_DISPATCH_FULL_SWAP;
}

template <typename InvokeFn>
static bool ExecuteDispatchedCollisionCall(
    __int64 network, bool normalize, bool shortlistEligible, bool swapUseWhole,
    void* retAddr, unsigned int hookRva, __int64 posOrAabb, bool isAabb, float clearH, float clearV,
    unsigned char rawUseView, InvokeFn invokeWithViewFlag)
{
    const ShortlistDispatchAction action = DecideShortlistDispatch(network, normalize, shortlistEligible, retAddr);
    if (action == SHORTLIST_DISPATCH_EMPTY_SKIP) {
        return false;
    }
    __int64 sb = 0, se = 0, ab = 0, ae = 0;
    bool result = false;
    if (action == SHORTLIST_DISPATCH_PASSTHROUGH) {
        result = invokeWithViewFlag(rawUseView);
    } else if (action == SHORTLIST_DISPATCH_STAMP_HIT) {
        result = invokeWithViewFlag(1u);
    } else if (!SwapShortlistRange(network, swapUseWhole, &sb, &se, &ab, &ae)) {
        result = invokeWithViewFlag(rawUseView);
    } else {
        __try {
            result = invokeWithViewFlag(0u);
        } __finally {
            RestoreShortlistRange(network, sb, se, ab, ae);
        }
    }
    if (result) {
        RecordCollisionHitLeaf(retAddr, hookRva, network, posOrAabb, isAabb, clearH, clearV);
    }
    return result;
}

static bool RunQueryWithWholeNetwork(QueryFn fn, void* retAddr, __int64 network, __int64 position,
                                     float a3, float a4,
                                     __int64 a5, __int64 a6, __int64 a7, __int64 a8, __int64 a9, __int64 a10,
                                     __int64 a11, __int64 a12, __int64 a13, __int64 a14, __int64 a15, __int64 a16,
                                     __int64 a17, __int64 a18, __int64 a19, __int64 a20,
                                     bool suppress)
{
    const unsigned char rawView = ((a10 & 0xFF) != 0) ? 1u : 0u;
    return ExecuteDispatchedCollisionCall(
        network, suppress, rawView != 0u, false,
        retAddr, HOOK_COLLISION_QUERY_RVA, position, false, a3, a4, rawView,
        [&](unsigned char viewFlag) {
            const __int64 effA10 = (viewFlag == rawView) ? a10 : static_cast<__int64>(viewFlag);
            return fn(network, position, a3, a4, a5, a6, a7, a8, a9, effA10,
                      a11, a12, a13, a14, a15, a16, a17, a18, a19, a20);
        });
}

static bool HookedQuery(__int64 network, __int64 position, float a3, float a4,
                        __int64 a5, __int64 a6, __int64 a7, __int64 a8, __int64 a9, __int64 a10,
                        __int64 a11, __int64 a12, __int64 a13, __int64 a14, __int64 a15, __int64 a16,
                        __int64 a17, __int64 a18, __int64 a19, __int64 a20)
{
    void* const retAddr = _ReturnAddress();
    const bool suppress = ShouldSuppressShortlist(
        retAddr, BuildSync_IsApplyingRemote(), RoadSync_IsApplyingSegment(),
        IsPlacementCollisionSessionActive());
    return RunQueryWithWholeNetwork(g_origQuery, retAddr, network, position, a3, a4,
                                    a5, a6, a7, a8, a9, a10,
                                    a11, a12, a13, a14, a15, a16,
                                    a17, a18, a19, a20, suppress);
}

static bool RunCollisionAWithWholeNetwork(CollisionAFn fn, void* retAddr, __int64 network, __int64 aabb,
                                          __int64 transform, unsigned char a4, unsigned char a5,
                                          bool normalize)
{
    return ExecuteDispatchedCollisionCall(
        network, normalize, true, true,
        retAddr, FN_NET_COLLISION_A_RVA, aabb, true, 0.0f, 0.0f, 1u,
        [&](unsigned char) {
            return fn(network, aabb, transform, a4, a5);
        });
}

static bool HookedCollisionA(__int64 network, __int64 aabb, __int64 transform,
                             unsigned char a4, unsigned char a5)
{
    void* const retAddr = _ReturnAddress();
    const bool normalize = ShouldSuppressShortlist(
        retAddr, BuildSync_IsApplyingRemote(), RoadSync_IsApplyingSegment(),
        IsPlacementCollisionSessionActive());
    return RunCollisionAWithWholeNetwork(g_origCollisionA, retAddr, network, aabb, transform, a4, a5, normalize);
}

static bool RunCollisionPowerWithWholeNetwork(CollisionPowerFn fn, void* retAddr, __int64 network,
                                              __int64 position, float a3, float a4,
                                              unsigned char useViewList, bool normalize)
{
    return ExecuteDispatchedCollisionCall(
        network, normalize, useViewList != 0, false,
        retAddr, FN_NET_COLLISION_POWER_RVA, position, false, a3, a4, useViewList,
        [&](unsigned char viewFlag) {
            return fn(network, position, a3, a4, viewFlag);
        });
}

static bool HookedCollisionPower(__int64 network, __int64 position, float a3, float a4,
                                 unsigned char useViewList)
{
    void* const retAddr = _ReturnAddress();
    const bool normalize = ShouldSuppressShortlist(
        retAddr, BuildSync_IsApplyingRemote(), RoadSync_IsApplyingSegment(),
        IsPlacementCollisionSessionActive());
    return RunCollisionPowerWithWholeNetwork(g_origCollisionPower, retAddr, network, position, a3, a4, useViewList, normalize);
}

bool PlacementCollision_TestQueryFastPath(
    __int64 network, __int64 a10,
    bool (*mockOrigFn)(__int64, __int64, float, float,
                       __int64, __int64, __int64, __int64, __int64, __int64,
                       __int64, __int64, __int64, __int64, __int64, __int64,
                       __int64, __int64, __int64, __int64))
{
    return mockOrigFn &&
           RunQueryWithWholeNetwork(mockOrigFn, _ReturnAddress(), network, 0, 10.0f, 5.0f,
                                    0, 0, 0, 0, 0, a10,
                                    0, 0, 0, 0, 0, 0,
                                    0, 0, 0, 0, true);
}

bool PlacementCollision_TestCollisionARedirect(__int64 network,
                                               bool (*mockOrigFn)(__int64, __int64, __int64, unsigned char, unsigned char))
{
    return mockOrigFn && RunCollisionAWithWholeNetwork(mockOrigFn, _ReturnAddress(), network, 0, 0, 1, 0, true);
}

bool PlacementCollision_TestCollisionPowerSuppress(__int64 network,
                                                   bool (*mockOrigFn)(__int64, __int64, float, float, unsigned char))
{
    return mockOrigFn && RunCollisionPowerWithWholeNetwork(mockOrigFn, _ReturnAddress(), network, 0, 10.0f, 5.0f, 1, true);
}

bool PlacementCollision_TestBuildShortlistWholeNetwork(
    __int64 network, float minPt[3], float maxPt[3], float margin,
    void (*mockOrigFn)(__int64, float*, float*, float),
    void (*mockPushBackFn)(void*, const __int64*))
{
    return RunBuildShortlistWithWholeNetwork(mockOrigFn, network, minPt, maxPt, margin, true, mockPushBackFn);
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
    const bool okShort = InstallInlineHook(g_exeBase + HOOK_BUILD_SHORTLIST_RVA, (void*)HookedBuildShortlist,
                                           (void**)&g_origBuildShortlist, kBuildShortlistExpect, sizeof(kBuildShortlistExpect),
                                           "republicmp placement shortlist");
    return okMain && okColA && okPower && okShort;
}
