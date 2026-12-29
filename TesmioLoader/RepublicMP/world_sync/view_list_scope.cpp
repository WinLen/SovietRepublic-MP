// SPDX-License-Identifier: GPL-3.0-only
// See view_list_scope.h.
#include "view_list_scope.h"
#include "networks/road_sync.h" // RoadSync_GetCategoryInfo, RoadSync_EmptyAllShortlists
#include "../determinism/determinism.h"
#include "../session/two_states.h"
#include "../core/engine_rva.h"
#include "../core/safe_mem.h"
#include <vector>
#include <algorithm>
#include <math.h>
#include <string.h>

#define RENDERER_RVA 0x9E03A0
#define RENDERER_LOCK_OFFSET 0x80
#define GAME_ALLOCATE_RVA 0x1a20 // FUN_1400019e0(count, stride)
#define GAME_RELEASE_RVA 0x1a90  // FUN_140001a50(pointer, count, stride)

#define NET_WHOLE_OFFSET 0x2b0  // committed edges: begin, end
#define NET_VIEW_OFFSET 0xaa0   // camera-visible edges: begin, end, capacity
#define NET_SECOND_OFFSET 0xab8 // second view list: begin, end, capacity
#define EDGE_POINTS_OFFSET 0x08 // points: begin, end (24-byte records, XYZ first)
#define EDGE_NODE0_OFFSET 0x20
#define EDGE_NODE1_OFFSET 0x28
#define EDGE_TYPE_OFFSET 0x120
#define EDGE_VARIANT_OFFSET 0x124
#define NODE_POS_OFFSET 0x4
#define POINT_STRIDE 0x18

#define LIST_SLACK 256           // room for edges/buildings the command adds
#define LOCK_WAIT_MS 200
#define LOCK_WAIT_DET_MS 2000

typedef void* (*AllocateFn)(size_t count, size_t stride);
typedef void (*ReleaseFn)(void* p, size_t count, size_t stride);

struct ListSwap {
    __int64 header;           // vector header address (begin, end, cap)
    __int64 begin, end, cap;  // this PC's own list before the scope
    __int64 buf;              // the scope's temporary engine-allocated buffer
    size_t bufCount;
};

struct NetScope {
    __int64 network;
    ListSwap lists[2];
    int swapped; // lists swapped so far
    std::vector<__int64> before; // committed edges at Begin, sorted
};

struct WorldVecScope {
    bool active;
    ListSwap swap;
    std::vector<__int64> before; // committed pointers in this vector at Begin, sorted
};

struct PlacementSavedVisEntry {
    __int64 ptr;
    uint8_t orig115A;
};

struct PlacementSavedState {
    std::vector<PlacementSavedVisEntry> savedVis;
};

#define ROAD_SYNC_MAX_NETS (ROAD_SYNC_CATEGORY_COUNT + 2)

static NetScope g_nets[ROAD_SYNC_MAX_NETS];
static int g_netCount = 0;
static int g_depth = 0;
static CRITICAL_SECTION* g_rendererLock = nullptr;
static std::vector<__int64> g_whole; // scratch: committed vector at End, sorted
static WorldVecScope g_visScope;
static WorldVecScope g_cabScope;
static PlacementSavedState g_placementSaved;
static std::vector<__int64> g_bldsBefore;

#if defined(__SANITIZE_ADDRESS__)
extern "C" void* __asan_region_is_poisoned(void* beg, size_t size);
#endif

static bool CanAccessRegion(uintptr_t addr, size_t bytes)
{
    if (bytes == 0 || addr + bytes < addr) return false;
    const uintptr_t alignMask = ~static_cast<uintptr_t>(7u);
    if (!IsPointerLikeX64(static_cast<uint64_t>(addr & alignMask)) ||
        !IsPointerLikeX64(static_cast<uint64_t>((addr + bytes - 1u) & alignMask))) {
        return false;
    }
#if defined(__SANITIZE_ADDRESS__)
    if (__asan_region_is_poisoned(reinterpret_cast<void*>(addr), bytes) != nullptr) {
        return false;
    }
#endif
    unsigned char first = 0, last = 0;
    return SafeMemcpyPod(&first, reinterpret_cast<const void*>(addr), 1) &&
           SafeMemcpyPod(&last, reinterpret_cast<const void*>(addr + bytes - 1), 1);
}

static bool CanAccessNetworkViewLists(__int64 network)
{
    return CanAccessRegion(static_cast<uintptr_t>(network), NET_SECOND_OFFSET + 24u);
}

static bool AlreadySwappedNetwork(__int64 network)
{
    for (int i = 0; i < g_netCount; ++i) {
        if (g_nets[i].network == network) return true;
    }
    return false;
}

void ViewListScope_Bind(const TsmHost* host)
{
    TsmBind(host);
}

static CRITICAL_SECTION* RendererLock()
{
    __try {
        __int64 renderer = *(__int64*)(g_exeBase + RENDERER_RVA);
        return renderer ? (CRITICAL_SECTION*)(renderer + RENDERER_LOCK_OFFSET) : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

static bool TakeLock()
{
    g_rendererLock = RendererLock();
    if (!g_rendererLock) return false;
    const ULONGLONG waitMs = Determinism_IsActive() ? LOCK_WAIT_DET_MS : LOCK_WAIT_MS;
    ULONGLONG until = GetTickCount64() + waitMs;
    do {
        if (TryEnterCriticalSection(g_rendererLock)) return true;
        SwitchToThread();
    } while (GetTickCount64() < until);
    g_rendererLock = nullptr;
    return false;
}

static bool InBox(const float* p, const float box[4])
{
    return p[0] >= box[0] && p[0] <= box[2] && p[2] >= box[1] && p[2] <= box[3];
}

static bool SegmentAabbOverlapsBox(const float* a, const float* b, const float box[4])
{
    const float minX = a[0] < b[0] ? a[0] : b[0];
    const float maxX = a[0] > b[0] ? a[0] : b[0];
    const float minZ = a[2] < b[2] ? a[2] : b[2];
    const float maxZ = a[2] > b[2] ? a[2] : b[2];
    return maxX >= box[0] && minX <= box[2] && maxZ >= box[1] && minZ <= box[3];
}

static bool EdgeIntersectsBox(__int64 edge, const float box[4])
{
    const __int64 n0 = *(__int64*)(edge + EDGE_NODE0_OFFSET);
    const __int64 n1 = *(__int64*)(edge + EDGE_NODE1_OFFSET);
    const float* p0 = n0 ? (const float*)(n0 + NODE_POS_OFFSET) : nullptr;
    const float* p1 = n1 ? (const float*)(n1 + NODE_POS_OFFSET) : nullptr;
    if ((p0 && InBox(p0, box)) || (p1 && InBox(p1, box))) return true;

    const float* prev = p0;
    const unsigned char* p = *(const unsigned char**)(edge + EDGE_POINTS_OFFSET);
    const unsigned char* pe = *(const unsigned char**)(edge + EDGE_POINTS_OFFSET + 8);
    for (; p && p < pe; p += POINT_STRIDE) {
        const float* cur = (const float*)p;
        if (InBox(cur, box) || (prev && SegmentAabbOverlapsBox(prev, cur, box))) return true;
        prev = cur;
    }
    return prev && p1 && SegmentAabbOverlapsBox(prev, p1, box);
}

// Element count of a pointer std::vector (begin, end), or -1 if unreadable/malformed.
static long long VectorCountAt(__int64 vecHeader)
{
    __try {
        __int64 b = *(__int64*)vecHeader;
        __int64 e = *(__int64*)(vecHeader + 8);
        return (b && e >= b && !((e - b) & 7)) ? (e - b) / 8 : (b || e ? -1 : 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

static bool CopyVectorAt(__int64 vecHeader, __int64* out, long long count)
{
    __try {
        if (count > 0) memcpy(out, *(const void**)vecHeader, (size_t)count * 8);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Writes the edges inside/crossing the box into out (room for max); count or -1.
static long long SelectEdges(__int64 network, const float box[4], __int64* out, long long max)
{
    long long n = 0;
    __try {
        __int64* it = *(__int64**)(network + NET_WHOLE_OFFSET);
        __int64* end = *(__int64**)(network + NET_WHOLE_OFFSET + 8);
        for (; it && it < end && n < max; ++it) {
            __int64 edge = *it;
            if (edge && EdgeIntersectsBox(edge, box)) out[n++] = edge;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
    return n;
}

struct EdgeCanonicalKey {
    __int64 edge;
    long long n0[3];
    long long n1[3];
    int pointCount;
    int typeId;
    int variant;
    long long mid[3];
};

static long long QuantizeCoordCm(float v)
{
    return isfinite(v) ? static_cast<long long>(llround(static_cast<double>(v) * 100.0)) : 0LL;
}

static void ReadQuantizedVec3(uintptr_t addr, long long out[3])
{
    float p[3] = {};
    if (CanAccessRegion(addr, sizeof(p)) && SafeMemcpyPod(p, reinterpret_cast<const void*>(addr), sizeof(p))) {
        out[0] = QuantizeCoordCm(p[0]);
        out[1] = QuantizeCoordCm(p[1]);
        out[2] = QuantizeCoordCm(p[2]);
    } else {
        out[0] = out[1] = out[2] = 0LL;
    }
}

static void ReadEdgeCanonicalKey(__int64 edge, EdgeCanonicalKey* out)
{
    memset(out, 0, sizeof(*out));
    out->edge = edge;
    if (!CanAccessRegion(static_cast<uintptr_t>(edge), EDGE_NODE1_OFFSET + 8u)) return;

    __int64 n0 = 0, n1 = 0;
    (void)SafeReadPod(reinterpret_cast<const void*>(edge + EDGE_NODE0_OFFSET), &n0);
    (void)SafeReadPod(reinterpret_cast<const void*>(edge + EDGE_NODE1_OFFSET), &n1);
    if (n0) ReadQuantizedVec3(static_cast<uintptr_t>(n0) + NODE_POS_OFFSET, out->n0);
    if (n1) ReadQuantizedVec3(static_cast<uintptr_t>(n1) + NODE_POS_OFFSET, out->n1);

    uintptr_t pBeg = 0, pEnd = 0;
    (void)SafeReadPod(reinterpret_cast<const void*>(edge + EDGE_POINTS_OFFSET), &pBeg);
    (void)SafeReadPod(reinterpret_cast<const void*>(edge + EDGE_POINTS_OFFSET + 8), &pEnd);
    if (pBeg && pEnd >= pBeg && ((pEnd - pBeg) % POINT_STRIDE) == 0) {
        out->pointCount = static_cast<int>((pEnd - pBeg) / POINT_STRIDE);
        if (out->pointCount > 0) {
            ReadQuantizedVec3(pBeg + static_cast<size_t>(out->pointCount / 2) * POINT_STRIDE, out->mid);
        }
    }
    if (out->pointCount == 0) {
        out->mid[0] = (out->n0[0] + out->n1[0]) / 2;
        out->mid[1] = (out->n0[1] + out->n1[1]) / 2;
        out->mid[2] = (out->n0[2] + out->n1[2]) / 2;
    }
    if (CanAccessRegion(static_cast<uintptr_t>(edge) + EDGE_TYPE_OFFSET, 8u)) {
        (void)SafeReadPod(reinterpret_cast<const void*>(edge + EDGE_TYPE_OFFSET), &out->typeId);
        (void)SafeReadPod(reinterpret_cast<const void*>(edge + EDGE_VARIANT_OFFSET), &out->variant);
    }
}

static bool EdgeKeyLess(const EdgeCanonicalKey& a, const EdgeCanonicalKey& b)
{
    for (int i = 0; i < 3; ++i) {
        if (a.n0[i] != b.n0[i]) return a.n0[i] < b.n0[i];
    }
    for (int i = 0; i < 3; ++i) {
        if (a.n1[i] != b.n1[i]) return a.n1[i] < b.n1[i];
    }
    if (a.pointCount != b.pointCount) return a.pointCount < b.pointCount;
    if (a.typeId != b.typeId) return a.typeId < b.typeId;
    if (a.variant != b.variant) return a.variant < b.variant;
    for (int i = 0; i < 3; ++i) {
        if (a.mid[i] != b.mid[i]) return a.mid[i] < b.mid[i];
    }
    return false;
}

void ViewListScope_SortEdgesCanonical(__int64* edges, size_t count)
{
    if (!edges || count <= 1) return;
    std::vector<EdgeCanonicalKey> keys(count);
    for (size_t i = 0; i < count; ++i) {
        ReadEdgeCanonicalKey(edges[i], &keys[i]);
    }
    std::stable_sort(keys.begin(), keys.end(), EdgeKeyLess);
    for (size_t i = 0; i < count; ++i) {
        edges[i] = keys[i].edge;
    }
}

static constexpr uintptr_t kBldTypeOffset = 0x318u;
static constexpr uintptr_t kBldConnsOffset = 0xA10u;
static constexpr uintptr_t kBldConnStride = 96u;
static constexpr uintptr_t kBldMaxConns = 4096u;

static bool HasValidBuildingConnections(uintptr_t addr)
{
    if (!CanAccessRegion(addr + kBldConnsOffset, 16u)) return true;
    uintptr_t connBegin = 0, connEnd = 0;
    if (!SafeReadPod(reinterpret_cast<const void*>(addr + kBldConnsOffset), &connBegin) ||
        !SafeReadPod(reinterpret_cast<const void*>(addr + kBldConnsOffset + 8u), &connEnd)) {
        return false;
    }
    if (connBegin == 0 && connEnd == 0) return true;
    return IsPointerLikeX64(static_cast<uint64_t>(connBegin)) &&
           connEnd >= connBegin &&
           ((connEnd - connBegin) % kBldConnStride) == 0 &&
           ((connEnd - connBegin) / kBldConnStride) <= kBldMaxConns;
}

bool ViewListScope_IsValidVisibleBuilding(const void* bld)
{
    const uintptr_t addr = reinterpret_cast<uintptr_t>(bld);
    if (!IsPointerLikeX64(static_cast<uint64_t>(addr))) return false;
    if (!CanAccessRegion(addr + OBJ_POS_OFFSET, 12u) ||
        !CanAccessRegion(addr + BLD_IS_DEMOLITION_SITE_OFFSET, 1u)) {
        return false;
    }
    uint64_t typePtr = 0;
    if (CanAccessRegion(addr + kBldTypeOffset, 8u) &&
        SafeReadPod(reinterpret_cast<const void*>(addr + kBldTypeOffset), &typePtr) &&
        typePtr != 0 && !IsPointerLikeX64(typePtr)) {
        return false;
    }
    return HasValidBuildingConnections(addr);
}

static bool ReadBuildingXZAndDemolish(const void* bld, float* outX, float* outZ, uint8_t* outDemol)
{
    if (!ViewListScope_IsValidVisibleBuilding(bld)) return false;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(bld);
    float pos[3] = {};
    uint8_t demol = 0;
    if (!SafeMemcpyPod(pos, reinterpret_cast<const void*>(addr + OBJ_POS_OFFSET), sizeof(pos)) ||
        !SafeReadPod(reinterpret_cast<const void*>(addr + BLD_IS_DEMOLITION_SITE_OFFSET), &demol)) {
        return false;
    }
    if (!isfinite(pos[0]) || !isfinite(pos[2])) return false;
    *outX = pos[0];
    *outZ = pos[2];
    *outDemol = demol;
    return true;
}

static bool IsLiveNonDemolitionBuilding(const void* bld)
{
    float bx = 0.0f, bz = 0.0f;
    uint8_t demol = 0;
    return ReadBuildingXZAndDemolish(bld, &bx, &bz, &demol) && demol == 0;
}

static bool ContainsBuildingPtr(const __int64* list, size_t count, __int64 target)
{
    for (size_t i = 0; i < count; ++i) {
        if (list[i] == target) return true;
    }
    return false;
}

bool ViewListScope_ShouldIncludePlacementBuilding(
    const void* bld, float minX, float minZ, float maxX, float maxZ,
    int twoStatesOwner, bool (*canBuildAtFn)(float, float, int))
{
    float bx = 0.0f, bz = 0.0f;
    uint8_t demol = 0;
    if (!ReadBuildingXZAndDemolish(bld, &bx, &bz, &demol) || demol != 0) {
        return false;
    }
    if (bx < minX || bx > maxX || bz < minZ || bz > maxZ) {
        return false;
    }
    if (twoStatesOwner == 1 || twoStatesOwner == 2) {
        const bool allowed = canBuildAtFn ? canBuildAtFn(bx, bz, twoStatesOwner)
                                          : TwoStates_CanBuildAt(bx, bz, twoStatesOwner);
        if (!allowed) return false;
    }
    return true;
}

size_t ViewListScope_FilterPlacementBuildings(
    const __int64* buildings, size_t count,
    float minX, float minZ, float maxX, float maxZ,
    int twoStatesOwner, __int64* outSelected, size_t maxOut,
    bool (*canBuildAtFn)(float, float, int))
{
    if (!buildings || !outSelected || count == 0 || maxOut == 0) return 0;
    size_t written = 0;
    for (size_t i = 0; i < count && written < maxOut; ++i) {
        const __int64 ptr = buildings[i];
        if (ContainsBuildingPtr(outSelected, written, ptr)) continue;
        const void* bld = reinterpret_cast<const void*>(ptr);
        if (ViewListScope_ShouldIncludePlacementBuilding(bld, minX, minZ, maxX, maxZ, twoStatesOwner, canBuildAtFn)) {
            outSelected[written++] = ptr;
        }
    }
    return written;
}

static bool ShouldIncludeCablewayBuilding(const void* bld, int twoStatesOwner)
{
    const uintptr_t addr = reinterpret_cast<uintptr_t>(bld);
    if (!CanAccessRegion(addr + OBJ_POS_OFFSET, 12u)) return false;
    float pos[3] = {};
    if (!SafeMemcpyPod(pos, reinterpret_cast<const void*>(addr + OBJ_POS_OFFSET), sizeof(pos))) return false;
    if (!isfinite(pos[0]) || !isfinite(pos[2])) return false;
    return TwoStates_CanBuildAt(pos[0], pos[2], twoStatesOwner);
}

static bool ReadHeader(__int64 header, __int64* b, __int64* e, __int64* c)
{
    __try {
        *b = *(__int64*)header;
        *e = *(__int64*)(header + 8);
        *c = *(__int64*)(header + 16);
        return (!*b && !*e && !*c) || (*b && *e >= *b && *c >= *e && !((*e - *b) & 7) && !((*c - *b) & 7));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// End first, so a reader between the writes sees an empty list, never a
// begin past its end.
static void WriteHeader(__int64 header, __int64 b, __int64 e, __int64 c)
{
    __try {
        *(volatile __int64*)(header + 8) = *(volatile __int64*)header;
        *(volatile __int64*)header = b;
        *(volatile __int64*)(header + 16) = c;
        *(volatile __int64*)(header + 8) = e;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

static bool SortedHas(const std::vector<__int64>& v, __int64 ptr)
{
    return std::binary_search(v.begin(), v.end(), ptr);
}

static bool WasInWhole(__int64 ptr)
{
    return SortedHas(g_whole, ptr);
}

// Compacts this PC's own list to the elements still in g_whole; new size.
static long long FilterOwn(__int64 begin, __int64 end)
{
    long long kept = 0;
    __try {
        __int64* p = (__int64*)begin;
        long long n = (end - begin) / 8;
        for (long long i = 0; i < n; i++)
            if (WasInWhole(p[i])) p[kept++] = p[i];
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return kept;
}

static bool KeepSortedSnapshot(std::vector<__int64>& outSorted, __int64 vecHeader, long long count)
{
    outSorted.resize(count > 0 ? (size_t)count : 0);
    if (count > 0 && !CopyVectorAt(vecHeader, outSorted.data(), count)) return false;
    std::sort(outSorted.begin(), outSorted.end());
    return true;
}

static void RestoreSingleListSwap(ListSwap& s, const __int64* keptItems, long long keptCount,
                                  const std::vector<__int64>& added,
                                  bool currentOk, __int64 cb, __int64 cc,
                                  AllocateFn allocate, ReleaseFn release)
{
    long long room = s.begin ? (s.cap - s.begin) / 8 : 0;
    long long total = keptCount + (long long)added.size();
    if (!added.empty() && total > room) {
        size_t want = (size_t)total + LIST_SLACK;
        __int64 grown = (__int64)allocate(want, 8);
        if (grown) {
            if (keptCount > 0 && keptItems) memcpy((void*)grown, keptItems, (size_t)keptCount * 8);
            if (s.begin) release((void*)s.begin, (size_t)room, 8);
            s.begin = grown;
            s.cap = grown + (__int64)want * 8;
            room = (long long)want;
        }
    } else if (s.begin && keptCount > 0 && keptItems && (const void*)s.begin != (const void*)keptItems) {
        memcpy((void*)s.begin, keptItems, (size_t)keptCount * 8);
    }
    long long finalCount = keptCount;
    if (total <= room && s.begin) {
        if (!added.empty()) memcpy((void*)(s.begin + keptCount * 8), added.data(), added.size() * 8);
        finalCount = total;
    } else if (!s.begin) {
        finalCount = 0;
    }
    WriteHeader(s.header, s.begin, s.begin + finalCount * 8, s.cap);
    // Free the scope buffer (ours, or one the engine grew it into after releasing ours).
    if (currentOk && cb && cb != s.begin) {
        release((void*)cb, (size_t)((cc - cb) / 8), 8);
    }
}

static void AppendUniqueNewPointers(const __int64* begin, const __int64* end,
                                    const std::vector<__int64>& sortedBefore,
                                    std::vector<__int64>& outAdded)
{
    if (!begin || !end || end <= begin) return;
    const size_t n = static_cast<size_t>(end - begin);
    for (size_t i = 0; i < n; ++i) {
        const __int64 p = begin[i];
        if (!p || SortedHas(sortedBefore, p)) continue;
        if (std::find(outAdded.begin(), outAdded.end(), p) == outAdded.end()) {
            outAdded.push_back(p);
        }
    }
}

static void RestoreCablewayBuildingList(bool haveBldsNow, AllocateFn allocate, ReleaseFn release)
{
    if (!g_cabScope.active) return;
    __int64 cb = 0, ce = 0, cc = 0;
    const bool current = ReadHeader(g_cabScope.swap.header, &cb, &ce, &cc);
    std::vector<__int64> keptCab;
    if (g_cabScope.swap.begin && g_cabScope.swap.end > g_cabScope.swap.begin) {
        const size_t origN = (size_t)((g_cabScope.swap.end - g_cabScope.swap.begin) / 8);
        std::vector<__int64> origCab(origN);
        if (CopyVectorAt((__int64)&g_cabScope.swap.begin, origCab.data(), (long long)origN)) {
            for (__int64 b : origCab) {
                const bool removedFromWorld = haveBldsNow && SortedHas(g_bldsBefore, b) && !WasInWhole(b);
                if (b && !removedFromWorld) keptCab.push_back(b);
            }
        }
    }
    std::vector<__int64> addedCab;
    if (current && cb && ce > cb && CanAccessRegion((uintptr_t)cb, (size_t)(ce - cb))) {
        AppendUniqueNewPointers((const __int64*)cb, (const __int64*)ce, g_cabScope.before, addedCab);
    }
    RestoreSingleListSwap(g_cabScope.swap, keptCab.data(), (long long)keptCab.size(),
                          addedCab, current, cb, cc, allocate, release);
    g_cabScope.active = false;
    g_cabScope.before.clear();
}

static long long FilterOwnVisibleBuildings(__int64 begin, __int64 end)
{
    if (!begin || end <= begin || !CanAccessRegion((uintptr_t)begin, (size_t)(end - begin))) return 0;
    __int64* p = (__int64*)begin;
    const size_t n = (size_t)((end - begin) / 8);
    size_t kept = 0;
    for (size_t i = 0; i < n; ++i) {
        const __int64 cur = p[i];
        if (!WasInWhole(cur) || !IsLiveNonDemolitionBuilding((const void*)cur)) continue;
        if (!ContainsBuildingPtr(p, kept, cur)) p[kept++] = cur;
    }
    return (long long)kept;
}

size_t ViewListScope_SanitizeWorldVisibleBuildings(__int64 worldPtr)
{
    if (!worldPtr || !CanAccessRegion((uintptr_t)(worldPtr + WORLD_VISIBLE_BLDS_OFFSET), 24u)) return 0;
    const __int64 header = worldPtr + WORLD_VISIBLE_BLDS_OFFSET;
    __int64 b = 0, e = 0, c = 0;
    if (!ReadHeader(header, &b, &e, &c) || !b || e <= b) return 0;
    const size_t n = (size_t)((e - b) / 8);
    if (n > 65536u || !CanAccessRegion((uintptr_t)b, n * 8u)) return 0;

    __int64* items = (__int64*)b;
    size_t kept = 0;
    for (size_t i = 0; i < n; ++i) {
        const __int64 ptr = items[i];
        if (!IsLiveNonDemolitionBuilding((const void*)ptr)) continue;
        if (!ContainsBuildingPtr(items, kept, ptr)) items[kept++] = ptr;
    }
    if (kept < n) {
        *(volatile __int64*)(header + 8) = b + (__int64)(kept * 8u);
    }
    return n - kept;
}

static void RestoreVisibleBuildingList(const std::vector<__int64>& rawBldsNow, bool haveBldsNow,
                                       AllocateFn allocate, ReleaseFn release)
{
    if (!g_visScope.active) return;
    __int64 cb = 0, ce = 0, cc = 0;
    const bool current = ReadHeader(g_visScope.swap.header, &cb, &ce, &cc);
    const long long kept = haveBldsNow ? FilterOwnVisibleBuildings(g_visScope.swap.begin, g_visScope.swap.end) : 0;
    std::vector<__int64> addedVis;
    if (haveBldsNow && !rawBldsNow.empty()) {
        for (__int64 p : rawBldsNow) {
            if (!p || SortedHas(g_bldsBefore, p) || !IsLiveNonDemolitionBuilding((const void*)p)) continue;
            if (!ContainsBuildingPtr((const __int64*)g_visScope.swap.begin, (size_t)kept, p) &&
                std::find(addedVis.begin(), addedVis.end(), p) == addedVis.end()) {
                addedVis.push_back(p);
            }
        }
    }
    RestoreSingleListSwap(g_visScope.swap, (const __int64*)g_visScope.swap.begin, kept,
                          addedVis, current, cb, cc, allocate, release);
    g_visScope.active = false;
    g_visScope.before.clear();
}

static bool ReadWorldPtrVecChecked(__int64 headerAddr, std::vector<__int64>& out)
{
    const long long count = VectorCountAt(headerAddr);
    if (count < 0 || count > 200000) return false;
    out.resize(static_cast<size_t>(count));
    return count == 0 || CopyVectorAt(headerAddr, out.data(), count);
}

static void AppendUniqueStructurePtrs(const std::vector<__int64>& src,
                                      const std::vector<__int64>* skipSorted,
                                      std::vector<__int64>& outOrdered)
{
    const size_t tailBase = outOrdered.size();
    for (__int64 p : src) {
        if (!p) continue;
        if (skipSorted && SortedHas(*skipSorted, p)) continue;
        if (!ContainsBuildingPtr(outOrdered.data() + tailBase, outOrdered.size() - tailBase, p)) {
            outOrdered.push_back(p);
        }
    }
}

static bool CollectWorldStructuresUnion(__int64 world, std::vector<__int64>& outOrdered,
                                        std::vector<__int64>& outSorted)
{
    std::vector<__int64> rawBlds, rawCons;
    if (!ReadWorldPtrVecChecked(world + WORLD_BUILDINGS_OFFSET, rawBlds) ||
        !ReadWorldPtrVecChecked(world + WORLD_CONSTRUCTIONS_OFFSET, rawCons)) {
        outOrdered.clear();
        outSorted.clear();
        return false;
    }
    outSorted = rawBlds;
    std::sort(outSorted.begin(), outSorted.end());
    outSorted.erase(std::unique(outSorted.begin(), outSorted.end()), outSorted.end());

    outOrdered.clear();
    outOrdered.reserve(rawBlds.size() + rawCons.size());
    if (outSorted.size() == rawBlds.size() && (outSorted.empty() || outSorted.front() != 0)) {
        outOrdered = rawBlds;
    } else {
        AppendUniqueStructurePtrs(rawBlds, nullptr, outOrdered);
    }
    const size_t beforeCons = outOrdered.size();
    AppendUniqueStructurePtrs(rawCons, &outSorted, outOrdered);
    if (outOrdered.size() != beforeCons) {
        outSorted = outOrdered;
        std::sort(outSorted.begin(), outSorted.end());
    }
    return true;
}

static bool IsStructureWithinPlacementBox(const void* bld, const float box[4])
{
    float bx = 0.0f, bz = 0.0f;
    uint8_t demol = 0;
    if (!ReadBuildingXZAndDemolish(bld, &bx, &bz, &demol)) return false;
    return bx >= box[0] && bx <= box[2] && bz >= box[1] && bz <= box[3];
}

static void SaveAndApplyPlacementOverlapVisibility(const std::vector<__int64>& structures,
                                                   const float box[4])
{
    g_placementSaved.savedVis.clear();
    for (__int64 ptr : structures) {
        if (!IsStructureWithinPlacementBox(reinterpret_cast<const void*>(ptr), box)) continue;
        const uintptr_t visAddr = static_cast<uintptr_t>(ptr) + BLD_RENDER_VISIBLE_OFFSET;
        uint8_t origVis = 0;
        if (!CanAccessRegion(visAddr, 1u) ||
            !SafeReadPod(reinterpret_cast<const void*>(visAddr), &origVis)) {
            continue;
        }
        g_placementSaved.savedVis.push_back({ ptr, origVis });
        const uint8_t one = 1u;
        (void)SafeWritePod(reinterpret_cast<void*>(visAddr), one);
    }
}

static void RestorePlacementOverlapVisibility(bool haveStructuresNow)
{
    if (g_placementSaved.savedVis.empty()) return;
    if (haveStructuresNow) {
        for (const PlacementSavedVisEntry& entry : g_placementSaved.savedVis) {
            if (!entry.ptr || !WasInWhole(entry.ptr)) continue;
            const uintptr_t visAddr = static_cast<uintptr_t>(entry.ptr) + BLD_RENDER_VISIBLE_OFFSET;
            if (CanAccessRegion(visAddr, 1u)) {
                (void)SafeWritePod(reinterpret_cast<void*>(visAddr), entry.orig115A);
            }
        }
    }
    g_placementSaved.savedVis.clear();
}

static void RestorePlacementBuildingLists(AllocateFn allocate, ReleaseFn release)
{
    if (!g_visScope.active && !g_cabScope.active && g_placementSaved.savedVis.empty()) {
        g_bldsBefore.clear();
        return;
    }
    const __int64 world = (__int64)(g_exeBase + WORLD_THIS_RVA);
    std::vector<__int64> rawStructuresNow;
    const bool haveStructuresNow = CollectWorldStructuresUnion(world, rawStructuresNow, g_whole);

    RestorePlacementOverlapVisibility(haveStructuresNow);
    RestoreCablewayBuildingList(haveStructuresNow, allocate, release);
    RestoreVisibleBuildingList(rawStructuresNow, haveStructuresNow, allocate, release);

    g_bldsBefore.clear();
    g_whole.clear();
}

static void RestoreAll()
{
    AllocateFn allocate = (AllocateFn)(g_exeBase + GAME_ALLOCATE_RVA);
    ReleaseFn release = (ReleaseFn)(g_exeBase + GAME_RELEASE_RVA);
    RestorePlacementBuildingLists(allocate, release);

    for (int i = g_netCount - 1; i >= 0; i--) {
        NetScope& n = g_nets[i];
        long long count = VectorCountAt(n.network + NET_WHOLE_OFFSET);
        g_whole.resize(count > 0 ? (size_t)count : 0);
        bool haveWhole = count >= 0 && (count == 0 || CopyVectorAt(n.network + NET_WHOLE_OFFSET, g_whole.data(), count));
        std::sort(g_whole.begin(), g_whole.end());
        std::vector<__int64> added;
        if (haveWhole) {
            for (__int64 e : g_whole) {
                if (!SortedHas(n.before, e)) added.push_back(e);
            }
        }
        for (int k = n.swapped - 1; k >= 0; k--) {
            ListSwap& s = n.lists[k];
            __int64 cb = 0, ce = 0, cc = 0;
            bool current = ReadHeader(s.header, &cb, &ce, &cc);
            long long kept = haveWhole ? FilterOwn(s.begin, s.end) : 0;
            RestoreSingleListSwap(s, (const __int64*)s.begin, kept, added, current, cb, cc, allocate, release);
        }
        n.swapped = 0;
        n.before.clear();
    }
    g_netCount = 0;
    g_whole.clear();
}

static bool SwapSingleNetworkManager(__int64 network, const float box[4],
                                     AllocateFn allocate, ReleaseFn release)
{
    if (!network || AlreadySwappedNetwork(network) || !CanAccessNetworkViewLists(network) ||
        g_netCount >= ROAD_SYNC_MAX_NETS) {
        return true;
    }
    const long long whole = VectorCountAt(network + NET_WHOLE_OFFSET);
    if (whole < 0) return false;
    NetScope& n = g_nets[g_netCount++];
    n.network = network;
    n.swapped = 0;
    if (!KeepSortedSnapshot(n.before, network + NET_WHOLE_OFFSET, whole)) return false;
    static const __int64 kLists[2] = { NET_VIEW_OFFSET, NET_SECOND_OFFSET };
    long long sel = 0;
    for (int k = 0; k < 2; k++) {
        ListSwap& s = n.lists[k];
        s.header = network + kLists[k];
        if (!ReadHeader(s.header, &s.begin, &s.end, &s.cap)) return false;
        s.bufCount = (size_t)whole + LIST_SLACK;
        s.buf = (__int64)allocate(s.bufCount, 8);
        if (!s.buf) return false;
        if (k == 0) {
            sel = SelectEdges(network, box, (__int64*)s.buf, whole);
            if (sel > 1) ViewListScope_SortEdgesCanonical((__int64*)s.buf, (size_t)sel);
        } else {
            memcpy((void*)s.buf, (const void*)n.lists[0].buf, (size_t)sel * 8);
        }
        if (sel < 0) {
            release((void*)s.buf, s.bufCount, 8);
            return false;
        }
        WriteHeader(s.header, s.buf, s.buf + sel * 8, s.buf + (__int64)s.bufCount * 8);
        n.swapped++;
    }
    return true;
}

static bool SwapWorldBuildingVector(WorldVecScope& scope, __int64 headerAddr,
                                    const __int64* selected, size_t selCount,
                                    AllocateFn allocate)
{
    scope.swap.header = headerAddr;
    if (!ReadHeader(headerAddr, &scope.swap.begin, &scope.swap.end, &scope.swap.cap)) {
        return false;
    }
    scope.swap.bufCount = selCount + LIST_SLACK;
    scope.swap.buf = (__int64)allocate(scope.swap.bufCount, 8);
    if (!scope.swap.buf) return false;
    if (selCount > 0 && selected) {
        memcpy((void*)scope.swap.buf, selected, selCount * 8);
    }
    WriteHeader(headerAddr, scope.swap.buf,
                scope.swap.buf + (__int64)selCount * 8,
                scope.swap.buf + (__int64)scope.swap.bufCount * 8);
    scope.active = true;
    return true;
}

static bool SwapPlacementBuildingLists(__int64 world, const float box[4], int twoStatesOwner,
                                       AllocateFn allocate)
{
    std::vector<__int64> rawStructures;
    if (!CollectWorldStructuresUnion(world, rawStructures, g_bldsBefore)) {
        return false;
    }

    std::vector<__int64> selVis(rawStructures.size());
    const size_t selVisCount = rawStructures.empty()
        ? 0
        : ViewListScope_FilterPlacementBuildings(rawStructures.data(), rawStructures.size(),
                                                 box[0], box[1], box[2], box[3],
                                                 twoStatesOwner, selVis.data(), selVis.size(), nullptr);
    if (!SwapWorldBuildingVector(g_visScope, world + WORLD_VISIBLE_BLDS_OFFSET,
                                 selVis.data(), selVisCount, allocate)) {
        return false;
    }

    if (twoStatesOwner == 1 || twoStatesOwner == 2) {
        const __int64 cabHdr = world + WORLD_CABLEWAY_BLDS_OFFSET;
        const long long cabCount = VectorCountAt(cabHdr);
        if (cabCount < 0) return false;
        std::vector<__int64> rawCab(cabCount > 0 ? (size_t)cabCount : 0);
        if (cabCount > 0 && !CopyVectorAt(cabHdr, rawCab.data(), cabCount)) return false;
        g_cabScope.before = rawCab;
        std::sort(g_cabScope.before.begin(), g_cabScope.before.end());

        std::vector<__int64> selCab;
        selCab.reserve(rawCab.size());
        for (__int64 b : rawCab) {
            if (ShouldIncludeCablewayBuilding(reinterpret_cast<const void*>(b), twoStatesOwner)) {
                selCab.push_back(b);
            }
        }
        if (!SwapWorldBuildingVector(g_cabScope, cabHdr, selCab.data(), selCab.size(), allocate)) {
            return false;
        }
    }

    SaveAndApplyPlacementOverlapVisibility(rawStructures, box);
    return true;
}

static void ApplyNestedPlacementBuildingsIfNeeded(const float box[4], int twoStatesOwner)
{
    if (g_visScope.active || !g_exeBase) return;
    const __int64 world = (__int64)(g_exeBase + WORLD_THIS_RVA);
    AllocateFn allocate = (AllocateFn)(g_exeBase + GAME_ALLOCATE_RVA);
    ReleaseFn release = (ReleaseFn)(g_exeBase + GAME_RELEASE_RVA);
    if (!SwapPlacementBuildingLists(world, box, twoStatesOwner, allocate)) {
        RestorePlacementBuildingLists(allocate, release);
        (void)ViewListScope_SanitizeWorldVisibleBuildings(world);
    }
}

static bool ViewListScope_BeginImpl(float minX, float minZ, float maxX, float maxZ,
                                    bool includePlacementBlds, int twoStatesOwner)
{
    float box[4] = { minX, minZ, maxX, maxZ };
    if (g_depth > 0) {
        if (includePlacementBlds) ApplyNestedPlacementBuildingsIfNeeded(box, twoStatesOwner);
        g_depth++;
        return true;
    }
    if (!g_exeBase) return false;
    __int64 world = (__int64)(g_exeBase + WORLD_THIS_RVA);
    if (!TakeLock()) {
        if (includePlacementBlds && RendererLock() == nullptr) {
            (void)ViewListScope_SanitizeWorldVisibleBuildings(world);
        }
        return false;
    }
    AllocateFn allocate = (AllocateFn)(g_exeBase + GAME_ALLOCATE_RVA);
    ReleaseFn release = (ReleaseFn)(g_exeBase + GAME_RELEASE_RVA);
    g_netCount = 0;
    g_visScope.active = false;
    g_cabScope.active = false;
    g_placementSaved.savedVis.clear();
    bool ok = true;
    for (int c = 0; c < ROAD_SYNC_CATEGORY_COUNT && ok; c++) {
        const RoadSyncCategoryInfo* info = RoadSync_GetCategoryInfo(c);
        __int64 network = 0;
        if (info && !SafeReadPod((const void*)(world + info->managerOffset), &network)) {
            network = 0;
        }
        ok = SwapSingleNetworkManager(network, box, allocate, release);
    }
    if (ok) {
        __int64 secondRailNet = 0;
        if (SafeReadPod((const void*)(world + SECOND_RAIL_NETWORK_OFFSET), &secondRailNet) && secondRailNet) {
            ok = SwapSingleNetworkManager(secondRailNet, box, allocate, release);
        }
    }
    if (ok) {
        __int64 airtaxiNet = 0;
        if (SafeReadPod((const void*)(world + WORLD_AIRTAXI_MGR_OFFSET), &airtaxiNet) && airtaxiNet) {
            ok = SwapSingleNetworkManager(airtaxiNet, box, allocate, release);
        }
    }
    if (ok && includePlacementBlds) {
        ok = SwapPlacementBuildingLists(world, box, twoStatesOwner, allocate);
    }
    if (ok) {
        (void)RoadSync_EmptyAllShortlists(world);
    }
    if (!ok) {
        RestoreAll();
        if (includePlacementBlds) (void)ViewListScope_SanitizeWorldVisibleBuildings(world);
        LeaveCriticalSection(g_rendererLock);
        g_rendererLock = nullptr;
        return false;
    }
    g_depth = 1;
    return true;
}

bool ViewListScope_Begin(float minX, float minZ, float maxX, float maxZ)
{
    return ViewListScope_BeginImpl(minX, minZ, maxX, maxZ, false, 0);
}

bool ViewListScope_BeginPlacement(float minX, float minZ, float maxX, float maxZ, int twoStatesOwner)
{
    return ViewListScope_BeginImpl(minX, minZ, maxX, maxZ, true, twoStatesOwner);
}

void ViewListScope_End()
{
    if (g_depth <= 0) return;
    if (--g_depth > 0) return;
    RestoreAll();
    if (g_rendererLock) LeaveCriticalSection(g_rendererLock);
    g_rendererLock = nullptr;
}
