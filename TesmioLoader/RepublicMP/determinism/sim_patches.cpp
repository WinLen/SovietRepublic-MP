// SPDX-License-Identifier: GPL-3.0-only
// See sim_patches.h.
#include "sim_patches.h"
#include "../lockstep/commands.h"
#include "../world_sync/local_builds.h"
#include "../world_sync/networks/road_sync.h"
#include "../lockstep/purchase.h"
#include "../lockstep/route_tools.h"
#include "../lockstep/game_calls.h"
#include "../lockstep/vehicle_switches.h"
#include "../lockstep/building_switches.h"
#include "../lockstep/brush_tools.h"
#include "../lockstep/hover_tools.h"
#include "../lockstep/cargo_settings.h"
#include "../lockstep/source_slots.h"
#include "../world_sync/terrain/terrain_hook.h"
#include "../session/save_sync.h"
#include "../session/two_states.h"
#include "../ui/lang.h"
#include "../ui/native_menu.h"
#include "determinism.h"
#include "held_frame.h"
#include "../core/safe_mem.h"
#include "../core/engine_rva.h"
#include <string.h>
#include <intrin.h>
#include <limits.h>
#include <vector>
#include <algorithm>
#include <functional>
#include <atomic>
#include <math.h>

#define WORLD_RVA 0xA1EF20

void SimPatches_Bind(const TsmHost* host)
{
    TsmBind(host);
}

// ---------------------------------------------------------------------------
// Byte patches
// ---------------------------------------------------------------------------

struct DetPatch {
    unsigned int rva;
    unsigned char size;
    unsigned char original[32];
    unsigned char patch[32];
    const char* what;
};

#define NOP2 0x66, 0x90
#define NOP5 0x0f, 0x1f, 0x44, 0x00, 0x00
#define NOP6 0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00
#define NOP8 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00
#define NOP21 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, \
              0x90, 0x90, 0x90, 0x90
#define NOP23 NOP21, 0x90, 0x90

static const DetPatch kPatches[] = {
    { 0x6d8f25, 26, { 0x80, 0xbb, 0x18, 0x14, 0x00, 0x00, 0x00, 0x0f, 0x84, 0xe6, 0x08, 0x00, 0x00, 0x80, 0xbb, 0x19, 0x14, 0x00, 0x00, 0x00, 0x0f, 0x85, 0xd9, 0x08, 0x00, 0x00 }, { 0xe9, 0xee, 0x08, 0x00, 0x00, NOP21 }, "vehicle became visible (6d89b0)" },
    { 0x6df912, 28, { 0x41, 0x80, 0xbf, 0x18, 0x14, 0x00, 0x00, 0x00, 0x0f, 0x84, 0xc2, 0x03, 0x00, 0x00, 0x41, 0x80, 0xbf, 0x19, 0x14, 0x00, 0x00, 0x00, 0x0f, 0x85, 0xb4, 0x03, 0x00, 0x00 }, { 0xe9, 0xcb, 0x03, 0x00, 0x00, NOP23 }, "vehicle became visible (6daec0)" },
    { 0x6e3131, 6, { 0x0f, 0x85, 0x0d, 0x01, 0x00, 0x00 }, { 0xe9, 0x0e, 0x01, 0x00, 0x00, 0x90 }, "road vehicle placement (6e2bb0)" },
    { 0x6e19a0, 6, { 0x0f, 0x85, 0x16, 0x01, 0x00, 0x00 }, { 0xe9, 0x17, 0x01, 0x00, 0x00, 0x90 }, "rail vehicle placement (6e13b0)" },
    { 0x69f1dc, 7, { 0x0f, 0xb6, 0x83, 0x18, 0x14, 0x00, 0x00 }, { 0x31, 0xc0, NOP5 }, "vehicle checked flag" },
    { 0x69fa21, 2, { 0x74, 0x0f }, { 0xeb, 0x0f }, "docked rail wagon: camera-visible parent step" },
    { 0x56f016, 2, { 0x75, 0x10 }, { NOP2 }, "road sign zones" },
    { 0x1557E7, 20, { 0xf3, 0x0f, 0x11, 0x80, 0x5c, 0x11, 0x00, 0x00, 0x48, 0x8b, 0x44, 0x24, 0x40, 0xc6, 0x80, 0x5a, 0x11, 0x00, 0x00, 0x01 }, { 0xc7, 0x80, 0x5c, 0x11, 0x00, 0x00, 0x00, 0x50, 0xc3, 0x47, 0xc6, 0x80, 0x5a, 0x11, 0x00, 0x00, 0x00, 0x0f, 0x1f, 0x00 }, "building pass: off-camera flags on the visible branch" },
    { 0x1741E6, 13, { 0x80, 0xbf, 0x5a, 0x11, 0x00, 0x00, 0x00, 0x0f, 0x84, 0x89, 0x01, 0x00, 0x00 }, { 0xe9, 0x1d, 0x00, 0x00, 0x00, NOP8 }, "construction update: every site as one on the camera" },
    { 0x138c2, 5, { 0xe8, 0x79, 0xa9, 0x68, 0x00 }, { NOP5 }, "follow camera: train head" },
    { 0x138f7, 5, { 0xe8, 0x44, 0xa9, 0x68, 0x00 }, { NOP5 }, "follow camera: wagon" },
    { 0x1392d, 5, { 0xe8, 0x0e, 0xa9, 0x68, 0x00 }, { NOP5 }, "follow camera: vehicle" },
    { 0x139a2, 5, { 0xe8, 0x99, 0xa8, 0x68, 0x00 }, { NOP5 }, "ride camera: vehicle" },
    { 0x41e0ef, 2, { 0x75, 0x29 }, { NOP2 }, "follow camera: worker list" },
    { 0x15615e, 2, { 0x74, 0x6a }, { 0xeb, 0x6a }, "building pass: Ctrl+N" },
    { 0x1561de, 6, { 0x0f, 0x84, 0xe2, 0x00, 0x00, 0x00 }, { 0xe9, 0xe3, 0x00, 0x00, 0x00, 0x90 }, "building pass: Ctrl+M" },
    { 0x6d1bdc, 6, { 0x0f, 0x85, 0x83, 0x38, 0x00, 0x00 }, { NOP6 }, "vehicle routine: T" },
    { 0x334a7a, 6, { 0x0f, 0x84, 0x06, 0x01, 0x00, 0x00 }, { 0xe9, 0x07, 0x01, 0x00, 0x00, 0x90 }, "Late body: H (networks)" },
    { 0x334c03, 2, { 0x74, 0x48 }, { 0xeb, 0x48 }, "Late body: H (cursor)" },
    { 0x76f383, 6, { 0x0f, 0x84, 0x2b, 0x01, 0x00, 0x00 }, { 0xe9, 0x2c, 0x01, 0x00, 0x00, 0x90 }, "school window: Ctrl list cleanup" },
    { 0x165195, 2, { 0x74, 0x6f }, { 0xeb, 0x6f }, "car building: Ctrl+I list cleanup" },
    { 0x1d63fb, 2, { 0x74, 0x21 }, { 0xeb, 0x21 }, "depot: E+L+C slot word" },
    { 0x32b3bb, 2, { 0x74, 0x41 }, { 0xeb, 0x41 }, "Early: K (the agents' debug branch)" },
    // 0x8742F3 sits right after camera-independent indoor ([rbx+0x2C]!=0 -> 0x874341) and post-shift rest
    // ([rbx+0x10]>0.0f -> 0x874341) checks, bypassing all +0x38/+0x40/+0x598 camera-visibility gates while
    // keeping ~85% indoor/resting citizens on the deterministic 3*dt staggered lists (0x9E0400 zeroed on load).
    { 0x8742f3, 7, { 0x48, 0x8b, 0x53, 0x38, 0x48, 0x85, 0xd2 }, { 0xe9, 0xe2, 0x00, 0x00, 0x00, NOP2 }, "agents: every one on the every-frame list" },
    { 0x12411, 2, { 0x74, 0x5a }, { 0xeb, 0x5a }, "render: debug calendar keys" },
    { 0x1b1e03, 2, { 0x74, 0x13 }, { 0xeb, 0x13 }, "building consume: LCtrl+Numpad5 debug 5x" },
    { 0x155559, 2, { 0x74, 0x1a }, { 0xeb, 0x1a }, "building pass: selected tool" },
    { 0x69BF35, 2, { 0x74, 0x27 }, { 0xEB, 0x27 }, "farm vehicle camera-distance speed gate" },
    { 0x1EC822, 2, { 0x74, 0x13 }, { 0xEB, 0x13 }, "building cat 6 (1ec7b0): LShift debug skip" },
    { BLD_INIT_VIS_PATCH_RVA, 21, { 0xc6, 0x80, 0x5a, 0x11, 0x00, 0x00, 0x01, 0x48, 0x8b, 0x45, 0x80, 0xc7, 0x80, 0x5c, 0x11, 0x00, 0x00, 0x00, 0x00, 0x20, 0x41 }, { 0xc6, 0x80, 0x5a, 0x11, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x45, 0x80, 0xc7, 0x80, 0x5c, 0x11, 0x00, 0x00, 0x00, 0x50, 0xc3, 0x47 }, "building create/load (0x2D77C0): off-camera +0x115A/+0x115C init" },
    { SEG_SITE_VIS_PATCH_RVA, 14,
      { 0x0f, 0xb6, 0x88, 0x78, 0x01, 0x00, 0x00, 0x41, 0x88, 0x8a, 0x5a, 0x11, 0x00, 0x00 },
      { 0x41, 0xc6, 0x82, 0x5a, 0x11, 0x00, 0x00, 0x00, 0x8a, 0x88, 0x78, 0x01, 0x00, 0x00 },
      "building pass: segment construction wrapper off-camera +0x115A" },
};
#define PATCH_COUNT (sizeof(kPatches) / sizeof(kPatches[0]))

static volatile bool g_on = false;     // byte patches written, relays acting
static bool g_refused = false;         // a site didn't match - never tried again
static volatile DWORD g_simThread = 0; // the main thread (Early and Late)

static bool BytesAre(const DetPatch& p, const unsigned char* bytes)
{
    return SafeBytesMatch(g_exeBase + p.rva, bytes, p.size);
}

static void Write(BYTE* at, const unsigned char* bytes, size_t n)
{
    DWORD old;
    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old)) return;
    memcpy(at, bytes, n);
    VirtualProtect(at, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, n);
}

// ---------------------------------------------------------------------------
// Building visibility (GetNode at 13ce50)
// ---------------------------------------------------------------------------
//
// The Early building pass asks the camera's quadtree for a building's node
// and reads its visible byte (+0x25); the visible branch writes the
// building's visibility and distance (+115a/+115c), which decide how often
// its agents update, and pushes the building on the frame's visible list
// (world +11dc0). With this PC's camera those flags put the agents tied to a
// building on the every-frame list (832ae0), ran the building's update every
// tick instead of every third (16e3b0 -> 82e590: citizen targets, positions
// and random draws) and animated it - on that PC only. The branch now stores
// the off-camera values on every PC (the patch at 13cea7, by SoylentGreed)
// but still fills the visible list: the forklift paths' port search reads it
// and finds no port with it empty. The call `call [GetNode]` (6 bytes) is
// still relayed (nop + call) and answers the native node. Segment construction
// wrappers take the same off-camera +0x115A=0 invariant via SEG_SITE_VIS_PATCH_RVA
// (0x1562A3) while preserving cl for world+0x11E78. This PC's view
// for its tools is the preview scope below; the doors the pass no longer
// moves are moved and drawn for this PC by held_frame.cpp.

#define GETNODE_SITE 0x155790
#define GETNODE_IMPORT 0x8B15D0 // the import slot the site calls through
typedef void* (*GetNodeFn)(void* tree, int index);
static const unsigned char kGetNodeOriginal[6] = { 0xff, 0x15, 0x3a, 0xbe, 0x75, 0x00 };

static void* DetGetNode(void* tree, int index)
{
    return (*(GetNodeFn*)(g_exeBase + GETNODE_IMPORT))(tree, index);
}

// ---------------------------------------------------------------------------
// Saplings (2f8e10 from the render thread, 2f8f20 from Late)
// ---------------------------------------------------------------------------
//
// A new planting entry (world+0x11740, 0x34 bytes: name, timer +20, position
// +28) starts growing when 2f8e10 gives its timer 0.001 - called by the
// render routine every fourth rendered frame, so on each PC at its own tick.
// While the layer is on, Late starts the new entries itself right before the
// growth 2f8f20 (every tick, every PC) and queues the forest add, which the
// render thread still makes where it used to (adding trees on the simulation
// thread raced the forest's renderer).

#define SAPLING_START_RVA 0x3173A0
#define SAPLING_GROWTH_RVA 0x3174B0
#define SAPLING_RENDER_CALL 0xAC48
#define SAPLING_LATE_CALL 0x32C1C5
#define SAPLING_ENGINE_RVA 0x9DDC88            // engine object
#define SAPLING_ENGINE_MAP C3D_ENGINE_MAP_OFFSET
#define SAPLING_ENGINE_FOREST C3D_ENGINE_FOREST_OFFSET
#define SAPLING_ADD_IMPORT 0x8B22B0            // C3D_FOREST::EditorAddCursorTreesSoviet
#define SAPLING_LIST WORLD_SAPLING_LIST_BEGIN_OFFSET
#define SAPLING_ENTRY SAPLING_ENTRY_STRIDE
#define SAPLING_TIMER SAPLING_TIMER_OFFSET
#define SAPLING_NAME SAPLING_NAME_BYTES
#define SAPLING_POSITION SAPLING_POS_OFFSET
#define SAPLING_START_BITS 0x3a83126f // 0.001f
static const unsigned char kSaplingRenderOriginal[5] = { 0xe8, 0x53, 0xc7, 0x30, 0x00 };
static const unsigned char kSaplingLateOriginal[5] = { 0xe8, 0xe6, 0xb2, 0xfe, 0xff };
static const unsigned char kRefreshFoliageTreesPrologue[16] = {
    0x48, 0x8B, 0xC4, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x40, 0x48, 0xC7, 0x40, 0xD8, 0xFE, 0xFF, 0xFF
};

typedef void (*SaplingStartFn)(__int64, __int64, __int64, __int64);
typedef void (*SaplingGrowthFn)(__int64 world);
typedef bool (*ForestAddFn)(void* forest, const float* position, char* name);
typedef void (__fastcall* RefreshFoliageGridTreesFn)(void* foliageGrid, const float* pos, float radius);

struct QueuedSapling {
    char name[SAPLING_NAME + 1];
    float position[3];
};
static SRWLOCK g_saplingLock = SRWLOCK_INIT;
static std::vector<QueuedSapling> g_saplingQueue;
static void (*g_testRefreshFoliageFn)(void* grid, const float* pos, float radius) = nullptr;
static bool (*g_testForestAddFn)(void* forest, const float* pos, char* name) = nullptr;

void SimPatches_SetFoliageAndForestOverridesForTest(
    void (*refreshFoliageFn)(void* grid, const float* pos, float radius),
    bool (*forestAddFn)(void* forest, const float* pos, char* name))
{
    g_testRefreshFoliageFn = refreshFoliageFn;
    g_testForestAddFn = forestAddFn;
}

static bool TreesLoaded()
{
    if (g_testForestAddFn != nullptr) return true;
    if (!g_exeBase) return false;
    uintptr_t engine = 0;
    if (!SafeReadPod(g_exeBase + SAPLING_ENGINE_RVA, &engine) || !IsPointerLikeX64(engine)) return false;
    uintptr_t map = 0;
    if (!SafeReadPod((const void*)(engine + SAPLING_ENGINE_MAP), &map) || !IsPointerLikeX64(map)) return false;
    uintptr_t begin = 0, end = 0;
    if (!SafeReadPod((const void*)(map + 0x2f8u), &begin) ||
        !SafeReadPod((const void*)(map + 0x300u), &end)) {
        return false;
    }
    return end > begin && ((end - begin) >> 4) != 0;
}

static bool InvokeRefreshFoliageGridTreesSeh(void* foliageGrid, const float pos[3], float radius)
{
    __try {
        ((RefreshFoliageGridTreesFn)(g_exeBase + REFRESH_FOLIAGE_GRID_TREES_RVA))(foliageGrid, pos, radius);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SimPatches_RefreshFoliageGridTrees(BYTE* world, const float pos[3], float radius)
{
    if (!world || !pos || !isfinite(pos[0]) || !isfinite(pos[1]) || !isfinite(pos[2]) ||
        !isfinite(radius) || radius <= 0.0f) {
        return false;
    }
    void* foliageGrid = nullptr;
    if (!SafeReadPod(world + WORLD_FOLIAGE_GRID_OFFSET, &foliageGrid) || !foliageGrid) return false;
    float p[3] = { pos[0], pos[1], pos[2] };
    if (g_testRefreshFoliageFn != nullptr) {
        g_testRefreshFoliageFn(foliageGrid, p, radius);
        return true;
    }
    if (!g_exeBase || !IsPointerLikeX64((uint64_t)(uintptr_t)foliageGrid) ||
        !TerrainHook_IsCallableEngineRva(REFRESH_FOLIAGE_GRID_TREES_RVA, kRefreshFoliageTreesPrologue)) {
        return false;
    }
    Determinism_PrivateScope privateRng;
    return InvokeRefreshFoliageGridTreesSeh(foliageGrid, p, radius);
}

int SimPatches_PruneSaplingsInRadius(BYTE* world, const float pos[3], float radius)
{
    if (!world || !pos || !isfinite(pos[0]) || !isfinite(pos[2]) || !isfinite(radius) || radius <= 0.0f) {
        return 0;
    }
    BYTE* begin = nullptr;
    BYTE* end = nullptr;
    if (!SafeReadPod(world + WORLD_SAPLING_LIST_BEGIN_OFFSET, &begin) ||
        !SafeReadPod(world + WORLD_SAPLING_LIST_END_OFFSET, &end) ||
        !begin || end <= begin || !IsPointerLikeX64((uint64_t)(uintptr_t)begin)) {
        return 0;
    }
    const size_t totalBytes = (size_t)(end - begin);
    if ((totalBytes % SAPLING_ENTRY) != 0u || (totalBytes / SAPLING_ENTRY) > 65536u) return 0;

    BYTE* writePtr = begin;
    int removed = 0;
    BYTE entryBuf[SAPLING_ENTRY];
    for (BYTE* e = begin; e < end; e += SAPLING_ENTRY) {
        float sPos[3] = {};
        if (!SafeReadPod(e + SAPLING_POSITION, &sPos)) return 0;
        if (isfinite(sPos[0]) && isfinite(sPos[2]) &&
            fabsf(sPos[0] - pos[0]) <= radius && fabsf(sPos[2] - pos[2]) <= radius) {
            ++removed;
            continue;
        }
        if (writePtr != e) {
            if (!SafeMemcpyPod(entryBuf, e, SAPLING_ENTRY) ||
                !SafeMemcpyPod(writePtr, entryBuf, SAPLING_ENTRY)) {
                return removed;
            }
        }
        writePtr += SAPLING_ENTRY;
    }
    if (removed > 0) {
        (void)SafeWritePod(world + WORLD_SAPLING_LIST_END_OFFSET, writePtr);
    }
    return removed;
}

static int CountActiveSaplingsInWorld(const BYTE* world)
{
    if (!world) return 0;
    BYTE* sapBeg = nullptr;
    BYTE* sapEnd = nullptr;
    if (!SafeReadPod(world + WORLD_SAPLING_LIST_BEGIN_OFFSET, &sapBeg) ||
        !SafeReadPod(world + WORLD_SAPLING_LIST_END_OFFSET, &sapEnd) ||
        !sapBeg || sapEnd < sapBeg || !IsPointerLikeX64((uint64_t)(uintptr_t)sapBeg)) {
        return 0;
    }
    const size_t sapBytes = (size_t)(sapEnd - sapBeg);
    if ((sapBytes % SAPLING_ENTRY) != 0u || (sapBytes / SAPLING_ENTRY) > 65536u) return 0;
    return (int)(sapBytes / SAPLING_ENTRY);
}

static int CountAliveTreesInForestType(uintptr_t typeBase, float x, float z, float radius, int* ioTotalAlive)
{
    uintptr_t instBeg = 0, instEnd = 0;
    if (!SafeReadPod((const void*)(typeBase + C3D_FOREST_INST_BEGIN_OFF), &instBeg) ||
        !SafeReadPod((const void*)(typeBase + C3D_FOREST_INST_END_OFF), &instEnd) ||
        !instBeg || instEnd <= instBeg || !IsPointerLikeX64(instBeg)) {
        return 0;
    }
    const uintptr_t instBytes = instEnd - instBeg;
    if ((instBytes % C3D_FOREST_INST_STRIDE) != 0u || (instBytes / C3D_FOREST_INST_STRIDE) > 2000000u) {
        return 0;
    }
    int inRadius = 0;
    for (uintptr_t inst = instBeg; inst < instEnd; inst += C3D_FOREST_INST_STRIDE) {
        uint8_t deleted = 1u;
        if (!SafeReadPod((const void*)(inst + C3D_FOREST_INST_DELETED_OFF), &deleted) || deleted != 0u) {
            continue;
        }
        ++(*ioTotalAlive);
        float pos[3] = {};
        if (SafeReadPod((const void*)inst, &pos) && isfinite(pos[0]) && isfinite(pos[2]) &&
            fabsf(pos[0] - x) <= radius && fabsf(pos[2] - z) <= radius) {
            ++inRadius;
        }
    }
    return inRadius;
}

int SimPatches_CountForestTreesInRadius(float x, float z, float radius,
                                        int* outTotalAliveTrees,
                                        int* outActiveSaplings)
{
    if (outTotalAliveTrees) *outTotalAliveTrees = 0;
    if (outActiveSaplings) *outActiveSaplings = 0;
    if (!g_exeBase || !isfinite(x) || !isfinite(z) || !isfinite(radius) || radius < 0.0f) return 0;

    if (outActiveSaplings) {
        *outActiveSaplings = CountActiveSaplingsInWorld(g_exeBase + WORLD_RVA);
    }

    uintptr_t engine = 0;
    if (!SafeReadPod(g_exeBase + SAPLING_ENGINE_RVA, &engine) || !IsPointerLikeX64(engine)) return 0;
    uintptr_t forest = 0;
    if (!SafeReadPod((const void*)(engine + SAPLING_ENGINE_FOREST), &forest) || !IsPointerLikeX64(forest)) return 0;
    uintptr_t typesBeg = 0, typesEnd = 0;
    if (!SafeReadPod((const void*)(forest + C3D_FOREST_TYPES_BEGIN_OFF), &typesBeg) ||
        !SafeReadPod((const void*)(forest + C3D_FOREST_TYPES_END_OFF), &typesEnd) ||
        !typesBeg || typesEnd <= typesBeg || !IsPointerLikeX64(typesBeg)) {
        return 0;
    }
    const uintptr_t typesBytes = typesEnd - typesBeg;
    if ((typesBytes % C3D_FOREST_TYPE_STRIDE) != 0u || (typesBytes / C3D_FOREST_TYPE_STRIDE) > 512u) return 0;

    int totalAlive = 0;
    int inRadius = 0;
    for (uintptr_t t = typesBeg; t < typesEnd; t += C3D_FOREST_TYPE_STRIDE) {
        inRadius += CountAliveTreesInForestType(t, x, z, radius, &totalAlive);
    }
    if (outTotalAliveTrees) *outTotalAliveTrees = totalAlive;
    return inRadius;
}

static constexpr size_t kMaxForestTypes = 512u;
static constexpr size_t kMaxForestPtrVecEntries = 2000000u;

struct ForestTypeInstSpan {
    uintptr_t beg;
    uintptr_t end;
};

static uintptr_t ResolveSaplingForestPtr()
{
    if (!g_exeBase) return 0u;
    uintptr_t engine = 0u;
    uintptr_t forest = 0u;
    if (!SafeReadPod(g_exeBase + SAPLING_ENGINE_RVA, &engine) || !IsPointerLikeX64(engine)) return 0u;
    if (!SafeReadPod((const void*)(engine + SAPLING_ENGINE_FOREST), &forest) || !IsPointerLikeX64(forest)) return 0u;
    return forest;
}

static size_t SnapshotForestTypeSpans(uintptr_t forest, uintptr_t* outTypesBeg,
                                      ForestTypeInstSpan outSpans[kMaxForestTypes])
{
    if (outTypesBeg) *outTypesBeg = 0u;
    if (!forest || !outSpans) return 0u;
    uintptr_t typesBeg = 0u;
    uintptr_t typesEnd = 0u;
    if (!SafeReadPod((const void*)(forest + C3D_FOREST_TYPES_BEGIN_OFF), &typesBeg) ||
        !SafeReadPod((const void*)(forest + C3D_FOREST_TYPES_END_OFF), &typesEnd) ||
        !typesBeg || typesEnd <= typesBeg || !IsPointerLikeX64(typesBeg)) {
        return 0u;
    }
    const uintptr_t typesBytes = typesEnd - typesBeg;
    if ((typesBytes % C3D_FOREST_TYPE_STRIDE) != 0u) return 0u;
    const size_t count = static_cast<size_t>(typesBytes / C3D_FOREST_TYPE_STRIDE);
    if (count == 0u || count > kMaxForestTypes) return 0u;

    for (size_t i = 0; i < count; ++i) {
        const uintptr_t t = typesBeg + i * C3D_FOREST_TYPE_STRIDE;
        uintptr_t instBeg = 0u;
        uintptr_t instEnd = 0u;
        if (!SafeReadPod((const void*)(t + C3D_FOREST_INST_BEGIN_OFF), &instBeg) ||
            !SafeReadPod((const void*)(t + C3D_FOREST_INST_END_OFF), &instEnd) ||
            !IsPointerLikeX64(instBeg) || instEnd <= instBeg) {
            outSpans[i].beg = 0u;
            outSpans[i].end = 0u;
            continue;
        }
        outSpans[i].beg = instBeg;
        outSpans[i].end = instEnd;
    }
    if (outTypesBeg) *outTypesBeg = typesBeg;
    return count;
}

static bool TryReadNonEmptyForestPtrVec(uintptr_t vecHeaderAddr, uintptr_t* outBeg, uintptr_t* outEnd)
{
    uintptr_t pBeg = 0u;
    uintptr_t pEnd = 0u;
    if (!SafeReadPod((const void*)vecHeaderAddr, &pBeg) ||
        !SafeReadPod((const void*)(vecHeaderAddr + sizeof(uintptr_t)), &pEnd) ||
        !pBeg || pEnd <= pBeg) {
        return false;
    }
    const uintptr_t bytes = pEnd - pBeg;
    if (!IsPointerLikeX64(pBeg) || (bytes % sizeof(uintptr_t)) != 0u ||
        (bytes / sizeof(uintptr_t)) > kMaxForestPtrVecEntries) {
        (void)SafeWritePod((void*)(vecHeaderAddr + sizeof(uintptr_t)), pBeg);
        return false;
    }
    *outBeg = pBeg;
    *outEnd = pEnd;
    return true;
}

static bool IsValidMovedForestInstSpan(uintptr_t oldBeg, uintptr_t oldEnd, uintptr_t newBeg, uintptr_t newEnd)
{
    return newBeg != 0u && newEnd >= newBeg && IsPointerLikeX64(newBeg) &&
           (newEnd - newBeg) >= (oldEnd - oldBeg);
}

static void RebaseOneForestTypePtrVec(uintptr_t vecHeaderAddr, uintptr_t oldBeg, uintptr_t oldEnd,
                                      uintptr_t newBeg, uintptr_t newEnd)
{
    uintptr_t pBeg = 0u;
    uintptr_t pEnd = 0u;
    if (!TryReadNonEmptyForestPtrVec(vecHeaderAddr, &pBeg, &pEnd)) return;
    if (!IsValidMovedForestInstSpan(oldBeg, oldEnd, newBeg, newEnd)) {
        (void)SafeWritePod((void*)(vecHeaderAddr + sizeof(uintptr_t)), pBeg);
        return;
    }
    for (uintptr_t slot = pBeg; slot < pEnd; slot += sizeof(uintptr_t)) {
        uintptr_t ptr = 0u;
        if (!SafeReadPod((const void*)slot, &ptr) || ptr < oldBeg || ptr >= oldEnd ||
            ((ptr - oldBeg) % C3D_FOREST_INST_STRIDE) != 0u ||
            !SafeWritePod((void*)slot, static_cast<uintptr_t>(newBeg + (ptr - oldBeg)))) {
            (void)SafeWritePod((void*)(vecHeaderAddr + sizeof(uintptr_t)), pBeg);
            return;
        }
    }
}

static void RebaseForestSelectedPtrVec(uintptr_t forest, uintptr_t typesBeg, size_t count,
                                        const ForestTypeInstSpan oldSpans[kMaxForestTypes])
{
    const uintptr_t selHeader = forest + C3D_FOREST_SELECTED_BEGIN_OFF;
    uintptr_t selBeg = 0u;
    uintptr_t selEnd = 0u;
    if (!TryReadNonEmptyForestPtrVec(selHeader, &selBeg, &selEnd)) return;

    for (uintptr_t slot = selBeg; slot < selEnd; slot += sizeof(uintptr_t)) {
        uintptr_t ptr = 0u;
        if (!SafeReadPod((const void*)slot, &ptr)) {
            (void)SafeWritePod((void*)(selHeader + sizeof(uintptr_t)), selBeg);
            return;
        }
        size_t matchIdx = count;
        for (size_t i = 0; i < count; ++i) {
            if (oldSpans[i].beg != 0u && ptr >= oldSpans[i].beg && ptr < oldSpans[i].end) {
                matchIdx = i;
                break;
            }
        }
        if (matchIdx >= count || ((ptr - oldSpans[matchIdx].beg) % C3D_FOREST_INST_STRIDE) != 0u) {
            (void)SafeWritePod((void*)(selHeader + sizeof(uintptr_t)), selBeg);
            return;
        }
        const uintptr_t t = typesBeg + matchIdx * C3D_FOREST_TYPE_STRIDE;
        uintptr_t newBeg = 0u;
        uintptr_t newEnd = 0u;
        if (!SafeReadPod((const void*)(t + C3D_FOREST_INST_BEGIN_OFF), &newBeg) ||
            !SafeReadPod((const void*)(t + C3D_FOREST_INST_END_OFF), &newEnd) ||
            !IsValidMovedForestInstSpan(oldSpans[matchIdx].beg, oldSpans[matchIdx].end, newBeg, newEnd)) {
            (void)SafeWritePod((void*)(selHeader + sizeof(uintptr_t)), selBeg);
            return;
        }
        if (newBeg != oldSpans[matchIdx].beg) {
            const uintptr_t rebased = newBeg + (ptr - oldSpans[matchIdx].beg);
            if (!SafeWritePod((void*)slot, rebased)) {
                (void)SafeWritePod((void*)(selHeader + sizeof(uintptr_t)), selBeg);
                return;
            }
        }
    }
}

static void RebaseForestPtrCachesAfterAdd(uintptr_t forest, uintptr_t snapTypesBeg, size_t snapCount,
                                          const ForestTypeInstSpan oldSpans[kMaxForestTypes])
{
    if (!forest || !snapTypesBeg || snapCount == 0u) return;
    uintptr_t curBeg = 0u;
    uintptr_t curEnd = 0u;
    if (!SafeReadPod((const void*)(forest + C3D_FOREST_TYPES_BEGIN_OFF), &curBeg) ||
        !SafeReadPod((const void*)(forest + C3D_FOREST_TYPES_END_OFF), &curEnd) ||
        curBeg != snapTypesBeg || curEnd <= curBeg ||
        ((curEnd - curBeg) % C3D_FOREST_TYPE_STRIDE) != 0u ||
        static_cast<size_t>((curEnd - curBeg) / C3D_FOREST_TYPE_STRIDE) < snapCount) {
        return;
    }

    bool anyMoved = false;
    for (size_t i = 0; i < snapCount; ++i) {
        if (oldSpans[i].beg == 0u || oldSpans[i].end <= oldSpans[i].beg) continue;
        const uintptr_t t = curBeg + i * C3D_FOREST_TYPE_STRIDE;
        uintptr_t newBeg = 0u;
        uintptr_t newEnd = 0u;
        (void)SafeReadPod((const void*)(t + C3D_FOREST_INST_BEGIN_OFF), &newBeg);
        (void)SafeReadPod((const void*)(t + C3D_FOREST_INST_END_OFF), &newEnd);
        if (newBeg == oldSpans[i].beg) continue;

        anyMoved = true;
        RebaseOneForestTypePtrVec(t + C3D_FOREST_VIS_HIGH_BEGIN_OFF, oldSpans[i].beg, oldSpans[i].end, newBeg, newEnd);
        RebaseOneForestTypePtrVec(t + C3D_FOREST_VIS_SHADOW_BEGIN_OFF, oldSpans[i].beg, oldSpans[i].end, newBeg, newEnd);
    }
    if (anyMoved) {
        RebaseForestSelectedPtrVec(forest, curBeg, snapCount, oldSpans);
    }
}

static void InvokeNativeForestAddBatch(void* forest, ForestAddFn add, const QueuedSapling* q, size_t n)
{
    if (!forest || !add || !q || n == 0u) return;
    __try {
        for (size_t i = 0; i < n; i++) {
            QueuedSapling copy = q[i]; // the engine takes a writable name
            add(forest, copy.position, copy.name);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

static void AddToForest(const QueuedSapling* q, size_t n)
{
    if (!q || n == 0) return;
    const uintptr_t forest = ResolveSaplingForestPtr();
    ForestTypeInstSpan oldSpans[kMaxForestTypes] = {};
    uintptr_t snapTypesBeg = 0u;
    const size_t snapCount = forest ? SnapshotForestTypeSpans(forest, &snapTypesBeg, oldSpans) : 0u;

    if (g_testForestAddFn != nullptr) {
        for (size_t i = 0; i < n; ++i) {
            QueuedSapling copy = q[i];
            (void)g_testForestAddFn(reinterpret_cast<void*>(forest), copy.position, copy.name);
        }
        RebaseForestPtrCachesAfterAdd(forest, snapTypesBeg, snapCount, oldSpans);
        return;
    }
    if (!g_exeBase || !forest) return;
    ForestAddFn add = nullptr;
    if (!SafeReadPod(g_exeBase + SAPLING_ADD_IMPORT, &add) || !add) return;
    InvokeNativeForestAddBatch(reinterpret_cast<void*>(forest), add, q, n);
    RebaseForestPtrCachesAfterAdd(forest, snapTypesBeg, snapCount, oldSpans);
}

// 2f8e70..2f8ed5 without the forest add: entries whose timer is 0.0 start.
// Returns how many were started (at most cap are written to out).
#define SAPLING_BATCH 64
static int CollectSaplings(__int64 world, QueuedSapling* out, int cap)
{
    int n = 0;
    __try {
        BYTE* begin = *(BYTE**)(world + SAPLING_LIST);
        BYTE* end = *(BYTE**)(world + SAPLING_LIST + 8);
        if (!begin || end < begin || (end - begin) % SAPLING_ENTRY) return 0;
        for (BYTE* e = begin; e < end && n < cap; e += SAPLING_ENTRY) {
            if (*(float*)(e + SAPLING_TIMER) != 0.0f) continue;
            *(unsigned int*)(e + SAPLING_TIMER) = SAPLING_START_BITS;
            memset(&out[n], 0, sizeof(out[n]));
            memcpy(out[n].name, e, SAPLING_NAME);
            memcpy(out[n].position, e + SAPLING_POSITION, 12);
            n++;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return n;
}

static void DrainPendingSaplingQueueOnSimThread(BYTE* world)
{
    std::vector<QueuedSapling> pending;
    AcquireSRWLockExclusive(&g_saplingLock);
    if (!g_saplingQueue.empty()) pending.swap(g_saplingQueue);
    ReleaseSRWLockExclusive(&g_saplingLock);
    if (pending.empty()) return;
    Determinism_PrivateScope privateRng;
    AddToForest(pending.data(), pending.size());
    for (const QueuedSapling& item : pending) {
        (void)SimPatches_RefreshFoliageGridTrees(world, item.position, 4.0f);
    }
}

static int StartSaplings(__int64 world)
{
    const bool onSimThread = (g_simThread == 0 || GetCurrentThreadId() == g_simThread);
    if (onSimThread) {
        DrainPendingSaplingQueueOnSimThread((BYTE*)world);
    }
    int total = 0;
    QueuedSapling found[SAPLING_BATCH];
    for (int pass = 0; pass < 64; ++pass) {
        int n = CollectSaplings(world, found, SAPLING_BATCH);
        if (!n) break;
        if (onSimThread) {
            // C3D_FOREST::EditorAddCursorTreesSoviet (0x180065090) is pure CPU quadtree + vector insertion
            // (zero D3D11 calls) and the render thread is already parked during Commands_Boundary and HookedLate.
            // Adding synchronously ensures spacing queries (0x318069), SaplingGrowth (0x317679), Woodcutting Posts,
            // foliageGrid pollution shielding (+0x11), and minimized (Minimize=1) windows stay 100% identical.
            Determinism_PrivateScope privateRng;
            AddToForest(found, (size_t)n);
            for (int i = 0; i < n; ++i) {
                (void)SimPatches_RefreshFoliageGridTrees((BYTE*)world, found[i].position, 4.0f);
            }
        } else {
            AcquireSRWLockExclusive(&g_saplingLock);
            g_saplingQueue.insert(g_saplingQueue.end(), found, found + n);
            ReleaseSRWLockExclusive(&g_saplingLock);
        }
        total += n;
        if (n < SAPLING_BATCH) break;
    }
    return total;
}

bool SimPatches_StartQueuedSaplings(__int64 world)
{
    if ((!g_on && g_testForestAddFn == nullptr) || !world || !TreesLoaded()) return false;
    return StartSaplings(world) > 0;
}

bool SimPatches_TestDrainNewSaplings(BYTE* world, void (*addToForestFn)(const char*, const float[3]), bool treesLoaded)
{
    if (!world || !treesLoaded) return false;
    QueuedSapling found[SAPLING_BATCH];
    bool any = false;
    for (int pass = 0; pass < 64; ++pass) {
        int n = CollectSaplings((__int64)world, found, SAPLING_BATCH);
        if (!n) break;
        any = true;
        if (addToForestFn) {
            for (int i = 0; i < n; ++i) {
                addToForestFn(found[i].name, found[i].position);
            }
        }
        if (n < SAPLING_BATCH) break;
    }
    return any;
}

// Late, at its growth call (rcx = world).
static void DetSaplingLate(__int64 world)
{
    if (g_on && Determinism_IsActive() && !Determinism_IsStepFrame()) return;
    if (g_on && GetCurrentThreadId() == g_simThread && TreesLoaded()) (void)StartSaplings(world);
    ((SaplingGrowthFn)(g_exeBase + SAPLING_GROWTH_RVA))(world);
}

// Render routine, at its sapling start call (registers passed through).
static void DetSaplingRender(__int64 a, __int64 b, __int64 c, __int64 d)
{
    if (!g_on) {
        ((SaplingStartFn)(g_exeBase + SAPLING_START_RVA))(a, b, c, d);
        return;
    }
    std::vector<QueuedSapling> work;
    AcquireSRWLockExclusive(&g_saplingLock);
    work.swap(g_saplingQueue);
    ReleaseSRWLockExclusive(&g_saplingLock);
    if (!work.empty()) AddToForest(work.data(), work.size());
}

// ---------------------------------------------------------------------------
// Population count, autosave (Late body 30d1a0)
// ---------------------------------------------------------------------------
//
// The simulation scales by min(1, population / K) (citizen update 256080,
// 2571e0 from the building pass and Late), but the count world+0xc720 is
// written only by the interface, every ~3 game seconds of its own frames.
// While the layer is on the simulation thread writes it itself before Early
// and before Late, with the interface's rule over the citizens +126a8: a
// citizen counts when +71c and +748 are 0 and it is not marked +2d in a
// building whose type has +8e8 set (its assignment's +c8 [+20], else its
// home +20).
//
// A save writes every vehicle and ages it on the way (6c6770 -> 6c1bd0); the
// autosave fires on each PC's own real time (world float +0, accumulated in
// Late). While the layer is on, every Late starts with that timer at 0.

#define LATE_RVA 0x32B8C0
#define POPULATION_OFFSET 0xC7C0
#define CITIZENS_OFFSET 0x12760
#define AUTOSAVE_TIMER_OFFSET 0x0
// push rbp / push r12..r15 / lea rbp,[rsp-2420h]
static const unsigned char kLateExpect[18] = { 0x40, 0x55, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24, 0xE0, 0xDB, 0xFF, 0xFF };
typedef void (*LateFn)(__int64 world);
static LateFn o_late = nullptr;
static volatile int g_lastPopulation = -1;

static volatile bool g_populationLogged = false; // the first recount after Apply goes to the log
static volatile LONG g_populationFaults = 0;

// The interface's rule (31aee1..31b13c). Returns -1 when a read faulted.
static int CountPopulation(__int64 world, int* listed)
{
    *listed = 0;
    __try {
        __int64* begin = *(__int64**)(world + CITIZENS_OFFSET);
        __int64* end = *(__int64**)(world + CITIZENS_OFFSET + 8);
        int n = 0;
        if (begin && end >= begin) {
            *listed = (int)(end - begin);
            for (__int64* it = begin; it < end; ++it) {
                __int64 c = *it;
                if (!c || *(int*)(c + 0x71c) || *(int*)(c + 0x748)) continue;
                __int64 job = *(__int64*)(c + 0xc8);
                __int64 holder = job ? job : c;
                __int64 building = *(__int64*)(holder + 0x20);
                __int64 type = building ? *(__int64*)(building + 0x318) : 0;
                if (type && *(unsigned char*)(type + 0xaf8) == 1 && *(unsigned char*)(holder + 0x2d) == 1) continue;
                n++;
            }
        }
        return n;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

static void RecountPopulation(__int64 world)
{
    int listed = 0;
    int n = CountPopulation(world, &listed);
    int* count = (int*)(world + POPULATION_OFFSET);
    if (!g_populationLogged) {
        g_populationLogged = true;
        Logf("republicmp  SIM_PATCHES: population - the game's %d, recounted %d of %d citizens listed", *count, n, listed);
    }
    if (n < 0) {
        if (InterlockedIncrement(&g_populationFaults) <= 3) Logf("republicmp  SIM_PATCHES: population recount faulted");
        return;
    }
    *count = n;
    g_lastPopulation = n;
}

// Set while Early or Late runs.
static volatile bool g_inPhase = false;
static BYTE g_privateToolSearch[72] = {};
// ---------------------------------------------------------------------------
// This PC's own view for its tools
// ---------------------------------------------------------------------------
//
// Early fills world+11dc0 and building +115a/+115c natively in command
// sessions. Held frames skip Early, so Prepare and Late still need a fresh
// local list for newly placed buildings and camera movement while paused.
// This existing preview scope is limited to those phases; it does not replace
// the native building update or wrap the renderer.
#define VISIBLE_OFFSET 0x11E78
#define ENGINE_RVA 0x9DDC88       // engine object: +1098 models, +f80 map quadtree
#define FRAGMENT_IMPORT 0x8B2008  // a model's fragment
#define BUILDINGS_BEGIN_RVA 0xA30AD8
#define BUILDINGS_END_RVA 0xA30AE0
static BYTE g_privateVisible[24] = {}; // a vector header: begin, end, capacity
static bool g_visibleFresh = false;
// The visible branch also gives a building its camera distance (+115c, from
// C3D_CAMERA::GetZDistance at 13ce9c) and +115a = 1; the hints over the
// buildings (30e653: a transformer's connection points) need a near
// distance. The simulation keeps them off the camera (0 / 100000.0, its agent
// level of detail); this PC's view gets the real ones.
#define CAMERA_RVA 0xA33D50
#define NODE_POSITION_IMPORT 0x8B1858 // C3D_NODE::GetPosition
#define CAMERA_ZDISTANCE_IMPORT 0x8B2058 // C3D_CAMERA::GetZDistance
struct VisibleDistance {
    BYTE* building;
    float distance;
};
static std::vector<VisibleDistance> g_visibleDistance;
static std::vector<VisibleKept> g_visibleKept;
static thread_local std::vector<BYTE*> g_tlsSortedStill;
static thread_local std::vector<BYTE*> g_tlsSortedThere;
static thread_local std::vector<VisibleKept> g_tlsRenderKept;
static thread_local bool g_tlsInBuildingRenderPass = false;

static bool BuildSortedPtrRange(BYTE** begin, BYTE** end, std::vector<BYTE*>& out)
{
    out.clear();
    if (!begin || !end || end < begin) return false;
    const size_t count = (size_t)(end - begin);
    if (count >= 200000u) return false;
    out.assign(begin, end);
    std::sort(out.begin(), out.end(), std::less<BYTE*>{});
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return true;
}

static bool AppendWorldPtrRange(unsigned int vecBeginRva, std::vector<BYTE*>& ioOut)
{
    BYTE** ptrs[2] = { nullptr, nullptr };
    if (!SafeMemcpyPod(ptrs, g_exeBase + vecBeginRva, sizeof(ptrs))) {
        return false;
    }
    BYTE** begin = ptrs[0];
    BYTE** end = ptrs[1];
    if (!begin && !end) return true;
    if (!begin || !end || end < begin) return false;
    const uintptr_t byteSpan = (uintptr_t)end - (uintptr_t)begin;
    if ((byteSpan % sizeof(BYTE*)) != 0u) return false;
    const size_t count = (size_t)(byteSpan / sizeof(BYTE*));
    if (count >= 200000u) return false;
    if (count == 0u) return true;
    if (!IsPointerLikeX64((uintptr_t)begin)) return false;
    const size_t oldSize = ioOut.size();
    ioOut.resize(oldSize + count);
    if (!SafeMemcpyPod(ioOut.data() + oldSize, begin, count * sizeof(BYTE*))) {
        ioOut.resize(oldSize);
        return false;
    }
    return true;
}

static bool BuildSortedWorldStructures(std::vector<BYTE*>& out)
{
    out.clear();
    if (!g_exeBase) return false;
    const bool okBlds = AppendWorldPtrRange(BUILDINGS_BEGIN_RVA, out);
    const bool okCons = AppendWorldPtrRange(VEC_CONSTRUCTIONS_BEGIN_RVA, out);
    if (!okBlds && !okCons) {
        out.clear();
        return false;
    }
    std::sort(out.begin(), out.end(), std::less<BYTE*>{});
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return true;
}

static inline bool ContainsSortedPtr(const std::vector<BYTE*>& sorted, BYTE* ptr)
{
    return std::binary_search(sorted.begin(), sorted.end(), ptr, std::less<BYTE*>{});
}

static bool IsValidVisibleBuilding(BYTE* b)
{
    if (!IsPointerLikeX64((uintptr_t)b)) return false;
    uintptr_t conn[2] = { 0, 0 };
    if (!SafeMemcpyPod(conn, b + 0xA10, sizeof(conn)))
        return false;
    const uintptr_t connBegin = conn[0];
    const uintptr_t connEnd = conn[1];
    if (connBegin == 0 && connEnd == 0) return true;
    if (!IsPointerLikeX64(connBegin) || connEnd < connBegin) return false;
    uintptr_t byteSpan = connEnd - connBegin;
    if ((byteSpan % 96u) != 0 || (byteSpan / 96u) > 4096u) return false;
    return true;
}

static bool PruneVisibleVector(BYTE* vecHeader, const std::vector<BYTE*>& sortedStill)
{
    if (!vecHeader) return false;
    BYTE** ptrs[2] = { nullptr, nullptr };
    if (!SafeMemcpyPod(ptrs, vecHeader, sizeof(ptrs))) return false;
    BYTE** begin = ptrs[0];
    BYTE** end = ptrs[1];
    if (!begin || end <= begin) return false;
    BYTE** writeIt = begin;
    bool pruned = false;
    for (BYTE** readIt = begin; readIt < end; ++readIt) {
        BYTE* b = *readIt;
        if (b && ContainsSortedPtr(sortedStill, b) && IsValidVisibleBuilding(b)) {
            *writeIt++ = b;
        } else {
            pruned = true;
        }
    }
    *(BYTE***)(vecHeader + 8) = writeIt;
    return pruned;
}

static void SanitizeWorldVisibleVector()
{
    if (!g_exeBase || Determinism_WorldLoading()) return;
    if (BuildSortedWorldStructures(g_tlsSortedStill)) {
        PruneVisibleVector(g_exeBase + WORLD_RVA + VISIBLE_OFFSET, g_tlsSortedStill);
    }
    g_tlsSortedStill.clear();
}

static bool ReadValidatedWorldPtrArray(BYTE* base, unsigned int vecBeginRva, BYTE*** outBegin, BYTE*** outEnd)
{
    if (!base || !outBegin || !outEnd) return false;
    *outBegin = nullptr;
    *outEnd = nullptr;
    BYTE** ptrs[2] = { nullptr, nullptr };
    if (!SafeMemcpyPod(ptrs, base + vecBeginRva, sizeof(ptrs))) return false;
    BYTE** begin = ptrs[0];
    BYTE** end = ptrs[1];
    if (!begin || !end || end <= begin) return false;
    const uintptr_t byteSpan = (uintptr_t)end - (uintptr_t)begin;
    if ((byteSpan % sizeof(BYTE*)) != 0) return false;
    const size_t count = (size_t)(byteSpan / sizeof(BYTE*));
    if (count == 0u || count >= 200000u) return false;
    if (!IsPointerLikeX64((uintptr_t)begin) || !IsPointerLikeX64((uintptr_t)(end - 1))) {
        return false;
    }
    *outBegin = begin;
    *outEnd = end;
    return true;
}

static void NormalizeBuildingPtrRangeVisibility(BYTE** begin, BYTE** end, int& scanned, int& resetCount)
{
    if (!begin || !end || end <= begin) return;
    DiagLog_BeginSafeSeh();
    __try {
        for (BYTE** it = begin; it < end; ++it) {
            BYTE* b = *it;
            if (!b || !IsValidVisibleBuilding(b)) continue;
            ++scanned;
            if (b[0x115A] != 0 || *(float*)(b + 0x115C) != 100000.0f) {
                ++resetCount;
            }
            b[0x115A] = 0;
            *(float*)(b + 0x115C) = 100000.0f;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

static void NormalizeAllBuildingVisibilityOnBase(BYTE* base, bool logResult)
{
    if (!base) return;
    int scanned = 0;
    int resetCount = 0;
    BYTE** begin = nullptr;
    BYTE** end = nullptr;
    if (ReadValidatedWorldPtrArray(base, BUILDINGS_BEGIN_RVA, &begin, &end)) {
        NormalizeBuildingPtrRangeVisibility(begin, end, scanned, resetCount);
    }
    if (ReadValidatedWorldPtrArray(base, static_cast<unsigned int>(WORLD_RVA + WORLD_CONSTRUCTIONS_OFFSET), &begin, &end)) {
        NormalizeBuildingPtrRangeVisibility(begin, end, scanned, resetCount);
    }
    if (logResult && scanned > 0 && H && H->log) {
        Logf("republicmp  SIM_PATCHES: normalized building visibility (count=%d, reset=%d)",
             scanned, resetCount);
    }
}

static void NormalizeAllBuildingVisibility()
{
    NormalizeAllBuildingVisibilityOnBase(g_exeBase, true);
}

static void NormalizeAllVehicleVisibilityOnBase(BYTE* base)
{
    BYTE** begin = nullptr;
    BYTE** end = nullptr;
    if (!ReadValidatedWorldPtrArray(base, VEC_VEHICLES_BEGIN_RVA, &begin, &end)) return;

    DiagLog_BeginSafeSeh();
    __try {
        for (BYTE** it = begin; it < end; ++it) {
            BYTE* v = *it;
            if (!IsPointerLikeX64((uintptr_t)v)) continue;
            v[VEH_RENDER_VISIBLE_OFFSET] = 0;
            *(float*)(v + VEH_RENDER_DISTANCE_OFFSET) = 100000.0f;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

static void SafeRecountPopulationOnBase(BYTE* base)
{
    if (!base) return;
    BYTE* world = base + WORLD_RVA;
    __int64* citPtrs[2] = { nullptr, nullptr };
    if (!SafeMemcpyPod(citPtrs, world + CITIZENS_OFFSET, sizeof(citPtrs))) return;
    if (citPtrs[0] != nullptr || citPtrs[1] != nullptr) {
        if (!IsPointerLikeX64((uintptr_t)citPtrs[0]) || !IsPointerLikeX64((uintptr_t)citPtrs[1]) ||
            citPtrs[1] < citPtrs[0]) {
            return;
        }
        const size_t count = (size_t)(citPtrs[1] - citPtrs[0]);
        if (count > 500000u) return;
    }
    DiagLog_BeginSafeSeh();
    RecountPopulation((__int64)world);
    DiagLog_EndSafeSeh();
}

static bool IsEntityInspectorWindowKind(int32_t kind)
{
    constexpr uint32_t kEntityInspectorKindMask =
        (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 5) | (1u << 8) | (1u << 10);
    const uint32_t u = static_cast<uint32_t>(kind);
    return (u <= 10u) && (((1u << u) & kEntityInspectorKindMask) != 0u);
}

struct OpenWindowInspectorInfo {
    uint8_t   shouldClose;
    int32_t   dlgId;
    int32_t   kind;
    uintptr_t target;
};

static bool ReadOpenWindowInspectorInfo(uintptr_t wnd, OpenWindowInspectorInfo* out)
{
    return SafeReadPod(reinterpret_cast<const void*>(wnd + WND_SHOULD_CLOSE_OFFSET), &out->shouldClose) &&
           SafeReadPod(reinterpret_cast<const void*>(wnd + WND_DIALOG_ID_OFFSET), &out->dlgId) &&
           SafeReadPod(reinterpret_cast<const void*>(wnd + WND_KIND_OFFSET), &out->kind) &&
           SafeReadPod(reinterpret_cast<const void*>(wnd + WND_BUILDING_PTR_OFFSET), &out->target);
}

static bool IsZombieEntityInspectorWindow(const OpenWindowInspectorInfo& info)
{
    return info.shouldClose == 0 && info.dlgId == 0 &&
           IsEntityInspectorWindowKind(info.kind) &&
           !IsPointerLikeX64(static_cast<uint64_t>(info.target));
}

static void ClearVehicleZombieWindowPtrs(uintptr_t wnd)
{
    const uintptr_t zero = 0;
    (void)SafeWritePod(reinterpret_cast<void*>(wnd + WND_FOLLOW_CAM_TARGET_OFFSET), zero);
    (void)SafeWritePod(reinterpret_cast<void*>(wnd + WND_CACHE_PTR0_OFFSET), zero);
    (void)SafeWritePod(reinterpret_cast<void*>(wnd + WND_CACHE_PTR1_OFFSET), zero);
    (void)SafeWritePod(reinterpret_cast<void*>(wnd + WND_CACHE_PTR2_OFFSET), zero);
}

static void LogZombieWindowClosedBounded(uintptr_t wnd, int32_t kind, uintptr_t target)
{
    static std::atomic<unsigned int> s_zombieLogCount{ 0u };
    const unsigned int n = s_zombieLogCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if ((n <= 16u || (n % 256u) == 0u) && H && H->log) {
        Logf("republicmp  [SIM_PATCHES] closed zombie open window wnd=%p kind=%d target=%p",
             reinterpret_cast<void*>(wnd), static_cast<int>(kind), reinterpret_cast<void*>(target));
    }
}

static bool TryCloseZombieOpenWindow(uintptr_t wnd)
{
    OpenWindowInspectorInfo info = {};
    if (!ReadOpenWindowInspectorInfo(wnd, &info) || !IsZombieEntityInspectorWindow(info)) {
        return false;
    }
    const uint8_t closeFlag = 1;
    if (!SafeWritePod(reinterpret_cast<void*>(wnd + WND_SHOULD_CLOSE_OFFSET), closeFlag)) {
        return false;
    }
    if (info.kind == 1) {
        ClearVehicleZombieWindowPtrs(wnd);
    }
    LogZombieWindowClosedBounded(wnd, info.kind, info.target);
    return true;
}

size_t SimPatches_SanitizeZombieOpenWindows(unsigned char* exeBase)
{
    BYTE* base = exeBase ? exeBase : g_exeBase;
    if (!base) return 0u;
    uintptr_t bounds[2] = { 0, 0 };
    if (!SafeMemcpyPod(bounds, base + WORLD_OPEN_WINDOWS_BEGIN_RVA, sizeof(bounds))) return 0u;
    const uintptr_t begin = bounds[0];
    const uintptr_t end = bounds[1];
    if (!begin || end <= begin || ((begin & 7u) != 0u) || (((end - begin) % sizeof(uintptr_t)) != 0u)) {
        return 0u;
    }
    const size_t count = static_cast<size_t>((end - begin) / sizeof(uintptr_t));
    if (count == 0u || count > 4096u || !IsPointerLikeX64(static_cast<uint64_t>(begin))) {
        return 0u;
    }
    size_t closed = 0u;
    for (size_t i = 0u; i < count; ++i) {
        uintptr_t wnd = 0;
        if (!SafeReadPod(reinterpret_cast<const void*>(begin + i * sizeof(uintptr_t)), &wnd)) break;
        if (wnd && IsPointerLikeX64(static_cast<uint64_t>(wnd)) && TryCloseZombieOpenWindow(wnd)) {
            ++closed;
        }
    }
    return closed;
}

static void NormalizeAllCitizenShiftSpeedOnBase(BYTE* base);

void SimPatches_NormalizeWorldAfterLoad(unsigned char* exeBase)
{
    BYTE* base = exeBase ? exeBase : g_exeBase;
    if (!base) return;
    NormalizeAllBuildingVisibilityOnBase(base, base == g_exeBase);
    NormalizeAllVehicleVisibilityOnBase(base);
    NormalizeAllCitizenShiftSpeedOnBase(base);
    SafeRecountPopulationOnBase(base);
    (void)SimPatches_SanitizeZombieOpenWindows(base);
}

void SimPatches_TestNormalizeAllBuildingVisibility()
{
    NormalizeAllBuildingVisibility();
}

bool SimPatches_ShouldIncludeMeshlessStorageInVisible(bool nodeVisible, unsigned __int64 storageBegin,
                                                      unsigned __int64 storageEnd, float cameraZDist,
                                                      int bldCategory)
{
    if (nodeVisible) return true;
    if (!(cameraZDist == cameraZDist) || cameraZDist < 0.0f) return false;
    if (bldCategory == BLD_CAT_FARM_FIELD) {
        return cameraZDist < 2500.0f;
    }
    if (!storageBegin || storageEnd <= storageBegin) return false;
    return cameraZDist < 1200.0f;
}

struct PreviewVisFns {
    void (*push)(void* vector, void* value);
    BYTE* (*fragment)(void* models, int model, int variant);
    GetNodeFn getNode;
    void* (*position)(void* node, float* out);
    float (*zDistance)(void* camera, float* position);
};

struct PreviewVisEval {
    bool  visible;
    bool  trackDistance;
    float distance;
};

static bool LoadPreviewVisContextSeh(BYTE** outEngine, PreviewVisFns* outFns)
{
    if (!g_exeBase || !outEngine || !outFns) return false;
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        *outEngine = *(BYTE**)(g_exeBase + ENGINE_RVA);
        outFns->push = (void (*)(void*, void*))(g_exeBase + 0x54960);
        outFns->fragment = *(BYTE* (**)(void*, int, int))(g_exeBase + FRAGMENT_IMPORT);
        outFns->getNode = *(GetNodeFn*)(g_exeBase + GETNODE_IMPORT);
        outFns->position = *(void* (**)(void*, float*))(g_exeBase + NODE_POSITION_IMPORT);
        outFns->zDistance = *(float (**)(void*, float*))(g_exeBase + CAMERA_ZDISTANCE_IMPORT);
        ok = (*outEngine != nullptr) && (outFns->push != nullptr) &&
             (outFns->position != nullptr) && (outFns->zDistance != nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static void EvalTypedStructurePreviewVisRaw(BYTE* engine, const PreviewVisFns& fns, BYTE* b,
                                            BYTE* type, bool isConstructionOnly, PreviewVisEval* outEval)
{
    const int cat = *(const int*)(type + BLD_TYPE_CATEGORY_OFFSET);
    BYTE* f = fns.fragment
        ? fns.fragment(*(void**)(engine + 0x1098), *(int*)(type + 0x418), *(int*)(b + 0x5F4))
        : nullptr;
    BYTE* node = (f && fns.getNode)
        ? (BYTE*)fns.getNode(*(void**)(engine + 0xF80), *(int*)(f + 0x3C))
        : nullptr;
    const bool nodeVis = (node && node[0x25] != 0);
    float at[4] = {};
    fns.position(b + 0x320, at);
    const float dist = fns.zDistance(g_exeBase + CAMERA_RVA, at);
    if (isConstructionOnly) {
        outEval->visible = nodeVis || ((dist == dist) && dist >= 0.0f && dist < 2500.0f);
    } else {
        const unsigned __int64 sBeg = *(const unsigned __int64*)(b + BLD_STORAGE_OFFSET);
        const unsigned __int64 sEnd = *(const unsigned __int64*)(b + BLD_STORAGE_OFFSET + 8);
        outEval->visible = SimPatches_ShouldIncludeMeshlessStorageInVisible(nodeVis, sBeg, sEnd, dist, cat);
    }
    if (outEval->visible) {
        outEval->trackDistance = true;
        outEval->distance = dist;
    }
}

static bool EvalStructurePreviewVisSeh(BYTE* engine, const PreviewVisFns& fns, BYTE* b,
                                       bool isConstructionOnly, PreviewVisEval* outEval)
{
    outEval->visible = false;
    outEval->trackDistance = false;
    outEval->distance = 100000.0f;
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        BYTE* type = *(BYTE**)(b + BLD_TYPE_OFFSET);
        if (type) {
            EvalTypedStructurePreviewVisRaw(engine, fns, b, type, isConstructionOnly, outEval);
        } else {
            BYTE* render = *(BYTE**)(b + 0x5D0);
            outEval->visible = (render && render[0x178] != 0);
            if (outEval->visible && isConstructionOnly) {
                outEval->trackDistance = true;
                outEval->distance = *(const float*)(b + BLD_RENDER_DISTANCE_OFFSET);
            }
        }
        if (outEval->visible) {
            BYTE* copy = b;
            fns.push(g_privateVisible, &copy);
        }
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outEval->visible = false;
        outEval->trackDistance = false;
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static void ScanRangeForPrivateVisible(BYTE* engine, const PreviewVisFns& fns,
                                       BYTE** begin, BYTE** end, bool isConstructionOnly,
                                       const std::vector<BYTE*>* skipSorted)
{
    if (!begin || !end || end <= begin) return;
    for (BYTE** it = begin; it < end; ++it) {
        BYTE* b = nullptr;
        if (!SafeReadPod(it, &b) || !b) continue;
        if (skipSorted && ContainsSortedPtr(*skipSorted, b)) continue;
        if (!IsValidVisibleBuilding(b)) continue;
        PreviewVisEval eval = {};
        if (EvalStructurePreviewVisSeh(engine, fns, b, isConstructionOnly, &eval) &&
            eval.trackDistance) {
            g_visibleDistance.push_back({ b, eval.distance });
        }
    }
}

static void FillPrivateVisible()
{
    memcpy(g_privateVisible + 8, g_privateVisible, 8); // end = begin
    g_visibleDistance.clear();
    BYTE* engine = nullptr;
    PreviewVisFns fns = {};
    if (!LoadPreviewVisContextSeh(&engine, &fns)) return;

    BYTE** bldBegin = nullptr;
    BYTE** bldEnd = nullptr;
    const bool haveBlds = ReadValidatedWorldPtrArray(g_exeBase, BUILDINGS_BEGIN_RVA, &bldBegin, &bldEnd);
    if (haveBlds) {
        ScanRangeForPrivateVisible(engine, fns, bldBegin, bldEnd, false, nullptr);
    }

    BYTE** conBegin = nullptr;
    BYTE** conEnd = nullptr;
    if (ReadValidatedWorldPtrArray(g_exeBase, VEC_CONSTRUCTIONS_BEGIN_RVA, &conBegin, &conEnd)) {
        g_tlsSortedThere.clear();
        if (haveBlds) {
            (void)AppendWorldPtrRange(BUILDINGS_BEGIN_RVA, g_tlsSortedThere);
            std::sort(g_tlsSortedThere.begin(), g_tlsSortedThere.end(), std::less<BYTE*>{});
            g_tlsSortedThere.erase(std::unique(g_tlsSortedThere.begin(), g_tlsSortedThere.end()),
                                   g_tlsSortedThere.end());
        }
        ScanRangeForPrivateVisible(engine, fns, conBegin, conEnd, true,
                                   haveBlds ? &g_tlsSortedThere : nullptr);
        g_tlsSortedThere.clear();
    }
}

// Preserve the native list and fields around the local preview phase.
// A nested tool scope reuses the outer phase's view.
static BYTE g_sharedVisible[24];
static bool g_visibleIn = false;

static bool VisibleIn()
{
    // While a world is being loaded the building list is torn down and
    // rebuilt: its buildings are not walked (the host crashed in C3DDLL64
    // right at the start of its session load).
    if (g_visibleIn || Determinism_WorldLoading()) {
        if (!g_visibleIn) g_visibleFresh = false;
        return false;
    }
    if (!g_visibleFresh) {
        FillPrivateVisible();
        g_visibleFresh = true;
    }
    BYTE* world = g_exeBase + WORLD_RVA;
    memcpy(g_sharedVisible, world + VISIBLE_OFFSET, sizeof(g_sharedVisible));
    memcpy(world + VISIBLE_OFFSET, g_privateVisible, sizeof(g_privateVisible));
    g_visibleKept.clear();
    BuildSortedWorldStructures(g_tlsSortedStill);
    for (const VisibleDistance& d : g_visibleDistance) {
        if (!ContainsSortedPtr(g_tlsSortedStill, d.building) || !IsValidVisibleBuilding(d.building)) continue;
        g_visibleKept.push_back({ d.building, d.building[0x115A], *(float*)(d.building + 0x115C) });
        d.building[0x115A] = 1;
        *(float*)(d.building + 0x115C) = d.distance;
    }
    g_tlsSortedStill.clear();
    g_visibleIn = true;
    return true;
}

static void VisibleOut(bool swapped)
{
    if (!swapped) return;
    BYTE* world = g_exeBase + WORLD_RVA;
    // Put the simulation's values back on every building that still exists
    // (one the phase removed is gone). The visible list itself is no guide:
    // the phase may empty it, and a building left with this PC's distance
    // made the next tick's Early animate it (16c900 from 13daf9: +0x1344) on
    // this PC only - the probe found it, and the sessions split on it.
    BuildSortedWorldStructures(g_tlsSortedStill);
    // What the simulation's own building pass writes with no building on the
    // camera (13ce61/13ce6d; untyped construction sites are also normalized to
    // 100000.0f so post-load / local preview camera distances never leak):
    // the same on every PC, whatever this phase or an earlier one left.
    for (const VisibleKept& k : g_visibleKept) {
        if (!ContainsSortedPtr(g_tlsSortedStill, k.building) || !IsValidVisibleBuilding(k.building)) continue;
        k.building[0x115A] = 0;
        *(float*)(k.building + 0x115C) = 100000.0f;
    }
    g_visibleKept.clear();
    // Prune both the private and shared visible vectors against `still` so a building
    // deleted during Late (e.g. finished demolition site) never remains in world+0x11DC0
    // on subsequent held frames (which skip Early and call 0x2F0F10 -> 0x3C4850 -> 0x3C779F).
    bool prunedPriv = PruneVisibleVector(world + VISIBLE_OFFSET, g_tlsSortedStill);
    bool prunedShared = PruneVisibleVector(g_sharedVisible, g_tlsSortedStill);
    g_tlsSortedStill.clear();
    if (prunedPriv || prunedShared) {
        g_visibleFresh = false;
    }
    memcpy(g_privateVisible, world + VISIBLE_OFFSET, sizeof(g_privateVisible));
    memcpy(world + VISIBLE_OFFSET, g_sharedVisible, sizeof(g_sharedVisible));
    g_visibleIn = false;
}

// Commands are made before Prepare (Determinism_BeforePrepare), with the
// visible list Early left: the buildings on this PC's camera. The building
// tool reads it when a placement is made (2b3106: a pick along this PC's
// mouse ray; 2c8942: the buildings around it that are on the camera), so the
// same placement did different things on each PC. While commands are made the
// list reads empty on every PC; the buildings that still exist go back on it
// after.
static std::vector<BYTE*> g_commandKept;
static bool g_commandFrame = false; // commands are being made (around Determinism_BeforePrepare)

static bool CommandViewIn()
{
    if (g_visibleIn || Determinism_WorldLoading()) return false;
    BYTE* world = g_exeBase + WORLD_RVA;
    BYTE** begin = *(BYTE***)(world + VISIBLE_OFFSET);
    BYTE** end = *(BYTE***)(world + VISIBLE_OFFSET + 8);
    g_commandKept.assign(begin, end);
    *(BYTE***)(world + VISIBLE_OFFSET + 8) = begin;
    return true;
}

static void CommandViewOut(bool emptied, BYTE** buildingsBegin, BYTE** buildingsEnd,
                           BYTE** constructionsBegin, BYTE** constructionsEnd)
{
    if (!emptied) return;
    BYTE* world = g_exeBase + WORLD_RVA;
    BYTE** begin = *(BYTE***)(world + VISIBLE_OFFSET);
    BYTE** end = *(BYTE***)(world + VISIBLE_OFFSET + 8);
    BYTE** listed = *(BYTE***)(g_exeBase + BUILDINGS_BEGIN_RVA);
    BYTE** listedEnd = *(BYTE***)(g_exeBase + BUILDINGS_END_RVA);
    BYTE** conListed = *(BYTE***)(g_exeBase + VEC_CONSTRUCTIONS_BEGIN_RVA);
    BYTE** conListedEnd = *(BYTE***)(g_exeBase + VEC_CONSTRUCTIONS_END_RVA);
    if (g_commandKept.empty() || Determinism_WorldLoading()) {
        g_commandKept.clear();
        return;
    }
    if (begin == end && listed == buildingsBegin && listedEnd == buildingsEnd &&
        conListed == constructionsBegin && conListedEnd == constructionsEnd) {
        // Nothing was made or removed: the list's memory is as it was.
        *(BYTE***)(world + VISIBLE_OFFSET + 8) = begin + g_commandKept.size();
    } else {
        typedef void (*PushFn)(void* vector, void* value);
        PushFn push = (PushFn)(g_exeBase + 0x54960);
        BuildSortedWorldStructures(g_tlsSortedStill);
        BuildSortedPtrRange(begin, end, g_tlsSortedThere);
        for (BYTE* b : g_commandKept)
            if (ContainsSortedPtr(g_tlsSortedStill, b) && !ContainsSortedPtr(g_tlsSortedThere, b)) push(world + VISIBLE_OFFSET, &b);
        g_tlsSortedStill.clear();
        g_tlsSortedThere.clear();
    }
    g_commandKept.clear();
}

struct PrivateView {
    BYTE search[72];
    bool visible;
};

static void PrivateViewIn(PrivateView& kept)
{
    BYTE* world = g_exeBase + WORLD_RVA;
    kept.visible = VisibleIn();
    memcpy(kept.search, world + 0x14530, sizeof(kept.search));
    memcpy(world + 0x14530, g_privateToolSearch, sizeof(kept.search));
}

static void PrivateViewOut(const PrivateView& kept)
{
    BYTE* world = g_exeBase + WORLD_RVA;
    memcpy(g_privateToolSearch, world + 0x14530, sizeof(kept.search));
    memcpy(world + 0x14530, kept.search, sizeof(kept.search));
    VisibleOut(kept.visible);
}

// A held frame's Late body runs this PC's tools: what they change outside the
// hooks is found around it and becomes commands (lockstep/commands).
static void PrivateLate(__int64 world)
{
    PrivateView kept;
    PrivateViewIn(kept);
    Commands_LateBegin();
    {
        Determinism_PrivateScope privateRng(true);
        g_inPhase = true;
        o_late(world);
        g_inPhase = false;
    }
    Commands_LateEnd();
    PrivateViewOut(kept);
}

static void HookedLate(__int64 world)
{
    bool active = g_on && Determinism_IsActive() && !Determinism_WorldLoading() && world == (__int64)(g_exeBase + WORLD_RVA);
    if (!active) {
        Determinism_PrivateScope privateRng;
        if (world == (__int64)(g_exeBase + WORLD_RVA) &&
            (SaveSync_IsWaitingLobbyActive() || (NativeMenu_IsHostOnNextLoad() && SaveSync_IsWorldLoaded()))) {
            SaveSync_EnforceWaitingLobbyHold();
            *(float*)(world + AUTOSAVE_TIMER_OFFSET) = 0.0f;
            o_late(world);
            SaveSync_EnforceWaitingLobbyHold();
            *(float*)(world + AUTOSAVE_TIMER_OFFSET) = 0.0f;
            return;
        }
        o_late(world);
        return;
    }
    Determinism_BeforeLate();
    g_simThread = GetCurrentThreadId();
    // Note (DET-20): H_MasterSave (0x42CC70 in two_states.cpp) snapshots and restores
    // vehicle aging fields (+0x17E8, +0x1A54, +0x1A7C) and runs under Determinism_ToolScopeBegin,
    // so saving during a Lockstep session does not mutate simulation state or RNG.
    bool step = Determinism_IsStepFrame();
    *(float*)(world + AUTOSAVE_TIMER_OFFSET) = 0.0f;
    // The tool stays selected on every frame. A tick's Late runs its handlers
    // through the tool stubs below; a held Late is this PC's own altogether.
    // The render thread has finished here (105eb8). (by SoylentGreed)
    if (step) {
        const int64_t lateStepModT0 = DiagPerf_Now();
        RecountPopulation(world);
        bool visible = VisibleIn();
        g_inPhase = true;
        const int64_t lateT0 = DiagPerf_Now();
        o_late(world);
        int64_t lateTicks = DiagPerf_Now() - lateT0;
        if (lateTicks < 0) lateTicks = 0;
        DiagPerf_Record(DIAG_PERF_LATE, lateTicks);
        g_inPhase = false;
        VisibleOut(visible);
        const int64_t lateStepTotalTicks = DiagPerf_Now() - lateStepModT0;
        const int64_t lateStepModTicks = (lateStepTotalTicks > lateTicks) ? (lateStepTotalTicks - lateTicks) : 0;
        DiagPerf_Record(DIAG_PERF_BEFORE_AFTER_EARLY, lateStepModTicks);
    } else {
        const int64_t privLateT0 = DiagPerf_Now();
        PrivateLate(world);
        DiagPerf_Record(DIAG_PERF_PRIVATE_LATE, DiagPerf_Now() - privLateT0);
    }
    *(float*)(world + AUTOSAVE_TIMER_OFFSET) = 0.0f;
    Determinism_AfterLate();
}

// ---------------------------------------------------------------------------
// Tool handlers in a tick's Late (312823..31496d)
// ---------------------------------------------------------------------------
//
// Late compares the selected tool's build-menu name and calls its handler
// every frame (one entry at 312823, one exit at 31496d). A handler drew from
// the shared random stream and searched in the shared vectors (run 17, by
// SoylentGreed), so every call in that stretch goes through a stub: on a
// tick's frame it runs in a tool scope (private draws, the private search
// vectors, its actions made commands and its other changes found as on a held
// frame); otherwise it calls straight through. The calls to the name compare
// 84f520 are left alone.
static const unsigned kToolCalls[][2] = {
    { 0x331101, 0x237170 }, { 0x33118E, 0x22F270 }, { 0x3313C8, 0x2D77C0 }, { 0x3313EA, 0x25E660 },
    { 0x331410, 0x317A50 }, { 0x331434, 0x3C7AD0 }, { 0x33145F, 0x3C7AD0 }, { 0x331482, 0x3C7AD0 },
    { 0x3314A7, 0x3C7AD0 }, { 0x3314CC, 0x3C7AD0 }, { 0x3314F0, 0x34BE50 }, { 0x331512, 0x3CACF0 },
    { 0x331534, 0x3CCFE0 }, { 0x331556, 0x3EBDD0 }, { 0x33157A, 0x24FB10 }, { 0x3315A5, 0x24FB10 },
    { 0x3315C8, 0x24FB10 }, { 0x3315ED, 0x24FB10 }, { 0x331612, 0x24FB10 }, { 0x33163A, 0x250200 },
    { 0x331662, 0x250200 }, { 0x331691, 0x250200 }, { 0x3316BC, 0x250200 }, { 0x3316E1, 0x250200 },
    { 0x331708, 0x250200 }, { 0x331730, 0x250200 }, { 0x331758, 0x250200 }, { 0x331780, 0x250200 },
    { 0x3317A8, 0x250200 }, { 0x3317CC, 0x250430 }, { 0x3317F0, 0x250430 }, { 0x331814, 0x250660 },
    { 0x331838, 0x250660 }, { 0x33185C, 0x253400 }, { 0x331880, 0x253400 }, { 0x3318A7, 0x3EE750 },
    { 0x3318EC, 0x3EE750 }, { 0x331914, 0x3EE750 }, { 0x33193C, 0x3EE750 }, { 0x331963, 0x3EE750 },
    { 0x331991, 0x3EE750 }, { 0x331A4A, 0x3EF150 }, { 0x331A6F, 0x3EF150 }, { 0x331AB0, 0x3EF150 },
    { 0x331ADC, 0x3EF150 }, { 0x331B04, 0x3EF150 }, { 0x331B2A, 0x3EF150 }, { 0x331B50, 0x3EF150 },
    { 0x331B7C, 0x3EF150 }, { 0x331BAB, 0x3EF150 }, { 0x331BD9, 0x3EF150 }, { 0x331C07, 0x3EF150 },
    { 0x331C30, 0x3EF150 }, { 0x331C56, 0x3EF150 }, { 0x331C7C, 0x3EF150 }, { 0x331CA8, 0x3EF150 },
    { 0x331CD1, 0x3EF150 }, { 0x331CF8, 0x3EF150 }, { 0x331D1F, 0x3EF150 }, { 0x331D46, 0x3EF150 },
    { 0x331D6D, 0x3EF150 }, { 0x331D94, 0x3EF150 }, { 0x331DBB, 0x3EF150 }, { 0x331DE2, 0x3EF150 },
    { 0x331E09, 0x3EF150 }, { 0x331E30, 0x3EF150 }, { 0x331E57, 0x3EF150 }, { 0x331E7E, 0x3EF150 },
    { 0x331EA5, 0x3EF150 }, { 0x331ECC, 0x3EF150 }, { 0x331EF3, 0x3EF150 }, { 0x331F1A, 0x3EF150 },
    { 0x331F41, 0x3EF150 }, { 0x331F68, 0x3EF150 }, { 0x331F8E, 0x3EF150 }, { 0x331FBA, 0x3EF150 },
    { 0x331FE2, 0x3EF150 }, { 0x332008, 0x3EF150 }, { 0x332028, 0x43BA60 }, { 0x332048, 0x2CDDD0 },
    { 0x33206A, 0x3E8A60 }, { 0x332077, 0x3ED650 }, { 0x332083, 0x3ED6B0 }, { 0x33208D, 0x43C3E0 },
    { 0x332097, 0x3ED210 }, { 0x3320B6, 0x43C2E0 }, { 0x3320C0, 0x43BD70 }, { 0x3320E3, 0x3CDC90 },
    { 0x33211C, 0x3CDC90 }, { 0x332142, 0x3CDC90 }, { 0x33217C, 0x3CFEC0 }, { 0x3321A2, 0x3CFEC0 },
    { 0x3321C9, 0x3CFEC0 }, { 0x3321EF, 0x3CFEC0 }, { 0x332236, 0x3D0310 }, { 0x332322, 0x3D0310 },
    { 0x33235E, 0x3D2880 }, { 0x332384, 0x3D2880 }, { 0x3323AB, 0x3D2880 }, { 0x3323D2, 0x3D2880 },
    { 0x3323F9, 0x3D2880 }, { 0x332420, 0x3D2880 }, { 0x332447, 0x3D2880 }, { 0x33246E, 0x3D2880 },
    { 0x332495, 0x3D2880 }, { 0x3324BC, 0x3D2880 }, { 0x3324E2, 0x3D2880 }, { 0x33256E, 0x3D3290 },
    { 0x3325A4, 0x3D77E0 }, { 0x3325CA, 0x3D77E0 }, { 0x3325F1, 0x3D77E0 }, { 0x332618, 0x3D77E0 },
    { 0x33263F, 0x3D77E0 }, { 0x332666, 0x3D77E0 }, { 0x33268D, 0x3D77E0 }, { 0x3326B4, 0x3D77E0 },
    { 0x3326DA, 0x3D77E0 }, { 0x332700, 0x3D77E0 }, { 0x332727, 0x3D77E0 }, { 0x33274D, 0x3D77E0 },
    { 0x332773, 0x3D9F30 }, { 0x332799, 0x3D9F30 }, { 0x3327C0, 0x3D9F30 }, { 0x3327E7, 0x3D9F30 },
    { 0x33280D, 0x3D9F30 }, { 0x332833, 0x3D9F30 }, { 0x33285A, 0x3D9F30 }, { 0x332880, 0x3D9F30 },
    { 0x332AB7, 0x3F3790 }, { 0x332B71, 0x43D0C0 }, { 0x332BD3, 0x2D0530 }, { 0x332C21, 0x2CE180 },
    { 0x332C41, 0x2CD2E0 }, { 0x332C63, 0x2CE7F0 }, { 0x332C85, 0x2CE7F0 }, { 0x332CA5, 0x2CF760 },
    { 0x332CC5, 0x2D0160 }, { 0x332CE5, 0x2D3250 },
    // Space Program (dlc5): "orbital_attach" Late tool handler (0x332D05 -> 0x2D2B30).
    // Note: "catch_orbit" at 0x332D0F..0x332D57 is an inline window-alive check with no call instruction
    // in Late dispatch; its launch mutator (0x79031A -> 0x698720) runs inside Mission Control UI (0x78DB70)
    // and is relayed by GameCalls.
    { SITE_TOOL_ORBITAL_ATTACH_RVA, FN_TOOL_ORBITAL_ATTACH_RVA },
    { 0x332DB7, 0x1EF1D0 }, { 0x332DD7, 0x1F5AE0 }, { 0x332DF7, 0x1EFAD0 }, { 0x332E17, 0x1F1150 },
    { SITE_TOOL_COPY_WEIGHTS_RVA, FN_TOOL_COPY_WEIGHTS_RVA }, { 0x332E57, 0x1F42B0 }, { 0x332E77, 0x1F4EB0 }, { 0x332E97, 0x1F15E0 },
    { 0x332EB7, 0x1F2D40 }, { 0x332ED7, 0x1F31D0 }, { 0x332EF7, 0x1F6310 }, { 0x332F17, 0x1F6670 },
    { 0x332F3A, 0x3F5ED0 }, { 0x332F5A, 0x3F5ED0 }, { 0x332F7A, 0x3F5ED0 }, { 0x332F84, 0x2D55C0 },
    { 0x332F8E, 0x2D0740 }, { 0x332F9E, 0x43C5D0 }, { 0x332FD4, 0x3F5910 }, { 0x332FF9, 0x3F5910 },
    { 0x33301F, 0x3F5910 }, { 0x333045, 0x3F5910 }, { 0x33306B, 0x3F5910 }, { 0x333091, 0x3F5910 },
    { 0x3330B7, 0x3F5910 }, { 0x3330DD, 0x3F5910 }, { 0x333103, 0x3F5910 }, { 0x333129, 0x3F5910 },
    { 0x33314B, 0x3E7610 }, { 0x33316E, 0x3E7610 }, { 0x333191, 0x3EB000 }, { 0x3331B4, 0x3EB000 },
    { 0x3331D9, 0x3E8190 }, { 0x3331FF, 0x3E8190 }, { 0x333224, 0x3E8190 }, { 0x33324A, 0x3E8190 },
    { 0x333270, 0x3E8190 }, { 0x333290, 0x2D36D0 }, { 0x3332B0, 0x2D4050 }, { 0x3332D0, 0x2D5060 },
    { 0x3332F0, 0x2317D0 }, { 0x333310, 0x2319C0 }, { 0x333334, 0x6168F0 }, { 0x33337A, 0x61F3D0 }, { 0x333397, 0x3E95C0 },
    { 0x3333B4, 0x3EA130 }, { 0x3333C5, 0x22F580 }, { 0x3333CF, 0x22E8C0 },
};
#define TOOL_CALL_COUNT (sizeof(kToolCalls) / sizeof(kToolCalls[0]))
#define TOOL_STUB_SIZE 32

static bool CallTo(unsigned int site, BYTE* target, unsigned char out[5]);
static BYTE* g_toolStubs = nullptr;
static unsigned __int64 g_toolTarget = 0, g_toolReturn = 0;
static BYTE g_toolSaved[96] = {};
static bool g_toolActed = false;
static PrivateView g_toolKept;

void SimPatches_ClearPlacementActive();
static void SimPatches_BuildingPlacementTool(__int64 param_1, char* param_2, char param_3, char param_4,
                                             unsigned __int64 param_5, unsigned int param_6,
                                             char param_7, char param_8);

static std::atomic<unsigned long long> g_measurementToolCalls{ 0 };

static void ToolEnter()
{
    if (g_toolTarget != (unsigned __int64)&SimPatches_BuildingPlacementTool) {
        SimPatches_ClearPlacementActive();
    }
    g_toolActed = g_on && Determinism_IsStepFrame();
    if (!g_toolActed) return;
    if (g_exeBase && g_toolTarget == (unsigned __int64)(g_exeBase + 0x61F3D0)) {
        g_measurementToolCalls.fetch_add(1, std::memory_order_relaxed);
    }
    Determinism_ToolScopeBegin();
    PrivateViewIn(g_toolKept);
    Commands_RecordMoney(); // the tick's own charges are not the tool's
    Commands_LateBegin();
}

unsigned long long SimPatches_GetMeasurementToolCalls()
{
    return g_measurementToolCalls.load(std::memory_order_relaxed);
}

static void ToolLeave()
{
    if (!g_toolActed) return;
    g_toolActed = false;
    Commands_LateEnd();
    PrivateViewOut(g_toolKept);
    Determinism_ToolScopeEnd();
}

static BYTE* Emit(BYTE* p, const unsigned char* bytes, size_t n)
{
    memcpy(p, bytes, n);
    return p + n;
}

static BYTE* EmitImm(BYTE* p, unsigned char rex, unsigned char op, unsigned __int64 v)
{
    *p++ = rex;
    *p++ = op;
    memcpy(p, &v, 8);
    return p + 8;
}

// The common stub. Entered by jmp with the target in r11 and the caller's
// return address on the stack: the target and the return are kept, the
// argument registers saved around ToolEnter, the target called with the
// caller's own stack, and the result saved around ToolLeave.
static BYTE* EmitCommon(BYTE* p)
{
    static const unsigned char storeR11[] = { 0x4D, 0x89, 0x1A }; // mov [r10], r11
    static const unsigned char popR11[] = { 0x41, 0x5B };         // pop r11
    static const unsigned char saveArgs[] = {
        0x49, 0x89, 0x0A, 0x49, 0x89, 0x52, 0x08, 0x4D, 0x89, 0x42, 0x10, 0x4D, 0x89, 0x4A, 0x18, // rcx rdx r8 r9
        0xF3, 0x41, 0x0F, 0x7F, 0x42, 0x20, 0xF3, 0x41, 0x0F, 0x7F, 0x4A, 0x30,                   // xmm0 xmm1
        0xF3, 0x41, 0x0F, 0x7F, 0x52, 0x40, 0xF3, 0x41, 0x0F, 0x7F, 0x5A, 0x50 };                 // xmm2 xmm3
    static const unsigned char loadArgs[] = {
        0x49, 0x8B, 0x0A, 0x49, 0x8B, 0x52, 0x08, 0x4D, 0x8B, 0x42, 0x10, 0x4D, 0x8B, 0x4A, 0x18,
        0xF3, 0x41, 0x0F, 0x6F, 0x42, 0x20, 0xF3, 0x41, 0x0F, 0x6F, 0x4A, 0x30,
        0xF3, 0x41, 0x0F, 0x6F, 0x52, 0x40, 0xF3, 0x41, 0x0F, 0x6F, 0x5A, 0x50 };
    static const unsigned char subRsp[] = { 0x48, 0x83, 0xEC, 0x20 };
    static const unsigned char callRax[] = { 0xFF, 0xD0 };
    static const unsigned char addRsp[] = { 0x48, 0x83, 0xC4, 0x20 };
    static const unsigned char callMemR10[] = { 0x41, 0xFF, 0x12 }; // call [r10]
    static const unsigned char saveResult[] = { 0x49, 0x89, 0x02, 0xF3, 0x41, 0x0F, 0x7F, 0x42, 0x20 }; // rax, xmm0
    static const unsigned char loadResult[] = { 0x49, 0x8B, 0x02, 0xF3, 0x41, 0x0F, 0x6F, 0x42, 0x20 };
    static const unsigned char jmpMemR10[] = { 0x41, 0xFF, 0x22 }; // jmp [r10]
    p = EmitImm(p, 0x49, 0xBA, (unsigned __int64)&g_toolTarget);
    p = Emit(p, storeR11, sizeof(storeR11));
    p = Emit(p, popR11, sizeof(popR11));
    p = EmitImm(p, 0x49, 0xBA, (unsigned __int64)&g_toolReturn);
    p = Emit(p, storeR11, sizeof(storeR11));
    p = EmitImm(p, 0x49, 0xBA, (unsigned __int64)g_toolSaved);
    p = Emit(p, saveArgs, sizeof(saveArgs));
    p = Emit(p, subRsp, sizeof(subRsp));
    p = EmitImm(p, 0x48, 0xB8, (unsigned __int64)&ToolEnter);
    p = Emit(p, callRax, sizeof(callRax));
    p = Emit(p, addRsp, sizeof(addRsp));
    p = EmitImm(p, 0x49, 0xBA, (unsigned __int64)g_toolSaved);
    p = Emit(p, loadArgs, sizeof(loadArgs));
    p = EmitImm(p, 0x49, 0xBA, (unsigned __int64)&g_toolTarget);
    p = Emit(p, callMemR10, sizeof(callMemR10));
    p = EmitImm(p, 0x49, 0xBA, (unsigned __int64)g_toolSaved);
    p = Emit(p, saveResult, sizeof(saveResult));
    p = Emit(p, subRsp, sizeof(subRsp));
    p = EmitImm(p, 0x48, 0xB8, (unsigned __int64)&ToolLeave);
    p = Emit(p, callRax, sizeof(callRax));
    p = Emit(p, addRsp, sizeof(addRsp));
    p = EmitImm(p, 0x49, 0xBA, (unsigned __int64)g_toolSaved);
    p = Emit(p, loadResult, sizeof(loadResult));
    p = EmitImm(p, 0x49, 0xBA, (unsigned __int64)&g_toolReturn);
    return Emit(p, jmpMemR10, sizeof(jmpMemR10));
}

typedef void (*UniversalFn)(__int64 param_1, char* param_2, char param_3, char param_4,
                             unsigned __int64 param_5, unsigned int param_6,
                             char param_7, char param_8);
static char g_lastPlacementName[128] = {};
static float g_lastPlacementX = 0.0f;
static float g_lastPlacementY = 0.0f;
static float g_lastPlacementZ = 0.0f;
static ULONGLONG g_lastPlacementTick = 0;
static bool g_placementActive = false;
static INIT_ONCE g_placementInitOnce = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_placementCs;

void SafeCopyPlacementName(const char* src, char* dst, size_t maxLen)
{
    if (!dst || maxLen == 0) return;
    dst[0] = '\0';
    if (!src) return;
    size_t i = 0;
    while (i < maxLen - 1) {
        char c = src[i];
        if (c == '\0') break;
        if ((unsigned char)c < 0x20 || (unsigned char)c == 0x7F) {
            dst[0] = '\0';
            return;
        }
        dst[i++] = c;
    }
    dst[i] = '\0';
}

static bool ReadPlacementCursorSafe(__int64 param_1, float* ox, float* oy, float* oz)
{
    if (!param_1) return false;
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        if (ox) *ox = *(float*)(param_1 + CURSOR_X_OFFSET);
        if (oy) *oy = *(float*)(param_1 + CURSOR_Y_OFFSET);
        if (oz) *oz = *(float*)(param_1 + CURSOR_Z_OFFSET);
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

void SimPatches_ClearPlacementActive()
{
    TsmScopedCsLock lock(&g_placementInitOnce, &g_placementCs);
    g_placementActive = false;
    g_lastPlacementName[0] = '\0';
}

void SimPatches_RecordPlacementForTest(const char* name, float x, float y, float z)
{
    char tempName[128] = {};
    SafeCopyPlacementName(name, tempName, sizeof(tempName));
    TsmScopedCsLock lock(&g_placementInitOnce, &g_placementCs);
    strncpy_s(g_lastPlacementName, sizeof(g_lastPlacementName), tempName, _TRUNCATE);
    g_lastPlacementX = x;
    g_lastPlacementY = y;
    g_lastPlacementZ = z;
    g_lastPlacementTick = GetTickCount64();
    g_placementActive = (tempName[0] != '\0');
}

static void SimPatches_BuildingPlacementTool(__int64 param_1, char* param_2, char param_3, char param_4,
                                             unsigned __int64 param_5, unsigned int param_6,
                                             char param_7, char param_8)
{
    if (param_1 && param_2) {
        char tempName[128] = {};
        SafeCopyPlacementName(param_2, tempName, sizeof(tempName));
        float cx = 0.0f, cy = 0.0f, cz = 0.0f;
        if (ReadPlacementCursorSafe(param_1, &cx, &cy, &cz) && tempName[0] != '\0') {
            TsmScopedCsLock lock(&g_placementInitOnce, &g_placementCs);
            strncpy_s(g_lastPlacementName, sizeof(g_lastPlacementName), tempName, _TRUNCATE);
            g_lastPlacementX = cx;
            g_lastPlacementY = cy;
            g_lastPlacementZ = cz;
            g_lastPlacementTick = GetTickCount64();
            g_placementActive = true;
        } else {
            SimPatches_ClearPlacementActive();
        }
    } else {
        SimPatches_ClearPlacementActive();
    }

    ((UniversalFn)(g_exeBase + 0x2D77C0))(param_1, param_2, param_3, param_4, param_5, param_6, param_7, param_8);
}

static bool SimPatches_BlockAreaCloneTool()
{
    if (SaveSync_GetState() == SESSION_IDLE && !Determinism_SessionRunning())
        return false;
    *(uintptr_t*)(g_exeBase + WORLD_RVA + 0xD4C8) = 0;
    static ULONGLONG s_lastToast = 0;
    ULONGLONG now = GetTickCount64();
    if (now - s_lastToast > 2000) {
        s_lastToast = now;
        TwoStates_AddToast(Tr("⛔ Клонирование районов (копипаст) заблокировано в коопе для предотвращения рассинхрона!",
                              "⛔ Area cloning (copy/paste) is disabled in co-op to prevent desync!"), 3);
    }
    return true;
}

static void SimPatches_AreaCopyTool(__int64 a1, __int64 a2, __int64 a3, __int64 a4)
{
    if (SimPatches_BlockAreaCloneTool()) return;
    typedef void (*Fn)(__int64, __int64, __int64, __int64);
    ((Fn)(g_exeBase + 0x2317D0))(a1, a2, a3, a4);
}

static void SimPatches_AreaPasteTool(__int64 a1, __int64 a2, __int64 a3, __int64 a4)
{
    if (SimPatches_BlockAreaCloneTool()) return;
    typedef void (*Fn)(__int64, __int64, __int64, __int64);
    ((Fn)(g_exeBase + 0x2319C0))(a1, a2, a3, a4);
}

bool SimPatches_GetActivePlacementInfo(char* outName, size_t maxLen, float* outX, float* outY, float* outZ)
{
    if (!outName || maxLen == 0) return false;
    TsmScopedCsLock lock(&g_placementInitOnce, &g_placementCs);
    if (!g_placementActive) return false;

    if (g_exeBase) {
        BYTE* world = g_exeBase + WORLD_RVA;
        if (world) {
            uintptr_t toolPtr = 0;
            if (SafeReadPod<uintptr_t>(world + WORLD_SELECTED_TOOL_PTR_OFF, &toolPtr) && toolPtr == 0) {
                g_placementActive = false;
                g_lastPlacementName[0] = '\0';
                return false;
            }
        }
    }

    if (GetTickCount64() - g_lastPlacementTick > 200) {
        g_placementActive = false;
        g_lastPlacementName[0] = '\0';
        return false;
    }

    strncpy_s(outName, maxLen, g_lastPlacementName, _TRUNCATE);
    if (outX) *outX = g_lastPlacementX;
    if (outY) *outY = g_lastPlacementY;
    if (outZ) *outZ = g_lastPlacementZ;
    return true;
}

static bool InstallToolStubs()
{
    for (size_t i = 0; i < TOOL_CALL_COUNT; i++) {
        BYTE* call = g_exeBase + kToolCalls[i][0];
        int rel = 0;
        memcpy(&rel, call + 1, 4);
        if (*call != 0xE8 || kToolCalls[i][0] + 5 + rel != kToolCalls[i][1]) {
            Logf("republicmp  SIM_PATCHES: tool call at 0x%X differs - tool stubs not installed", kToolCalls[i][0]);
            return false;
        }
    }
    SIZE_T size = TOOL_STUB_SIZE * (TOOL_CALL_COUNT + 16);
    g_toolStubs = AllocNear(g_exeBase + 0x331063, size);
    if (!g_toolStubs) return false;
    DWORD old;
    VirtualProtect(g_toolStubs, size, PAGE_EXECUTE_READWRITE, &old);
    BYTE* common = g_toolStubs + TOOL_STUB_SIZE * TOOL_CALL_COUNT;
    EmitCommon(common);
    for (size_t i = 0; i < TOOL_CALL_COUNT; i++) {
        static const unsigned char jmpR10[] = { 0x41, 0xFF, 0xE2 };
        BYTE* p = g_toolStubs + TOOL_STUB_SIZE * i;
        // The copy line and depot tools go through their routes (lockstep/route_tools), which call them.
        unsigned __int64 target = kToolCalls[i][1] == 0x2D0740   ? (unsigned __int64)&RouteTools_LineCopyTool
                                  : kToolCalls[i][1] == 0x2CE7F0 ? (unsigned __int64)&RouteTools_DepotTool
                                  : kToolCalls[i][1] == 0x3EE750 ? (unsigned __int64)&RouteTools_SecondRoadTool
                                  : kToolCalls[i][1] == 0x3E95C0 ? (unsigned __int64)&RouteTools_GoThereTool
                                  : kToolCalls[i][1] == 0x3E7610 ? (unsigned __int64)&RouteTools_BojkaTool
                                  : kToolCalls[i][1] == 0x2CDDD0 ? (unsigned __int64)&RouteTools_JoinHubStopTool
                                  : kToolCalls[i][1] == 0x3E8A60 ? (unsigned __int64)&RouteTools_JoinHubTool
                                  : kToolCalls[i][1] == 0x2D55C0 ? (unsigned __int64)&RouteTools_WorkerRelocateTool
                                  : kToolCalls[i][1] == 0x2CD2E0 ? (unsigned __int64)&RouteTools_VehicleCopyTool
                                  : kToolCalls[i][1] == 0x2CF760 ? (unsigned __int64)&RouteTools_VehicleReplaceTool
                                  : kToolCalls[i][1] == 0x2D0160 ? (unsigned __int64)&RouteTools_VehicleReplaceAutoTool
                                  : kToolCalls[i][1] == 0x2D3250 ? (unsigned __int64)&RouteTools_VehicleToVehicleTool
                                  : kToolCalls[i][1] == 0x1F31D0 ? (unsigned __int64)&RouteTools_VehicleSendConstrTool
                                  : kToolCalls[i][1] == 0x317A50 ? (unsigned __int64)&BrushTools_Tree
                                  : kToolCalls[i][1] == 0x3C7AD0 ? (unsigned __int64)&BrushTools_Terrain
                                  : kToolCalls[i][1] == 0x3CCFE0 ? (unsigned __int64)&BrushTools_DemolishTrees
                                  : kToolCalls[i][1] == 0x3EBDD0 ? (unsigned __int64)&BrushTools_Topsoil
                                  : kToolCalls[i][1] == 0x43BA60 ? (unsigned __int64)&HoverTools_Waypoint
                                  : kToolCalls[i][1] == 0x43C2E0 ? (unsigned __int64)&HoverTools_SignErase
                                  : kToolCalls[i][1] == 0x43BD70 ? (unsigned __int64)&HoverTools_Sign
                                  : kToolCalls[i][1] == 0x43C5D0 ? (unsigned __int64)&HoverTools_RailPlace
                                  : kToolCalls[i][1] == 0x43D0C0 ? (unsigned __int64)&HoverTools_RailRemove
                                  : kToolCalls[i][1] == 0x43C3E0 ? (unsigned __int64)&HoverTools_Junction
                                  : kToolCalls[i][1] == 0x1EFAD0 ? (unsigned __int64)&SourceSlots_AddSourceTool
                                  : kToolCalls[i][1] == 0x1F1150 ? (unsigned __int64)&SourceSlots_CopySourceTool
                                  : kToolCalls[i][1] == 0x22F580 ? (unsigned __int64)&RoadSync_CtrlRectUpgradeTool
                                  : kToolCalls[i][1] == 0x22E8C0 ? (unsigned __int64)&RoadSync_CtrlRectDemolishTool
                                  : kToolCalls[i][1] == 0x22F270 ? (unsigned __int64)&RoadSync_ShiftCancelTool
                                  : kToolCalls[i][1] == 0x2D36D0 ? (unsigned __int64)&CargoSettings_AddStationTool
                                  : kToolCalls[i][1] == 0x2D4050 ? (unsigned __int64)&CargoSettings_AddStationDistTool
                                  : kToolCalls[i][1] == 0x2D77C0 ? (unsigned __int64)&SimPatches_BuildingPlacementTool
                                  : kToolCalls[i][1] == 0x2317D0 ? (unsigned __int64)&SimPatches_AreaCopyTool
                                  : kToolCalls[i][1] == 0x2319C0 ? (unsigned __int64)&SimPatches_AreaPasteTool
                                  : kToolCalls[i][1] == FN_TOOL_COPY_WEIGHTS_RVA ? (unsigned __int64)&BuildingSwitches_CopyWeightsTool
                                                                 : (unsigned __int64)(g_exeBase + kToolCalls[i][1]);
        p = EmitImm(p, 0x49, 0xBB, target); // mov r11, target
        p = EmitImm(p, 0x49, 0xBA, (unsigned __int64)common);                        // mov r10, common
        Emit(p, jmpR10, sizeof(jmpR10));
    }
    VirtualProtect(g_toolStubs, size, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), g_toolStubs, size);
    for (size_t i = 0; i < TOOL_CALL_COUNT; i++) {
        unsigned char call[5];
        if (!CallTo(kToolCalls[i][0], g_toolStubs + TOOL_STUB_SIZE * i, call)) return false;
        Write(g_exeBase + kToolCalls[i][0], call, 5);
    }
    return true;
}

void SimPatches_BeforeEarly(__int64 world)
{
    g_simThread = GetCurrentThreadId();
    if (g_on) {
        RecountPopulation(world);
        HeldFrame_BeforeEarly();
    }
    g_inPhase = true;
}

void SimPatches_AfterEarly()
{
    g_inPhase = false;
    SanitizeWorldVisibleVector();
    if (g_on) HeldFrame_AfterEarly(); // the pass left every building off the camera
    g_visibleFresh = false; // the native pass may have removed buildings
}

int SimPatches_LastPopulation() { return g_lastPopulation; }

// ---------------------------------------------------------------------------
// Render thread before Early (frame loop 105df3)
// ---------------------------------------------------------------------------
//
// The main loop schedules the next render at the end of a frame (47d320:
// start set, finished reset) and waits for it only after the next frame's
// Early (105eb8). So the render thread draws frame N while frame N+1's
// Prepare and Early run; vehicles test the vehicle ahead through scene-node
// matrices (699420), which rendering touches too, and two runs from the
// same save moved a vehicle differently with every random number equal.
// While the layer is on, the frame waits for that render to finish before
// it takes the renderer lock (where vanilla only takes the lock), so the
// render and the simulation never overlap. Costs frame rate, not visuals.

#define FRAME_LOCK_SITE 0x11D883   // call [EnterCriticalSection] on renderer+0x80
#define FRAME_LOCK_IMPORT 0x8B2830
#define RENDERER_RVA 0x9E03A0      // renderer object; +0x68 its "finished" event
#define RENDERER_FINISHED 0x68
#define RENDER_WAIT_MS 2000
static const unsigned char kFrameLockOriginal[6] = { 0xff, 0x15, 0xa7, 0x4f, 0x79, 0x00 };
typedef void (WINAPI* EnterCsFn)(LPCRITICAL_SECTION);
static volatile LONG g_renderWaitTimeouts = 0;

// The frame already waits at its very start (the timer Start hook, see
// SimPatches_WaitRender): the frame loop rescales the game timer there, and
// the interface on the render thread reads it (PowerTime) for its own
// countdowns. The wait here then returns at once; it stays for safety.
static void WaitRenderEvent(bool recordTelemetry)
{
    if (!g_exeBase) return;
    BYTE* renderer = nullptr;
    if (!SafeReadPod((BYTE* const*)(g_exeBase + RENDERER_RVA), &renderer) || !renderer ||
        !IsPointerLikeX64((uintptr_t)renderer)) {
        return;
    }
    HANDLE finished = nullptr;
    if (!SafeReadPod((HANDLE const*)(renderer + RENDERER_FINISHED), &finished) || !finished) {
        return;
    }
    const bool shouldRecord = recordTelemetry && (WaitForSingleObject(finished, 0) == WAIT_TIMEOUT);
    const int64_t waitT0 = shouldRecord ? DiagPerf_Now() : 0;
    if (WaitForSingleObject(finished, RENDER_WAIT_MS) == WAIT_TIMEOUT) {
        if (InterlockedIncrement(&g_renderWaitTimeouts) <= 3)
            Logf("republicmp  SIM_PATCHES: render took over %d ms - waiting before the next frame", RENDER_WAIT_MS);
        // A slow/background render must not overlap a deterministic tick.
        // The native wait at 105eb8 is unbounded too. (by SoylentGreed)
        WaitForSingleObject(finished, INFINITE);
    }
    if (shouldRecord) {
        DiagPerf_Record(DIAG_PERF_WAIT_RENDER, DiagPerf_Now() - waitT0);
    }
}

void SimPatches_WaitRender(bool recordTelemetry)
{
    if (!g_on) return;
    WaitRenderEvent(recordTelemetry);
}

void SimPatches_WaitRenderForHookInstall(void)
{
    WaitRenderEvent(false);
}

static void DetFrameLock(LPCRITICAL_SECTION cs)
{
    if (TwoStates_HasPendingSessionHooksInstall()) {
        SimPatches_WaitRenderForHookInstall();
        TwoStates_InstallPendingSessionHooksOnMainThread();
    }
    SimPatches_WaitRender(false);
    (*(EnterCsFn*)(g_exeBase + FRAME_LOCK_IMPORT))(cs);
}

// ---------------------------------------------------------------------------
// Interface searches (UI routine, render thread, 482b52)
// ---------------------------------------------------------------------------
//
// The game's search routine (424430) keeps its work and results in three
// vectors of the world (+14478 / +14490 / +144a8). The interface (317db0,
// called by the render thread at 482b52 under the renderer lock) searches
// there too, and the simulation's chooser (420350) draws a random number and
// picks only when the result pool is not empty - so what the interface last
// searched decided a vehicle's next target. While the layer is on, the
// interface searches in vectors of its own: the world's three headers are
// swapped for private ones around the call and put back. The renderer lock
// and the render wait before Early keep the simulation out meanwhile.
// (by SoylentGreed)

#define UI_ROUTINE_RVA 0x3367F0
#define UI_ROUTINE_CALL 0x4A8FC7
#define SEARCH_WORKSPACE_OFFSET 0x14530
#define SEARCH_WORKSPACE_SIZE 72 // three vector headers {begin, end, capacity}
#define GAME_TIMER_RVA_VIEW 0xA1EEF0
static const unsigned char kUiCallOriginal[5] = { 0xe8, 0x24, 0xd8, 0xe8, 0xff };
static BYTE g_privateSearch[SEARCH_WORKSPACE_SIZE] = {};
static volatile LONG g_uiEnclosed = 0;
static LARGE_INTEGER g_viewClock = {}, g_uiClock = {}, g_viewFrequency = {};

static float MeasureClockFps(LARGE_INTEGER* clockState)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!g_viewFrequency.QuadPart) QueryPerformanceFrequency(&g_viewFrequency);
    double dt = clockState->QuadPart ? double(now.QuadPart - clockState->QuadPart) / g_viewFrequency.QuadPart : 0.0;
    *clockState = now;
    if (dt < 0.001) dt = 0.001;  // at most 1000 FPS
    if (dt > 0.25) dt = 0.25;    // a stall (loading, alt-tab) does not throw the camera away
    return (float)(1.0 / dt);
}

void SimPatches_ResetSearches()
{
    // The private buffers are not part of the loaded world. Keep capacity,
    // but no pointer to a search result from the previous city. (by SoylentGreed)
    for (BYTE* workspace : { g_privateSearch, g_privateToolSearch })
        for (int i = 0; i < 3; i++) memcpy(workspace + i * 24 + 8, workspace + i * 24, 8);
    AcquireSRWLockExclusive(&g_saplingLock);
    g_saplingQueue.clear();
    ReleaseSRWLockExclusive(&g_saplingLock);
    NormalizeAllBuildingVisibility();
}

static __int64 DetUiRoutine(void* world)
{
    typedef __int64 (*UiFn)(void*);
    UiFn original = (UiFn)(g_exeBase + UI_ROUTINE_RVA);
    if (g_exeBase && (BYTE*)world == g_exeBase + WORLD_RVA && !Determinism_WorldLoading()) {
        SimPatches_SanitizeZombieOpenWindows(g_exeBase);
    }
    if (!g_on || !Determinism_IsActive() || Determinism_WorldLoading() || (BYTE*)world != g_exeBase + WORLD_RVA) {
        Determinism_PrivateScope privateRng;
        if ((BYTE*)world == g_exeBase + WORLD_RVA &&
            (SaveSync_IsWaitingLobbyActive() || (NativeMenu_IsHostOnNextLoad() && SaveSync_IsWorldLoaded()))) {
            SaveSync_EnforceWaitingLobbyHold();
            TwoStates_UiBegin();
            __int64 r = original(world);
            TwoStates_UiEnd();
            SaveSync_EnforceWaitingLobbyHold();
            return r;
        }
        return original(world);
    }
    const int64_t uiT0 = DiagPerf_Now();
    BYTE* shared = (BYTE*)world + SEARCH_WORKSPACE_OFFSET;
    BYTE saved[SEARCH_WORKSPACE_SIZE];
    memcpy(saved, shared, sizeof(saved));
    memcpy(shared, g_privateSearch, sizeof(saved));
    // The interface draws and picks the buildings' connection points (4a12e0: a building with
    // +115a set and +115c under its limit, the forklift paths' ports among them) and its windows
    // read the visible list: it gets this PC's view, as the tools do in Prepare and Late.
    bool view = !g_inPhase && VisibleIn();
    Determinism_PrivateScope privateRng;
    Determinism_UiSpeedBegin();
    const int64_t uiSwBeforeT0 = DiagPerf_Now();
    VehicleSwitches_Before(g_inPhase);
    BuildingSwitches_Before(g_inPhase);
    CargoSettings_Before(g_inPhase);
    SourceSlots_Before(g_inPhase);
    int64_t uiSwBeforeTicks = DiagPerf_Now() - uiSwBeforeT0;
    if (uiSwBeforeTicks < 0) uiSwBeforeTicks = 0;
    BYTE* uiTimer = g_exeBase + GAME_TIMER_RVA_VIEW;
    float savedUnscaledFps = *(float*)(uiTimer + 4);
    *(float*)(uiTimer + 4) = MeasureClockFps(&g_uiClock);
    __int64 r = original(world);
    *(float*)(uiTimer + 4) = savedUnscaledFps;
    // The cargo settings first: a half they put back is the same again for the switches.
    const int64_t uiSwAfterT0 = DiagPerf_Now();
    CargoSettings_After(g_inPhase);
    SourceSlots_After(g_inPhase);
    BuildingSwitches_After(g_inPhase);
    VehicleSwitches_After(g_inPhase);
    Commands_GuardSettings();
    int64_t uiSwAfterTicks = DiagPerf_Now() - uiSwAfterT0;
    if (uiSwAfterTicks < 0) uiSwAfterTicks = 0;
    DiagPerf_Record(DIAG_PERF_UI_SWITCHES, uiSwBeforeTicks + uiSwAfterTicks);
    Determinism_UiSpeedEnd();
    VisibleOut(view);
    memcpy(g_privateSearch, shared, sizeof(saved));
    memcpy(shared, saved, sizeof(saved));
    InterlockedIncrement(&g_uiEnclosed);
    DiagPerf_Record(DIAG_PERF_UI_ROUTINE, DiagPerf_Now() - uiT0);
    return r;
}

// ---------------------------------------------------------------------------
// Prepare at speed 0 (frame loop 105e56)
// ---------------------------------------------------------------------------
//
// Prepare (3d85a0) is this PC's view preparation; its camera object (14250)
// moves only while the game runs (142ef tests world+5a4) and is timed with
// PowerTime, so the camera drifted on its own and the paths that still read
// the camera followed. While the layer is on, Prepare runs with the speed
// word at 0; the frame controller raises it only for Early. (by SoylentGreed)

#define PREPARE_RVA 0x3F7670
#define PREPARE_CALL 0x11D8E6
#define WORLD_SPEED_OFFSET 0x5CC
static const unsigned char kPrepareCallOriginal[5] = { 0xe8, 0x85, 0x9d, 0x2d, 0x00 };

// The frame controller gives the game timer (exe+9d4ee0) the tick's fixed rate
// and pauses it on held frames, which is right for the simulation but not for
// this PC's camera: Prepare moves the camera with the timer, so at 150 FPS the
// keys moved it as if every frame were a whole tick (it flew off), or it stood
// on held frames and jumped on tick frames. For Prepare the timer carries this
// PC's real frame rate and runs; the tick's values are put back after it.
// Prepare runs at speed 0, so nothing of the simulation advances with it.
static float RealFrameRate()
{
    return MeasureClockFps(&g_viewClock);
}

static void DetPrepare(__int64 world)
{
    typedef void (*PrepareFn)(__int64);
    PrepareFn original = (PrepareFn)(g_exeBase + PREPARE_RVA);
    if (!g_on || !Determinism_IsActive() || Determinism_WorldLoading() || world != (__int64)(g_exeBase + WORLD_RVA)) {
        Determinism_PrivateScope privateRng;
        if (world == (__int64)(g_exeBase + WORLD_RVA) &&
            (SaveSync_IsWaitingLobbyActive() || (NativeMenu_IsHostOnNextLoad() && SaveSync_IsWorldLoaded()))) {
            SaveSync_EnforceWaitingLobbyHold();
            original(world);
            SaveSync_EnforceWaitingLobbyHold();
            return;
        }
        original(world);
        return;
    }
    const int64_t prepTotalT0 = DiagPerf_Now();
    BYTE** buildingsBegin = *(BYTE***)(g_exeBase + BUILDINGS_BEGIN_RVA);
    BYTE** buildingsEnd = *(BYTE***)(g_exeBase + BUILDINGS_END_RVA);
    BYTE** constructionsBegin = *(BYTE***)(g_exeBase + VEC_CONSTRUCTIONS_BEGIN_RVA);
    BYTE** constructionsEnd = *(BYTE***)(g_exeBase + VEC_CONSTRUCTIONS_END_RVA);
    bool emptied = CommandViewIn();
    g_commandFrame = true;
    Determinism_BeforePrepare();
    g_commandFrame = false;
    CommandViewOut(emptied, buildingsBegin, buildingsEnd, constructionsBegin, constructionsEnd);
    // Keep the native tool for previews. Held frames have no Early pass,
    // so refresh the local preview list before Prepare.
    g_visibleFresh = false;
    PrivateView kept;
    PrivateViewIn(kept);
    bool scope = Determinism_IsStepFrame();
    if (scope) Determinism_ToolScopeBegin();
    BYTE* timer = g_exeBase + GAME_TIMER_RVA_VIEW;
    BYTE tickTimer[13];
    memcpy(tickTimer, timer, sizeof(tickTimer));
    float fps = RealFrameRate();
    *(float*)timer = fps;
    *(float*)(timer + 4) = fps;
    *(int*)(timer + 8) = (int)fps;
    timer[12] = 0;
    HeldFrame_BeginCameraPrepare(fps);
    int64_t prepNativeTicks = 0;
    {
        Determinism_PrivateScope privateRng;
        const int64_t prepNativeT0 = DiagPerf_Now();
        original(world);
        prepNativeTicks = DiagPerf_Now() - prepNativeT0;
        if (prepNativeTicks < 0) prepNativeTicks = 0;
    }
    HeldFrame_EndCameraPrepare();
    memcpy(timer, tickTimer, sizeof(tickTimer));
    if (scope) Determinism_ToolScopeEnd();
    PrivateViewOut(kept);
    const int64_t prepTotalTicks = DiagPerf_Now() - prepTotalT0;
    const int64_t prepModTicks = (prepTotalTicks > prepNativeTicks) ? (prepTotalTicks - prepNativeTicks) : 0;
    DiagPerf_Record(DIAG_PERF_PREPARE_NATIVE, prepNativeTicks);
    DiagPerf_Record(DIAG_PERF_PREPARE_MOD, prepModTicks);
}

// Late runs even at speed 0: 547ef0 clamps road speeds without time passing;
// 333bd0 can roll weather with a zero timer, and 5cfea0 changes road wetness.
// Only the admitted tick may run these calls; loading paths stay native.
// The existing session patches already own citizen initialization and the
// building FPS branches; those are not patched twice. (by SoylentGreed)
static void DetPieceSpeed(void* network)
{
    if (!Determinism_IsActive() || Determinism_IsStepFrame())
        ((void (*)(void*))(g_exeBase + 0x56E3D0))(network);
}
static void DetWeather(void* world, unsigned long long init)
{
    if (!Determinism_IsActive() || Determinism_IsStepFrame())
        ((void (*)(void*, unsigned long long))(g_exeBase + 0x3527F0))(world, init);
}
static void DetRoadWeather(void* world, unsigned long long init)
{
    if (!Determinism_IsActive() || Determinism_IsStepFrame())
        ((void (*)(void*, unsigned long long))(g_exeBase + 0x5F7970))(world, init);
}
// Two more queues the Late body works off by frame, not by tick (30d6bc,
// 30d6c4): 12fd80 drains the list at world+11fa0 with a budget of 1000 per
// call, and 12ec40 counts world+11f80 up every frame and, every 20th, checks
// the buildings queued in world+11f88 (12eab0 queues them with +ca0 = 1 when
// a network or a building changes near them; 12e6d0 checks one, 12eba0
// clears the flag). Both are empty most of the time, which is why held
// frames looked harmless; after a construction command the PC with more
// held frames worked the queues off first. On the save path (42cd57) 12fd80
// stays native.
static void DetBuildingLinks(void* world, unsigned long long all)
{
    if (!Determinism_IsActive() || Determinism_IsStepFrame())
        ((void (*)(void*, unsigned long long))(g_exeBase + 0x148600))(world, all);
}
static void DetConnectionChecks(void* world)
{
    if (!Determinism_IsActive() || Determinism_IsStepFrame())
        ((void (*)(void*))(g_exeBase + 0x1474C0))(world);
}
// The ground-paint queue world+130d0 (filled by 40eaa0 when roads and
// buildings are built) is drained by 40ece0 at 3155f4 on every frame too: a
// held frame painted the ground of the newest construction on this PC first,
// and with commands captured those EditMask calls looked like a tool's.
static void DetGroundPaint(void* world)
{
    if (!Determinism_IsActive() || Determinism_IsStepFrame())
        ((void (*)(void*))(g_exeBase + 0x432D00))(world);
}
static std::atomic<unsigned long long> g_disasterHeldSkips{ 0 };

static void RecordDisasterHeldSkip(void* world)
{
    const unsigned long long skips = g_disasterHeldSkips.fetch_add(1, std::memory_order_relaxed) + 1ULL;
    if ((skips == 1ULL || (skips % 10000ULL) == 0ULL) && H && H->log) {
        float timer = 0.0f;
        if (world && IsPointerLikeX64((uintptr_t)world)) {
            (void)SafeReadPod((const BYTE*)world + 0xD300, &timer);
        }
        Logf("republicmp  SIM_PATCHES: DetDisasters skipped on held frame (skips=%llu, timer=%.3f)",
             skips, (double)timer);
    }
}

static void DetDisasters(void* world)
{
    if (!Determinism_IsActive() || Determinism_IsStepFrame()) {
        ((void (*)(void*))(g_exeBase + 0x4AB230))(world);
        return;
    }
    RecordDisasterHeldSkip(world);
}

unsigned long long SimPatches_GetDisasterHeldSkips()
{
    return g_disasterHeldSkips.load(std::memory_order_relaxed);
}

void SimPatches_TestDetDisastersHeldSkip(void* world)
{
    RecordDisasterHeldSkip(world);
}
// The building windows (6f8cc0, 7fc880) show a construction cost every frame
// through 1a48c0, whose 1a0570 starts with building +0x600 = +0x604 (1a0612).
// The simulation reads +0x600 (15e18e, 168900), so an open window changed
// what that building's construction charged on its PC only. The word is put
// back when the call made it the copy. (by SoylentGreed)
static float DetDisplayCost(void* world, BYTE* building, unsigned long long flag)
{
    typedef float (*CostFn)(void*, BYTE*, unsigned long long);
    CostFn original = (CostFn)(g_exeBase + 0x1BD5A0);
    if (!Determinism_IsActive() || !building) return original(world, building, flag);
    unsigned kept = 0;
    __try {
        kept = *(unsigned*)(building + 0x600);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return original(world, building, flag);
    }
    float r = original(world, building, flag);
    __try {
        unsigned now = *(unsigned*)(building + 0x600);
        if (now != kept && now == *(unsigned*)(building + 0x604)) *(unsigned*)(building + 0x600) = kept;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return r;
}
// The building tool's placing press: 2bade0 reads the left press at 2cc37c
// and places when the spot is valid. In lockstep that press becomes a
// placement command instead (world_sync/local_builds), and the game reads it
// as not pressed; every other read of the mouse in the tool stays real.
#define PLACE_PRESS_SITE 0x2E8F0C
#define PLACE_PRESS_IMPORT 0x8B1958 // C3D_INPUT::GetMouseLeftPress
static const unsigned char kPlacePressOriginal[6] = { 0xff, 0x15, 0x46, 0x8a, 0x5c, 0x00 };
typedef bool (*PressFn)(void* input);

static bool DetPlacePress(void* input)
{
    bool pressed = (*(PressFn*)(g_exeBase + PLACE_PRESS_IMPORT))(input);
    if (pressed && Determinism_IsActive() && LocalBuilds_PlacementPress()) return false;
    return pressed;
}

// The purchase window's Buy press (80cc60 reads it at 810943, from the
// interface): in lockstep it becomes a purchase command (lockstep/purchase),
// read from the caller's registers one frame up. (by SoylentGreed)
#define BUY_PRESS_SITE 0x852B02
static const unsigned char kBuyPressOriginal[6] = { 0xff, 0x15, 0x50, 0xee, 0x05, 0x00 };

static bool DetBuyPress(void* input)
{
    alignas(16) CONTEXT c = {};
    RtlCaptureContext(&c);
    bool pressed = (*(PressFn*)(g_exeBase + PLACE_PRESS_IMPORT))(input);
    if (pressed && (SaveSync_IsWaitingLobbyActive() || (NativeMenu_IsHostOnNextLoad() && SaveSync_IsWorldLoaded()))) {
        SaveSync_NotifyWaitingLobbyActionBlocked();
        return false;
    }
    if (!pressed || !Determinism_IsActive()) return pressed;
    DWORD64 base = 0;
    PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Rip, &base, nullptr);
    if (!f) return pressed;
    void* data = nullptr;
    DWORD64 frame = 0;
    RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, f, &c, &data, &frame, nullptr);
    return Purchase_OnPress(pressed, &c);
}

// The route tools (lockstep/route_tools): the stop pick 2b5120 of
// vehicle_addstop (2b2800) and line_addstop (2b4b03), and the copy line tool's
// mark 40cde0 (2b505c). (by SoylentGreed)
typedef unsigned __int64 U64;
static U64 DetStopPickVehicle(U64 w, U64 a2, U64 a3, U64 a4, U64 a5, U64 a6, U64* building, U64* node)
{
    return RouteTools_StopPick(0, w, a2, a3, a4, a5, a6, building, node);
}

static U64 DetStopPickLine(U64 w, U64 a2, U64 a3, U64 a4, U64 a5, U64 a6, U64* building, U64* node)
{
    return RouteTools_StopPick(1, w, a2, a3, a4, a5, a6, building, node);
}

static U64 DetLineMark(U64 w, U64 vehicle, U64 a3, U64 refused)
{
    return RouteTools_LineMark(w, vehicle, a3, refused);
}

// The depot tool's mark 40bd60 (2b3790): the tool's list is read from its caller's frame.
static U64 DetDepotMark(U64 w, U64 depot, U64 a3, U64 a4, U64 a5)
{
    U64* ret = (U64*)_AddressOfReturnAddress();
    return RouteTools_DepotMark(w, depot, a3, a4, a5, (U64)(ret + 1), *ret);
}
// The network picks take the node or edge nearest the line through the cursor
// along this PC's mouse ray (world +f60 minus the camera's position, then
// C3DVec3Normalize): 3c4850 (the hovered node or edge) and 3d4b40 (the road
// under a point), which the building tool calls to find what a building's
// access road joins, and 3ae610 and 3d05d0, which the planner's update 4fcaf0
// calls. With the cameras at other angles the same placement laid its access
// road on one PC only (a bus stop: one more construction site there, and the
// money split). While commands are made the ray points straight down on every
// PC; this PC's own hover and previews keep its mouse ray.
#define PICK_RAY_SITES 4
#define NORMALIZE_IMPORT 0x8B1118 // C3DVec3Normalize
static const unsigned kPickRaySites[PICK_RAY_SITES] = { 0x3E3A01, 0x3F3CAF, 0x3CD744, 0x3EF7D0 };
static const unsigned char kPickRayOriginal[PICK_RAY_SITES][6] = { { 0xff, 0x15, 0x11, 0xd7, 0x4c, 0x00 },
                                                                   { 0xff, 0x15, 0x63, 0xd4, 0x4b, 0x00 },
                                                                   { 0xff, 0x15, 0xce, 0x39, 0x4e, 0x00 },
                                                                   { 0xff, 0x15, 0x42, 0x19, 0x4c, 0x00 } };
static bool PickRaySitesAre()
{
    for (int i = 0; i < PICK_RAY_SITES; i++)
        if (memcmp(g_exeBase + kPickRaySites[i], kPickRayOriginal[i], 6) != 0) return false;
    return true;
}
typedef float* (*NormalizeFn)(float* out, const float* in);

static float* DetPickRay(float* out, const float* in)
{
    if (g_on && g_commandFrame) {
        out[0] = 0.0f;
        out[1] = -1.0f;
        out[2] = 0.0f;
        return out;
    }
    return (*(NormalizeFn*)(g_exeBase + NORMALIZE_IMPORT))(out, in);
}

// Cheat & dev key combinations (309d80, called from Late at 30d959: C+H+E,
// D+E+V, E+L+T, LCtrl+Z+Q) toggle world+0x9 / world+0xA and show the "Cheat mode
// enabled" popup on one PC only. Block the routine completely during any
// multiplayer session or waiting lobby and sanitize any cheat flags loaded from a save.
static void DetCheatKeys(void* world)
{
    bool blockCheats = Determinism_IsActive() || Commands_Capturing() ||
                       SaveSync_IsWaitingLobbyActive() ||
                       (NativeMenu_IsHostOnNextLoad() && SaveSync_IsWorldLoaded());
    if (blockCheats) {
        if (world) {
            __try {
                Commands_SanitizeCheatState((BYTE*)world);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }
        return;
    }
    ((void (*)(void*))(g_exeBase + CHEAT_KEYS_STEP_RVA))(world);
}

static void DetVehHighlightMain(void* vehicle, unsigned char a2, unsigned char a3, const float* colorRgba, unsigned char flag)
{
    HeldFrame_SubmitVehicleHighlight(vehicle, a2, a3, colorRgba, flag, false);
}

static void DetVehHighlightExtra(void* vehicle, unsigned char a2, unsigned char a3, const float* colorRgba, unsigned char flag)
{
    HeldFrame_SubmitVehicleHighlight(vehicle, a2, a3, colorRgba, flag, true);
}

#define HOVER_PICK_RVA 0x30DD10
static void DetHoverPick(__int64 world)
{
    typedef void (*HoverPickFn)(__int64);
    HoverPickFn original = (HoverPickFn)(g_exeBase + HOVER_PICK_RVA);
    if (!g_on || !Determinism_IsActive() || Determinism_WorldLoading() || world != (__int64)(g_exeBase + WORLD_RVA)) {
        Determinism_PrivateScope privateRng;
        SanitizeWorldVisibleVector();
        original(world);
        return;
    }
    PrivateView kept;
    PrivateViewIn(kept);
    SanitizeWorldVisibleVector();
    {
        Determinism_PrivateScope privateRng;
        original(world);
    }
    PrivateViewOut(kept);
}

#define STEP_CALL_COUNT 40
static const unsigned kStepCalls[STEP_CALL_COUNT] = { 0x32CBEC, 0x32CBF8, 0x32CC04, 0x32C1F0, 0x32C1FA, 0x32BED8, 0x32BEE0, 0x334034, 0x72F2F9, 0x72F3E8, 0x72F52E, 0x730769, 0x7307BD, 0x83D4A6, 0x83D59C, 0x83D6C0, 0x2CE220, 0x2D05E3, 0x2D0B3C, 0x2CF20E, 0x2D366A, 0x2D5B43, 0x2CDB72, 0x2CFF3F, 0x2D00AB, 0x2D04BF, 0x1F37D6, 0x1F3AB8, CHEAT_KEYS_CALL_RVA, 0x274715, 0x43043F, 0x430458, 0x430CC6, 0x430CDD, 0x4318D3, 0x4318EB, 0x432499, 0x4324AE, 0x11D9C9, 0x32C1DE };
static const unsigned kStepTargets[STEP_CALL_COUNT] = { 0x56E3D0, 0x56E3D0, 0x56E3D0, 0x3527F0, 0x5F7970, 0x148600, 0x1474C0, 0x432D00, 0x1BD5A0, 0x1BD5A0, 0x1BD5A0, 0x1BD5A0, 0x1BD5A0, 0x1BD5A0, 0x1BD5A0, 0x1BD5A0, 0x2D0C00, 0x2D0C00, 0x430D40, 0x42FC30, 0x430D40, 0x42FC30, 0x42FC30, 0x42FC30, 0x42FC30, 0x42FC30, 0x42FC30, 0x42FC30, CHEAT_KEYS_STEP_RVA, 0x41BCE0, 0x6A22E0, 0x69FDE0, 0x6A22E0, 0x69FDE0, 0x6A22E0, 0x69FDE0, 0x6A22E0, 0x69FDE0, HOVER_PICK_RVA, 0x4AB230 };
static const int kStepSlots[STEP_CALL_COUNT] = { 6, 6, 6, 7, 8, 9, 10, 11, 12, 12, 12, 12, 12, 12, 12, 12, 15, 16, 17, 18,
                                                 17, 18, 18, 18, 18, 18, 18, 18, 20, 21,
                                                 22, 23, 22, 23, 22, 23, 22, 23,
                                                 24, 25 }; // relay slot of each site
static bool VerifyStepCalls()
{
    for (int i = 0; i < STEP_CALL_COUNT; i++) {
        BYTE* call = g_exeBase + kStepCalls[i];
        int rel = 0;
        memcpy(&rel, call + 1, 4);
        if (*call != 0xE8 || kStepCalls[i] + 5 + rel != kStepTargets[i]) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Install, apply, restore
// ---------------------------------------------------------------------------

// A relay page near the exe: one `jmp [rip+0]` per target, 16 bytes apart.
static BYTE* g_relay = nullptr;
#define RELAY_SLOTS 27

// ---------------------------------------------------------------------------
// RenderWorld (0x4A8D15 -> 0x0000D7B0): bit-exact terrain position restore
// ---------------------------------------------------------------------------
// The F1 wireframe pass ([ENGINE+0x1C] != 0) and overlay passes (+0x23..+0x28)
// shift C3D_TERRAIN::position.y by +0.3f before rendering and -0.3f afterward.
// Because IEEE-754 fl(fl(y + 0.3f) - 0.3f) != y (~1.3% of floats), F1 causes a
// permanent 1-ULP shift on terrain+0x888/+0x894/+0x40C on the F1 peer only.
// Snapshot GetPosition before 0x0000D7B0 and restore bit-exact if drifted.
static const unsigned char kRenderWorldCallOriginal[5] = { 0xE8, 0x96, 0x4A, 0xB6, 0xFF };
typedef float* (__fastcall* TerrainGetPosFn)(void* terrain, float out[3]);
typedef void (__fastcall* TerrainSetPosFn)(void* terrain, const float pos[3]);
typedef void (__fastcall* RenderWorldFn)(__int64 a, __int64 b, __int64 c, __int64 d);
static std::atomic<unsigned long long> g_terrainPosDriftFixes{ 0 };
static volatile LONG g_terrainPosDriftLogged = 0;

static bool ReadTerrainPosSafe(void* terrain, TerrainGetPosFn getPos, float out[3])
{
    if (!terrain || !getPos || !out) return false;
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        float tmp[3] = { 0.0f, 0.0f, 0.0f };
        float* res = getPos(terrain, tmp);
        if (res && res != tmp) {
            memcpy(out, res, sizeof(float) * 3u);
        } else {
            memcpy(out, tmp, sizeof(float) * 3u);
        }
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static bool WriteTerrainPosSafe(void* terrain, TerrainSetPosFn setPos, const float pos[3])
{
    if (!terrain || !setPos || !pos) return false;
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        float copy[3] = { pos[0], pos[1], pos[2] };
        setPos(terrain, copy);
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static bool RestoreTerrainPosAroundRender(
    void* terrain, TerrainGetPosFn getPos, TerrainSetPosFn setPos,
    void (*renderBody)(void*), void* renderCtx)
{
    float savedPos[3] = { 0.0f, 0.0f, 0.0f };
    const bool haveSaved = ReadTerrainPosSafe(terrain, getPos, savedPos);
    if (renderBody) {
        renderBody(renderCtx);
    }
    if (!haveSaved || !setPos) return false;

    float afterPos[3] = { 0.0f, 0.0f, 0.0f };
    if (!ReadTerrainPosSafe(terrain, getPos, afterPos)) return false;
    if (memcmp(afterPos, savedPos, sizeof(savedPos)) == 0) return false;

    if (!WriteTerrainPosSafe(terrain, setPos, savedPos)) return false;
    const unsigned long long fixes = g_terrainPosDriftFixes.fetch_add(1, std::memory_order_relaxed) + 1ULL;
    if (InterlockedCompareExchange(&g_terrainPosDriftLogged, 1, 0) == 0 && H && H->log) {
        Logf("republicmp  SIM_PATCHES: F1/overlay terrain pos drift restored (before=(%.9g,%.9g,%.9g) after=(%.9g,%.9g,%.9g) fixes=%llu)",
             (double)savedPos[0], (double)savedPos[1], (double)savedPos[2],
             (double)afterPos[0], (double)afterPos[1], (double)afterPos[2],
             fixes);
    }
    return true;
}

struct RenderWorldCallCtx {
    RenderWorldFn original;
    __int64 a;
    __int64 b;
    __int64 c;
    __int64 d;
};

static void InvokeRenderWorldOriginal(void* ctx)
{
    const RenderWorldCallCtx* c = (const RenderWorldCallCtx*)ctx;
    if (c && c->original) c->original(c->a, c->b, c->c, c->d);
}

static void __fastcall DetRenderWorld(__int64 a, __int64 b, __int64 c, __int64 d)
{
    RenderWorldFn original = (RenderWorldFn)(g_exeBase + RENDER_WORLD_FN_RVA);
    if ((!g_on && !Determinism_SessionRunning()) || Determinism_WorldLoading()) {
        original(a, b, c, d);
        return;
    }
    BYTE* engine = nullptr;
    void* terrain = nullptr;
    TerrainGetPosFn getPos = nullptr;
    TerrainSetPosFn setPos = nullptr;
    if (SafeReadPod(g_exeBase + SAPLING_ENGINE_RVA, &engine) &&
        IsPointerLikeX64((uintptr_t)engine) &&
        SafeReadPod(engine + ENGINE_TERRAIN_OFFSET, &terrain) &&
        IsPointerLikeX64((uintptr_t)terrain)) {
        (void)SafeReadPod(g_exeBase + IMPORT_TERRAIN_GET_POS_RVA, &getPos);
        (void)SafeReadPod(g_exeBase + IMPORT_TERRAIN_SET_POS_RVA, &setPos);
    }
    RenderWorldCallCtx ctx = { original, a, b, c, d };
    (void)RestoreTerrainPosAroundRender(terrain, getPos, setPos, InvokeRenderWorldOriginal, &ctx);
}

bool SimPatches_TestRenderWorldTerrainPosRestore(
    void* terrain,
    float* (*getPosFn)(void*, float[3]),
    void (*setPosFn)(void*, const float[3]),
    void (*renderBody)(void*),
    void* renderCtx)
{
    return RestoreTerrainPosAroundRender(terrain, getPosFn, setPosFn, renderBody, renderCtx);
}

unsigned long long SimPatches_GetTerrainPosDriftFixes()
{
    return g_terrainPosDriftFixes.load(std::memory_order_relaxed);
}

static bool CallTo(unsigned int site, BYTE* target, unsigned char out[5])
{
    long long rel = (long long)target - (long long)(g_exeBase + site + 5);
    if (rel < INT_MIN || rel > INT_MAX) return false;
    int rel32 = (int)rel;
    out[0] = 0xe8;
    memcpy(out + 1, &rel32, 4);
    return true;
}

#define BUILDING_RENDER_PASS_RVA 0x2F90A0
static const unsigned char kBuildingRenderExpect[18] = { 0x40, 0x55, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24, 0xC0, 0xCE, 0xFF, 0xFF };
typedef void* (*BuildingRenderPassFn)(void* rcx, void* rdx, void* r8, void* r9);
static BuildingRenderPassFn o_buildingRenderPass = nullptr;
static SRWLOCK g_buildingVisSimLock = SRWLOCK_INIT;

void SimPatches_AcquireBuildingVisSimLock(void)
{
    AcquireSRWLockExclusive(&g_buildingVisSimLock);
}

void SimPatches_ReleaseBuildingVisSimLock(void)
{
    ReleaseSRWLockExclusive(&g_buildingVisSimLock);
}

void RestoreVisibleKeptSafe(VisibleKept* kept, size_t keptCount)
{
    if (!kept || keptCount == 0) return;
    DiagLog_BeginSafeSeh();
    size_t i = 0;
    while (i < keptCount) {
        volatile size_t cur = i;
        __try {
            for (; i < keptCount; i++) {
                cur = i;
                if (!kept[i].building) continue;
                kept[i].building[0x115A] = kept[i].visible;
                *(float*)(kept[i].building + 0x115C) = kept[i].distance;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            i = cur + 1u;
        }
    }
    DiagLog_EndSafeSeh();
}

static void NormalizeVisibleKeptEntries(VisibleKept* kept, size_t keptCount)
{
    if (!kept) return;
    for (size_t i = 0; i < keptCount; ++i) {
        kept[i].visible = 0;
        kept[i].distance = 100000.0f;
    }
}

static void CollectAndApplyRenderPassVisible(VisibleKept* keptBuf, size_t maxCap,
                                             size_t* outKeptCount, bool enforceOffCameraRestore)
{
    size_t keptCount = 0;
    *outKeptCount = 0;
    DiagLog_BeginSafeSeh();
    __try {
        typedef void* (*PositionFn)(void* node, float* out);
        typedef float (*ZDistanceFn)(void* camera, float* position);
        PositionFn position = *(PositionFn*)(g_exeBase + NODE_POSITION_IMPORT);
        ZDistanceFn zDistance = *(ZDistanceFn*)(g_exeBase + CAMERA_ZDISTANCE_IMPORT);
        BYTE** it = *(BYTE***)(g_exeBase + BUILDINGS_BEGIN_RVA);
        BYTE** end = *(BYTE***)(g_exeBase + BUILDINGS_END_RVA);
        if (it && end > it && position && zDistance) {
            for (; it < end && keptCount < maxCap; ++it) {
                BYTE* b = *it;
                if (!b) continue;
                BYTE* type = *(BYTE**)(b + 0x318);
                if (type) {
                    float at[4] = {};
                    position(b + 0x320, at);
                    float dist = zDistance(g_exeBase + CAMERA_RVA, at);
                    if (dist < 4000.0f && isfinite(dist)) {
                        keptBuf[keptCount].building = b;
                        keptBuf[keptCount].visible = enforceOffCameraRestore ? (BYTE)0 : b[0x115A];
                        keptBuf[keptCount].distance = enforceOffCameraRestore ? 100000.0f : *(float*)(b + 0x115C);
                        keptCount++;
                        *outKeptCount = keptCount;
                        b[0x115A] = 1;
                        *(float*)(b + 0x115C) = dist;
                    }
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

static void* InvokeBuildingRenderPassWithRestore(
    void* rcx, void* rdx, void* r8, void* r9,
    VisibleKept* keptBuf, size_t keptCount, bool* inPassFlag)
{
    *inPassFlag = true;
    void* res = nullptr;
    __try {
        res = o_buildingRenderPass(rcx, rdx, r8, r9);
    } __finally {
        RestoreVisibleKeptSafe(keptBuf, keptCount);
        *inPassFlag = false;
    }
    return res;
}

void SimPatches_TestBuildingRenderPassRestore(
    VisibleKept* kept, size_t keptCount, void (*passBody)(void*), void* ctx, bool* outInPassAfter)
{
    g_tlsInBuildingRenderPass = true;
    __try {
        if (passBody) passBody(ctx);
    } __finally {
        RestoreVisibleKeptSafe(kept, keptCount);
        g_tlsInBuildingRenderPass = false;
    }
    if (outInPassAfter) *outInPassAfter = g_tlsInBuildingRenderPass;
}

void SimPatches_RunBuildingRenderPassWithSimLockForTest(
    VisibleKept* kept, size_t keptCount, bool enforceOffCameraRestore,
    void (*passBody)(void*), void* ctx)
{
    SimPatches_AcquireBuildingVisSimLock();
    if (enforceOffCameraRestore) {
        NormalizeVisibleKeptEntries(kept, keptCount);
    }
    g_tlsInBuildingRenderPass = true;
    __try {
        if (passBody) passBody(ctx);
    } __finally {
        RestoreVisibleKeptSafe(kept, keptCount);
        g_tlsInBuildingRenderPass = false;
        SimPatches_ReleaseBuildingVisSimLock();
    }
}

static void* RunLockedBuildingRenderPassBody(void* rcx, void* rdx, void* r8, void* r9)
{
    BYTE** ptrs[2] = { nullptr, nullptr };
    if (!SafeMemcpyPod(ptrs, g_exeBase + BUILDINGS_BEGIN_RVA, sizeof(ptrs)) || !ptrs[0] || ptrs[1] <= ptrs[0]) {
        return o_buildingRenderPass(rcx, rdx, r8, r9);
    }
    const size_t total = (size_t)(ptrs[1] - ptrs[0]);
    if (total == 0 || total >= 100000) {
        return o_buildingRenderPass(rcx, rdx, r8, r9);
    }
    const bool enforceOffCamera =
        g_on && Determinism_IsActive() && !(g_visibleIn && GetCurrentThreadId() == g_simThread);
    g_tlsRenderKept.clear();
    g_tlsRenderKept.resize(total);
    size_t keptCount = 0;
    CollectAndApplyRenderPassVisible(g_tlsRenderKept.data(), total, &keptCount, enforceOffCamera);
    void* res = InvokeBuildingRenderPassWithRestore(
        rcx, rdx, r8, r9, g_tlsRenderKept.data(), keptCount, &g_tlsInBuildingRenderPass);
    g_tlsRenderKept.clear();
    return res;
}

static void* HookedBuildingRenderPass(void* rcx, void* rdx, void* r8, void* r9)
{
    if (Determinism_WorldLoading() || !SafeIsWorldLoaded(g_exeBase) || !o_buildingRenderPass ||
        g_tlsInBuildingRenderPass || (g_inPhase && GetCurrentThreadId() == g_simThread)) {
        return o_buildingRenderPass ? o_buildingRenderPass(rcx, rdx, r8, r9) : nullptr;
    }
    SimPatches_AcquireBuildingVisSimLock();
    void* res = nullptr;
    __try {
        res = RunLockedBuildingRenderPassBody(rcx, rdx, r8, r9);
    } __finally {
        SimPatches_ReleaseBuildingVisSimLock();
    }
    return res;
}

typedef void (__fastcall* C3dSaveOriginalValuesFn)(void* material);
typedef void (__fastcall* C3dChangeValuesToFn)(void* material, const float color[4]);
typedef void (__fastcall* C3dRestoreOriginalValuesFn)(void* material);

static C3dSaveOriginalValuesFn    o_c3dSaveOriginalValues    = nullptr;
static C3dChangeValuesToFn        o_c3dChangeValuesTo        = nullptr;
static C3dRestoreOriginalValuesFn o_c3dRestoreOriginalValues = nullptr;

static void __fastcall H_C3dSaveOriginalValues(void* material)
{
    if (!SafeIsValidMaterial(material)) {
        static unsigned s_blockedCount = 0;
        if (H && H->log && ((++s_blockedCount <= 10) || (s_blockedCount % 1000 == 0))) {
            Logf("republicmp  STABILITY: intercepted invalid C3D_MATERIAL (%p) in SaveOriginalValues (count=%u)", material, s_blockedCount);
        }
        return;
    }
    DiagLog_BeginSafeSeh();
    __try {
        if (o_c3dSaveOriginalValues) o_c3dSaveOriginalValues(material);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (H && H->log) Logf("republicmp  STABILITY: SEH caught exception in SaveOriginalValues for material %p", material);
    }
    DiagLog_EndSafeSeh();
}

static void __fastcall H_C3dChangeValuesTo(void* material, const float color[4])
{
    if (!SafeIsValidMaterial(material)) return;
    DiagLog_BeginSafeSeh();
    __try {
        if (o_c3dChangeValuesTo) o_c3dChangeValuesTo(material, color);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (H && H->log) Logf("republicmp  STABILITY: SEH caught exception in ChangeValuesTo for material %p", material);
    }
    DiagLog_EndSafeSeh();
}

static void __fastcall H_C3dRestoreOriginalValues(void* material)
{
    if (!SafeIsValidMaterial(material)) return;
    DiagLog_BeginSafeSeh();
    __try {
        if (o_c3dRestoreOriginalValues) o_c3dRestoreOriginalValues(material);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (H && H->log) Logf("republicmp  STABILITY: SEH caught exception in RestoreOriginalValues for material %p", material);
    }
    DiagLog_EndSafeSeh();
}

void SimPatches_TestC3dSaveOriginalValues(void* material)
{
    H_C3dSaveOriginalValues(material);
}

void SimPatches_TestC3dChangeValuesTo(void* material, const float color[4])
{
    H_C3dChangeValuesTo(material, color);
}

void SimPatches_TestC3dRestoreOriginalValues(void* material)
{
    H_C3dRestoreOriginalValues(material);
}

typedef void (__fastcall* C3dMeshRenderFn)(
    void* mesh, int p1, bool p2, bool p3, int p4, int p5,
    void* shaders, bool p7, void* buf1, unsigned int p9, unsigned int p10,
    void* buf2, unsigned int p12, unsigned int p13, float p14);
static C3dMeshRenderFn o_c3dMeshRender = nullptr;

static bool IsC3dMeshRenderSafe(const void* mesh, int p5)
{
    if (!mesh || !IsPointerLikeX64(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mesh)))) {
        return false;
    }
    const uint8_t* base = static_cast<const uint8_t*>(mesh);
    int submeshCount = 0;
    uint64_t submeshArr = 0;
    if (!SafeReadPod(base + C3D_MESH_SUBMESH_COUNT_OFFSET, &submeshCount)) {
        return false;
    }
    if (!SafeReadPod(base + C3D_MESH_SUBMESH_ARRAY_OFFSET, &submeshArr)) {
        return false;
    }
    if (submeshCount < 0) {
        return false;
    }
    if ((submeshCount > 0 || p5 != -1) && !IsPointerLikeX64(submeshArr)) {
        return false;
    }
    return true;
}

static void __fastcall H_C3dMeshRender(
    void* mesh, int p1, bool p2, bool p3, int p4, int p5,
    void* shaders, bool p7, void* buf1, unsigned int p9, unsigned int p10,
    void* buf2, unsigned int p12, unsigned int p13, float p14)
{
    if (!IsC3dMeshRenderSafe(mesh, p5)) {
        static ULONGLONG s_lastWarnTick = 0;
        static unsigned s_blockedCount = 0;
        ++s_blockedCount;
        const ULONGLONG now = GetTickCount64();
        if (H && H->log && (s_lastWarnTick == 0 || (now - s_lastWarnTick) >= 2000ULL)) {
            s_lastWarnTick = now;
            Logf("republicmp  STABILITY: skipped invalid C3D_MESH (%p, p5=%d) in C3D_MESH::Render (count=%u)",
                 mesh, p5, s_blockedCount);
        }
        return;
    }
    DiagLog_BeginSafeSeh();
    __try {
        if (o_c3dMeshRender) {
            o_c3dMeshRender(mesh, p1, p2, p3, p4, p5, shaders, p7, buf1, p9, p10, buf2, p12, p13, p14);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (H && H->log) {
            Logf("republicmp  STABILITY: SEH caught exception in C3D_MESH::Render for mesh %p", mesh);
        }
    }
    DiagLog_EndSafeSeh();
}

bool SimPatches_IsC3dMeshRenderSafeForTest(const void* mesh, int p5)
{
    return IsC3dMeshRenderSafe(mesh, p5);
}

void SimPatches_TestC3dMeshRender(void* mesh, int p1, bool p2, bool p3, int p4, int p5)
{
    H_C3dMeshRender(mesh, p1, p2, p3, p4, p5, nullptr, false, nullptr, 0u, 0u, nullptr, 0u, 0u, 0.0f);
}

// ---------------------------------------------------------------------------
// Terminal & Attached Aircraft Stand Arrival/Corridor Lock Sanitizer (0x6CD1E0)
// ---------------------------------------------------------------------------

static const unsigned char kVehArrivalStepExpect[15] = { 0x40, 0x53, 0x55, 0x56, 0x41, 0x54, 0x41, 0x57, 0x48, 0x81, 0xEC, 0xA0, 0x00, 0x00, 0x00 };
typedef void (__fastcall* VehicleArrivalStepFn)(void* vehicle);
static VehicleArrivalStepFn o_vehicleArrivalStep = nullptr;

static int GetVehicleCategory(BYTE* veh)
{
    if (!IsPointerLikeX64((uintptr_t)veh)) return -1;
    BYTE* vtype = *(BYTE**)(veh + VEH_TYPE_PTR_OFFSET);
    if (!IsPointerLikeX64((uintptr_t)vtype)) return -1;
    return *(int32_t*)(vtype + VEH_TYPE_CATEGORY_OFFSET);
}

static int GetBuildingBaySlotCount(BYTE* bld)
{
    if (!IsPointerLikeX64((uintptr_t)bld)) return 0;
    uintptr_t pBegin = *(uintptr_t*)(bld + BLD_BAY_POINTS_BEGIN_OFFSET);
    uintptr_t pEnd   = *(uintptr_t*)(bld + BLD_BAY_POINTS_END_OFFSET);
    if (pEnd <= pBegin || !IsPointerLikeX64(pBegin)) return 0;
    size_t count = (pEnd - pBegin) / BLD_BAY_POINT_STRIDE;
    return (count <= 32) ? (int)count : 0;
}

static bool ShouldReleaseCorridorLock(BYTE* bld, BYTE* lockVeh)
{
    if (!IsPointerLikeX64((uintptr_t)lockVeh)) return true;
    if (*(BYTE**)(lockVeh + VEH_CORRIDOR_LOCK_BLD_OFFSET) != bld) return true;
    const int cat = GetVehicleCategory(lockVeh);
    if (lockVeh[VEH_IS_RAIL_FLAG_OFFSET] != 0 || cat == 3 || cat == 4) return false;
    if (*(int32_t*)(lockVeh + VEH_BAY_SLOT_IDX_OFFSET) <= -10) return false;
    if (IsPointerLikeX64((uintptr_t)bld) && *(uintptr_t*)(bld + BLD_CONSTR_SITE_PTR_OFFSET) != 0) return false;
    if ((cat == 8 || cat == 10) && *(int32_t*)(lockVeh + VEH_HELI_FLIGHT_STATE_OFF) != 0) return true;
    if (cat == 8 &&
        *(uintptr_t*)(bld + BLD_ATTACHED_END_OFFSET) > *(uintptr_t*)(bld + BLD_ATTACHED_BEGIN_OFFSET)) {
        return true;
    }
    return (*(BYTE**)(lockVeh + VEH_BAY_TARGET_BLD_OFFSET) == nullptr &&
            *(int32_t*)(lockVeh + VEH_BAY_SLOT_IDX_OFFSET) == -1 &&
            *(int32_t*)(lockVeh + VEH_WAYPOINT_INDEX_OFFSET) >= 3);
}

static void SanitizeBuildingCorridorLock(BYTE* bld)
{
    if (!IsPointerLikeX64((uintptr_t)bld)) return;
    BYTE* lockVeh = *(BYTE**)(bld + BLD_CORRIDOR_LOCK_VEH_OFFSET);
    if (!lockVeh || !ShouldReleaseCorridorLock(bld, lockVeh)) return;
    *(BYTE**)(bld + BLD_CORRIDOR_LOCK_VEH_OFFSET) = nullptr;
    if (IsPointerLikeX64((uintptr_t)lockVeh) && *(BYTE**)(lockVeh + VEH_CORRIDOR_LOCK_BLD_OFFSET) == bld) {
        *(BYTE**)(lockVeh + VEH_CORRIDOR_LOCK_BLD_OFFSET) = nullptr;
    }
}

static void SanitizeTerminalAndAttachedLocks(BYTE* bld)
{
    if (!IsPointerLikeX64((uintptr_t)bld)) return;
    SanitizeBuildingCorridorLock(bld);
    BYTE** attBegin = *(BYTE***)(bld + BLD_ATTACHED_BEGIN_OFFSET);
    BYTE** attEnd   = *(BYTE***)(bld + BLD_ATTACHED_END_OFFSET);
    if (!IsPointerLikeX64((uintptr_t)attBegin) || attEnd <= attBegin || (attEnd - attBegin) > 32) return;
    for (BYTE** it = attBegin; it < attEnd; ++it) {
        SanitizeBuildingCorridorLock(*it);
    }
}

struct ReservedStandMatch {
    BYTE* hostBld;
    int   localSlot;
    int   globalSlot;
    float distSq;
};

static void ScanHostBldStandReservations(BYTE* hostBld, BYTE* veh, int baseSlotOffset, ReservedStandMatch* best)
{
    int slots = GetBuildingBaySlotCount(hostBld);
    if (slots <= 0) return;
    BYTE* ptsBase = *(BYTE**)(hostBld + BLD_BAY_POINTS_BEGIN_OFFSET);
    const float vx = *(const float*)(veh + VEH_POS_OFFSET + 0);
    const float vz = *(const float*)(veh + VEH_POS_OFFSET + 8);
    for (int s = 0; s < slots; ++s) {
        if (hostBld[BLD_BAY_STATE_BEGIN_OFFSET + s] == 0) continue;
        if (*(BYTE**)(hostBld + BLD_BAY_VEH_BEGIN_OFFSET + (size_t)s * 8) != veh) continue;
        const float* p2 = (const float*)(ptsBase + (size_t)s * BLD_BAY_POINT_STRIDE + 0x0C);
        const float dx = p2[0] - vx;
        const float dz = p2[2] - vz;
        const float d2 = dx * dx + dz * dz;
        if (!best->hostBld || d2 < best->distSq) {
            if (best->hostBld) {
                best->hostBld[BLD_BAY_STATE_BEGIN_OFFSET + best->localSlot] = 0;
                *(BYTE**)(best->hostBld + BLD_BAY_VEH_BEGIN_OFFSET + (size_t)best->localSlot * 8) = nullptr;
            }
            best->hostBld    = hostBld;
            best->localSlot  = s;
            best->globalSlot = baseSlotOffset + s;
            best->distSq     = d2;
        } else {
            hostBld[BLD_BAY_STATE_BEGIN_OFFSET + s] = 0;
            *(BYTE**)(hostBld + BLD_BAY_VEH_BEGIN_OFFSET + (size_t)s * 8) = nullptr;
        }
    }
}

static void PushVehicleWaypoint3f(BYTE* veh, const float* pt)
{
    uintptr_t begin = *(uintptr_t*)(veh + VEH_WAYPOINTS_BEGIN_OFFSET);
    uintptr_t end   = *(uintptr_t*)(veh + VEH_WAYPOINTS_END_OFFSET);
    uintptr_t cap   = *(uintptr_t*)(veh + VEH_WAYPOINTS_CAP_OFFSET);
    if (IsPointerLikeX64(begin) && end >= begin && end + 12 <= cap) {
        memcpy((void*)end, pt, 12);
        *(uintptr_t*)(veh + VEH_WAYPOINTS_END_OFFSET) = end + 12;
        return;
    }
    if (g_exeBase && g_exeBase[RVA_VEC_WAYPOINT_PUSH_BACK] != 0x00 &&
        g_exeBase[RVA_VEC_WAYPOINT_PUSH_BACK] != 0xC3) {
        typedef void(__fastcall* PushWaypointFn)(void* vec, const void* p);
        ((PushWaypointFn)(g_exeBase + RVA_VEC_WAYPOINT_PUSH_BACK))(veh + VEH_WAYPOINTS_BEGIN_OFFSET, pt);
    }
}

static void AssignReservedAircraftStandIfReady(BYTE* veh, BYTE* bld)
{
    if (GetVehicleCategory(veh) != 8) return;
    if (*(int32_t*)(veh + VEH_HELI_FLIGHT_STATE_OFF) != 0) return;
    if (*(int32_t*)(veh + VEH_BAY_SLOT_IDX_OFFSET) != -1) return;
    if (*(int32_t*)(veh + VEH_LINE_SLOT_IDX_OFFSET) != -1) return;

    ReservedStandMatch best = { nullptr, -1, -1, 1e30f };
    int runningSlots = GetBuildingBaySlotCount(bld);
    ScanHostBldStandReservations(bld, veh, 0, &best);

    BYTE** attBegin = *(BYTE***)(bld + BLD_ATTACHED_BEGIN_OFFSET);
    BYTE** attEnd   = *(BYTE***)(bld + BLD_ATTACHED_END_OFFSET);
    if (IsPointerLikeX64((uintptr_t)attBegin) && attEnd > attBegin && (attEnd - attBegin) <= 32) {
        for (BYTE** it = attBegin; it < attEnd; ++it) {
            BYTE* att = *it;
            ScanHostBldStandReservations(att, veh, runningSlots, &best);
            runningSlots += GetBuildingBaySlotCount(att);
        }
    }
    if (!best.hostBld || best.localSlot < 0) return;

    BYTE* hostLock = *(BYTE**)(best.hostBld + BLD_CORRIDOR_LOCK_VEH_OFFSET);
    BYTE* vehSelf  = *(BYTE**)(veh + 0x390);
    if (!IsPointerLikeX64((uintptr_t)vehSelf)) vehSelf = veh;
    if (hostLock != nullptr && hostLock != vehSelf) return;

    BYTE* oldLockBld = *(BYTE**)(veh + VEH_CORRIDOR_LOCK_BLD_OFFSET);
    if (IsPointerLikeX64((uintptr_t)oldLockBld) && *(BYTE**)(oldLockBld + BLD_CORRIDOR_LOCK_VEH_OFFSET) == vehSelf) {
        *(BYTE**)(oldLockBld + BLD_CORRIDOR_LOCK_VEH_OFFSET) = nullptr;
    }
    *(int32_t*)(veh + VEH_BAY_SLOT_IDX_OFFSET) = best.globalSlot;
    *(BYTE**)(best.hostBld + BLD_CORRIDOR_LOCK_VEH_OFFSET) = vehSelf;
    *(BYTE**)(veh + VEH_CORRIDOR_LOCK_BLD_OFFSET) = best.hostBld;
    *(uintptr_t*)(veh + 0x798) = 0;

    uintptr_t v7B8 = *(uintptr_t*)(veh + 0x7B8);
    uintptr_t v7C0 = *(uintptr_t*)(veh + 0x7C0);
    if (v7C0 > v7B8 && g_exeBase && g_exeBase[RVA_VEH_CLEAR_PATH_NODES] != 0x00 &&
        g_exeBase[RVA_VEH_CLEAR_PATH_NODES] != 0xC3) {
        ((void(__fastcall*)(void*))(g_exeBase + RVA_VEH_CLEAR_PATH_NODES))(veh);
    }
    *(uintptr_t*)(veh + 0x6A8) = *(uintptr_t*)(veh + 0x6A0);
    *(uintptr_t*)(veh + 0x6C0) = *(uintptr_t*)(veh + 0x6B8);
    *(uintptr_t*)(veh + VEH_WAYPOINTS_END_OFFSET) = *(uintptr_t*)(veh + VEH_WAYPOINTS_BEGIN_OFFSET);
    *(uintptr_t*)(veh + 0x758) = *(uintptr_t*)(veh + 0x750);
    *(int32_t*)(veh + VEH_WAYPOINT_INDEX_OFFSET) = 0;
    *(uint8_t*)(veh + VEH_CORNER_CUT_APPLIED_OFFSET) = 0;
    *(int32_t*)(veh + VEH_CORNER_TURN_ANGLE_OFFSET) = 0;
    *(float*)(veh + VEH_WAIT_TIMER_OFFSET) = 0.0f;
    *(uint8_t*)(veh + VEH_BAY_WAITING_FLAG_OFFSET) = 0;
    *(uint8_t*)(veh + VEH_BAY_ARRIVED_FLAG_OFFSET) = 0;

    BYTE* slotPts = *(BYTE**)(best.hostBld + BLD_BAY_POINTS_BEGIN_OFFSET) +
                    (size_t)best.localSlot * BLD_BAY_POINT_STRIDE;
    PushVehicleWaypoint3f(veh, (const float*)(slotPts + 0x0C));
    PushVehicleWaypoint3f(veh, (const float*)(slotPts + 0x00));
}

static void SanitizeVehicleArrivalBeforeStep(BYTE* veh)
{
    if (!IsPointerLikeX64((uintptr_t)veh)) return;
    BYTE* lockBld = *(BYTE**)(veh + VEH_CORRIDOR_LOCK_BLD_OFFSET);
    if (IsPointerLikeX64((uintptr_t)lockBld)) {
        SanitizeBuildingCorridorLock(lockBld);
    }
    BYTE* targetBld = *(BYTE**)(veh + VEH_BAY_TARGET_BLD_OFFSET);
    if (IsPointerLikeX64((uintptr_t)targetBld)) {
        SanitizeTerminalAndAttachedLocks(targetBld);
        AssignReservedAircraftStandIfReady(veh, targetBld);
    }
}

static void SanitizeVehicleArrivalAfterStep(BYTE* veh)
{
    if (!IsPointerLikeX64((uintptr_t)veh)) return;
    // Do NOT wipe targetBld (+0x528) or force +0xD39 = 1 on rail vehicles:
    // - RCO track builders (vehCat == 4 + rail construction skill at vehType + 0x85E0) rely on +0x528 != nullptr
    //   when wpCount == 0 for AssignBayPath (0x6B2C00), and wiping +0x528 with +0xD39 = 1 triggers 0x147B1F unassign/recall.
    // - Scheduled rail trains (vehCat == 3/4) natively handle wpIdx >= wpCount && (+0xD39 || +0xD3A) via
    //   0x6CE5FA..0x6CE67B -> 0x6D7DE0(veh, -1, 1), where 0x6D85EF reads +0x528 before orders[orderIdx - 1].
    BYTE* lockBld = *(BYTE**)(veh + VEH_CORRIDOR_LOCK_BLD_OFFSET);
    if (IsPointerLikeX64((uintptr_t)lockBld)) {
        SanitizeBuildingCorridorLock(lockBld);
    }
}

static void __fastcall HookedVehicleArrivalStep(void* vehicle)
{
    const bool sanitize = Determinism_IsActive();
    if (sanitize) {
        DiagLog_BeginSafeSeh();
        __try {
            SanitizeVehicleArrivalBeforeStep((BYTE*)vehicle);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        DiagLog_EndSafeSeh();
    }

    if (o_vehicleArrivalStep) {
        o_vehicleArrivalStep(vehicle);
    }

    if (sanitize) {
        DiagLog_BeginSafeSeh();
        __try {
            SanitizeVehicleArrivalAfterStep((BYTE*)vehicle);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        DiagLog_EndSafeSeh();
    }
}

void SimPatches_TestSanitizeVehicleArrival(void* vehicle)
{
    DiagLog_BeginSafeSeh();
    __try {
        SanitizeVehicleArrivalBeforeStep((BYTE*)vehicle);
        SanitizeVehicleArrivalAfterStep((BYTE*)vehicle);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

void SimPatches_TestHookedVehicleArrivalStep(void* vehicle)
{
    HookedVehicleArrivalStep(vehicle);
}

static const unsigned char kIsVehicleAtDepotOrStopExpect[18] = { 0x4D, 0x8B, 0xD0, 0x48, 0x85, 0xD2, 0x75, 0x03, 0x32, 0xC0, 0xC3, 0x48, 0x8B, 0x82, 0xB0, 0x05, 0x00, 0x00 };
static void* o_isVehicleAtDepotOrStop = nullptr;

static unsigned char IsVehicleAtDepotOrStopInner(const BYTE* bld, const BYTE* veh, unsigned char a4)
{
    if (!IsPointerLikeX64((uintptr_t)bld)) return 0;
    for (int depth = 0; depth < 16; ++depth) {
        const BYTE* parent = *(const BYTE* const*)(bld + 0x5B0);
        if (!parent) break;
        if (!IsPointerLikeX64((uintptr_t)parent)) return 0;
        bld = parent;
    }
    const BYTE* bldType = *(const BYTE* const*)(bld + 0x318);
    if (!IsPointerLikeX64((uintptr_t)bldType)) return 0;

    int32_t bldCat = *(const int32_t*)(bldType + 0x368);
    if (!veh) {
        if ((uint32_t)bldCat > 0x2Fu) return 0;
        return ((0x84000000C000ULL >> (uint32_t)bldCat) & 1ULL) != 0 ? 1 : 0;
    }
    if (!IsPointerLikeX64((uintptr_t)veh)) return 0;
    const BYTE* vehType = *(const BYTE* const*)(veh + 0x1748);
    if (!vehType) {
        if ((uint32_t)bldCat > 0x2Fu) return 0;
        return ((0x84000000C000ULL >> (uint32_t)bldCat) & 1ULL) != 0 ? 1 : 0;
    }
    if (!IsPointerLikeX64((uintptr_t)vehType)) return 0;

    int32_t vehCat = *(const int32_t*)(vehType + 0x2B8);
    if (bldCat == 0x0E) {
        int32_t bldSub = *(const int32_t*)(bldType + 0x36C);
        if (bldSub == 0x24) {
            if (g_exeBase && g_exeBase[0x6F1920] != 0x00 && g_exeBase[0x6F1920] != 0xC3) {
                typedef unsigned char (__fastcall* Sub24CheckFn)(const BYTE*, unsigned int);
                return ((Sub24CheckFn)(g_exeBase + 0x6F1920))(veh, (unsigned int)a4);
            }
            return a4 ? 1 : 0;
        }
        if (bldSub == 0x1B) {
            return (*(const uint8_t*)(vehType + 0x86D0) != 0 && vehCat == 1) ? 1 : 0;
        }
        return (vehCat == 1) ? 1 : 0;
    }
    if (bldCat == 0x0F) {
        return ((uint32_t)(vehCat - 3) <= 1u) ? 1 : 0;
    }
    if (vehCat == 6 && bldCat == 0x2A) return 1;
    if ((vehCat == 8 || vehCat == 0x0A) && bldCat == 0x2F) return 1;
    return 0;
}

static unsigned char __fastcall HookedIsVehicleAtDepotOrStop(const void* /*world*/, const BYTE* bld,
                                                             const BYTE* veh, unsigned char a4)
{
    unsigned char res = 0;
    DiagLog_BeginSafeSeh();
    __try {
        res = IsVehicleAtDepotOrStopInner(bld, veh, a4);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        res = 0;
    }
    DiagLog_EndSafeSeh();
    return res;
}

unsigned char SimPatches_TestIsVehicleAtDepotOrStop(const void* bld, const void* veh, unsigned char a4)
{
    return HookedIsVehicleAtDepotOrStop(nullptr, (const BYTE*)bld, (const BYTE*)veh, a4);
}

// Crash A: guard 0x41E9F0 (UpdateSignalBlock) against corrupt segment->signalBlock pointers
// such as 0x90 dereferenced at 0x41EA0C ([rdx+0x14]) or missing node ptr at 0x41EB5A ([rdx+0x08]).
static const unsigned char kUpdateSignalBlockExpect[16] = { 0x48, 0x89, 0x5C, 0x24, 0x18, 0x56, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0xF2, 0x48, 0x8B, 0xD9 };
typedef void (__fastcall* UpdateSignalBlockFn)(void* world, void* segPtr);
static UpdateSignalBlockFn o_updateSignalBlock = nullptr;

bool SimPatches_IsSignalSegmentSafe(const void* segPtr)
{
    if (!segPtr || !IsPointerLikeX64((uint64_t)(uintptr_t)segPtr)) {
        return false;
    }
    const uint8_t* seg = (const uint8_t*)segPtr;
    uint64_t sigBlockPtr = 0;
    if (!SafeReadPod(seg + SEG_SIGNAL_BLOCK_PTR_OFFSET, &sigBlockPtr)) {
        return false;
    }
    if (sigBlockPtr != 0) {
        if (!IsPointerLikeX64(sigBlockPtr)) {
            return false;
        }
        const uint8_t* sigBlock = (const uint8_t*)(uintptr_t)sigBlockPtr;
        uint32_t kind = 0;
        if (!SafeReadPod(sigBlock + SIGNAL_BLOCK_KIND_OFFSET, &kind)) {
            return false;
        }
        if (kind != SIGNAL_BLOCK_KIND_SKIP) {
            uint64_t nodePtr = 0;
            if (!SafeReadPod(sigBlock + SIGNAL_BLOCK_NODE_PTR_OFFSET, &nodePtr)) {
                return false;
            }
            return nodePtr != 0 && IsPointerLikeX64(nodePtr);
        }
    }
    uint64_t nodeBounds[2] = { 0, 0 };
    if (!SafeReadPod(seg + SEG_CONNECTED_NODES_BEGIN_OFF, &nodeBounds)) {
        return false;
    }
    const uint64_t beginAddr = nodeBounds[0];
    const uint64_t endAddr = nodeBounds[1];
    if (endAddr < beginAddr || ((endAddr - beginAddr) % sizeof(void*)) != 0) {
        return false;
    }
    const uint64_t count = (endAddr - beginAddr) / sizeof(void*);
    if (count > 1024ULL) {
        return false;
    }
    if (count > 0 && !IsPointerLikeX64(beginAddr)) {
        return false;
    }
    return true;
}

static bool __fastcall HookedUpdateSignalBlockImpl(void* world, void* segPtr)
{
    if (!SimPatches_IsSignalSegmentSafe(segPtr)) {
        static ULONGLONG s_lastWarnTick = 0;
        const ULONGLONG now = GetTickCount64();
        if (s_lastWarnTick == 0 || (now - s_lastWarnTick) >= 2000ULL) {
            s_lastWarnTick = now;
            Logf("republicmp  CRASH_FIX_A: skipped invalid signal segment %p in 0x41E9F0", segPtr);
        }
        return false;
    }
    if (o_updateSignalBlock) {
        o_updateSignalBlock(world, segPtr);
    }
    return true;
}

static void __fastcall HookedUpdateSignalBlock(void* world, void* segPtr)
{
    (void)HookedUpdateSignalBlockImpl(world, segPtr);
}

bool SimPatches_TestHookedUpdateSignalBlock(void* world, void* segPtr)
{
    return HookedUpdateSignalBlockImpl(world, segPtr);
}

static const BYTE kDrainVehDeleteExpect[16] = {
    0x48, 0x89, 0x4C, 0x24, 0x08, 0x55, 0x56, 0x57,
    0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57
};
static const BYTE kDrainCityDeleteExpect[17] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x56, 0x48, 0x83,
    0xEC, 0x20, 0x48, 0x8B, 0xB1, 0x08, 0x2A, 0x01, 0x00
};
typedef void(__fastcall* DrainDeleteQueueFn)(BYTE* world);
static DrainDeleteQueueFn o_drainVehDeleteQueue = nullptr;
static DrainDeleteQueueFn o_drainCityDeleteQueue = nullptr;
static DrainDeleteQueueFn g_testDrainVehOverride = nullptr;
static DrainDeleteQueueFn g_testDrainCityOverride = nullptr;

static bool ShouldSuppressDeferredDelete(const BYTE* world, bool isStepFrame, bool isApplying)
{
    return Determinism_IsActive() &&
           !Determinism_WorldLoading() &&
           g_exeBase != nullptr &&
           world == (g_exeBase + WORLD_RVA) &&
           !isStepFrame &&
           !isApplying;
}

static void HookedDrainQueueImpl(BYTE* world, bool isStepFrame, bool isApplying,
                                 DrainDeleteQueueFn testOverride, DrainDeleteQueueFn original)
{
    if (ShouldSuppressDeferredDelete(world, isStepFrame, isApplying)) {
        return;
    }
    DrainDeleteQueueFn fn = testOverride ? testOverride : original;
    if (fn) {
        fn(world);
    }
}

static void __fastcall HookedDrainVehDeleteQueue(BYTE* world)
{
    HookedDrainQueueImpl(world, Determinism_IsStepFrame(), Commands_IsApplying(),
                         g_testDrainVehOverride, o_drainVehDeleteQueue);
}

static void __fastcall HookedDrainCityDeleteQueue(BYTE* world)
{
    HookedDrainQueueImpl(world, Determinism_IsStepFrame(), Commands_IsApplying(),
                         g_testDrainCityOverride, o_drainCityDeleteQueue);
}

void SimPatches_DrainDeferredDeletesInCommand(BYTE* world, bool drainVeh, bool drainCity)
{
    if (!world) return;
    if (drainVeh) {
        HookedDrainQueueImpl(world, true, true, g_testDrainVehOverride, o_drainVehDeleteQueue);
    }
    if (drainCity) {
        HookedDrainQueueImpl(world, true, true, g_testDrainCityOverride, o_drainCityDeleteQueue);
    }
}

void SimPatches_SetDeferredDeleteOverridesForTest(void (*vehFn)(BYTE*), void (*cityFn)(BYTE*))
{
    g_testDrainVehOverride = vehFn;
    g_testDrainCityOverride = cityFn;
}

void SimPatches_InvokeDrainHooksForTest(BYTE* world, bool isStepFrame, bool isApplying)
{
    HookedDrainQueueImpl(world, isStepFrame, isApplying, g_testDrainVehOverride, o_drainVehDeleteQueue);
    HookedDrainQueueImpl(world, isStepFrame, isApplying, g_testDrainCityOverride, o_drainCityDeleteQueue);
}

typedef void (__fastcall* VecPtrPushBackFn)(void* vec, const void* elemPtr);
static VecPtrPushBackFn g_testDemolishPushOverride = nullptr;
static DrainDeleteQueueFn g_testDemolishRefreshOverride = nullptr;

static bool PtrVecContainsU64(const BYTE* vecHeader, U64 target)
{
    U64 bounds[2] = { 0, 0 };
    if (!SafeMemcpyPod(bounds, vecHeader, sizeof(bounds))) return false;
    const U64 beg = bounds[0];
    const U64 end = bounds[1];
    if (!beg || end <= beg || ((end - beg) % sizeof(U64)) != 0u) return false;
    const U64 count = (end - beg) / sizeof(U64);
    if (count > 200000ULL || !IsPointerLikeX64(beg) || !IsPointerLikeX64(end - sizeof(U64))) return false;
    const U64* it = (const U64*)(uintptr_t)beg;
    for (U64 i = 0; i < count; ++i) {
        U64 v = 0;
        if (!SafeReadPod(it + i, &v)) return false;
        if (v == target) return true;
    }
    return false;
}

static void PrunePtrFromVecSafe(BYTE* vecHeader, U64 target)
{
    U64 bounds[2] = { 0, 0 };
    if (!SafeMemcpyPod(bounds, vecHeader, sizeof(bounds))) return;
    const U64 beg = bounds[0];
    const U64 end = bounds[1];
    if (!beg || end <= beg || ((end - beg) % sizeof(U64)) != 0u) return;
    const U64 count = (end - beg) / sizeof(U64);
    if (count > 200000ULL || !IsPointerLikeX64(beg) || !IsPointerLikeX64(end - sizeof(U64))) return;
    DiagLog_BeginSafeSeh();
    __try {
        U64* base = (U64*)(uintptr_t)beg;
        U64* writeIt = base;
        for (U64 i = 0; i < count; ++i) {
            if (base[i] != target) {
                *writeIt++ = base[i];
            }
        }
        *(U64*)(vecHeader + 8) = (U64)(uintptr_t)writeIt;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

static bool DrainDemolishedBuildingsInner(
    BYTE* world, __int64 bld,
    VecPtrPushBackFn pushFn, DrainDeleteQueueFn refreshFn,
    bool pruneDeletedFromAux)
{
    const U64 target = (U64)bld;
    const bool wasInBuildings = pruneDeletedFromAux && PtrVecContainsU64(world + WORLD_BUILDINGS_OFFSET, target);
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        BYTE* demolVec = world + WORLD_SYNC_BLD_DEMOLISH_VEC_OFF;
        if (!PtrVecContainsU64(demolVec, target)) {
            pushFn(demolVec, &bld);
        }
        U64 aux1Saved[2] = { 0, 0 };
        U64 aux2Saved[2] = { 0, 0 };
        BYTE* aux1Vec = world + WORLD_SYNC_BLD_AUX1_VEC_OFF;
        BYTE* aux2Vec = world + WORLD_SYNC_BLD_AUX2_VEC_OFF;
        memcpy(aux1Saved, aux1Vec, sizeof(aux1Saved));
        memcpy(aux2Saved, aux2Vec, sizeof(aux2Saved));
        *(U64*)(aux1Vec + 8) = aux1Saved[0];
        *(U64*)(aux2Vec + 8) = aux2Saved[0];
        __try {
            refreshFn(world);
            ok = true;
        } __finally {
            memcpy(aux1Vec, aux1Saved, sizeof(aux1Saved));
            memcpy(aux2Vec, aux2Saved, sizeof(aux2Saved));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    if (ok && wasInBuildings && !PtrVecContainsU64(world + WORLD_BUILDINGS_OFFSET, target)) {
        PrunePtrFromVecSafe(world + WORLD_SYNC_BLD_AUX1_VEC_OFF, target);
        PrunePtrFromVecSafe(world + WORLD_SYNC_BLD_AUX2_VEC_OFF, target);
    }
    return ok;
}

bool SimPatches_DrainDemolishedBuildingsInCommand(BYTE* world, __int64 bld)
{
    if (!world || !bld) return false;
    VecPtrPushBackFn pushFn = g_testDemolishPushOverride
        ? g_testDemolishPushOverride
        : (g_exeBase ? (VecPtrPushBackFn)(g_exeBase + RVA_VEC_PTR_PUSH_BACK) : nullptr);
    DrainDeleteQueueFn refreshFn = g_testDemolishRefreshOverride
        ? g_testDemolishRefreshOverride
        : (g_exeBase ? (DrainDeleteQueueFn)(g_exeBase + RVA_REFRESH_SYNC_BUILDINGS) : nullptr);
    if (!pushFn || !refreshFn) return false;
    return DrainDemolishedBuildingsInner(world, bld, pushFn, refreshFn, g_testDemolishRefreshOverride == nullptr);
}

void SimPatches_SetDemolishDrainOverridesForTest(void (*pushFn)(void*, const void*), void (*refreshFn)(BYTE*))
{
    g_testDemolishPushOverride = pushFn;
    g_testDemolishRefreshOverride = refreshFn;
}

// ---------------------------------------------------------------------------
// Citizen Visual Mesh Placement & Work-Shift Speed Determinism ([cit + 0x670])
// ---------------------------------------------------------------------------

static const unsigned char kCitSet3dModelAnimExpect[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C,
    0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57
};
static const unsigned char kCitPlaceBldMeshExpect[17] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x48, 0x08, 0x55,
    0x56, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x68, 0xA9
};
static const unsigned char kCitPlaceSiteMeshExpect[15] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x10, 0x48,
    0x89, 0x70, 0x18, 0x55, 0x57, 0x41, 0x54
};
static const unsigned char kCitWorkShiftSpeedExpect[14] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0xF3, 0x0F,
    0x10, 0x4A, 0x70, 0x48, 0x8B, 0xDA
};

typedef void (__fastcall* CitSet3dModelAnimFn)(void* world, BYTE* cit, int animGroup);
typedef void (__fastcall* CitPlaceBldMeshFn)(void* world, BYTE* cit, void* bld, int slotIdx, unsigned char forceReposition);
typedef void (__fastcall* CitPlaceSiteMeshFn)(void* world, BYTE* cit);
typedef float (__fastcall* CitWorkShiftSpeedFn)(void* world, BYTE* cit);

static CitSet3dModelAnimFn o_citizenSet3dModelAnim = nullptr;
static CitPlaceBldMeshFn  o_citizenPlaceBldMesh  = nullptr;
static CitPlaceSiteMeshFn o_citizenPlaceSiteMesh = nullptr;
static CitWorkShiftSpeedFn o_citizenWorkShiftSpeed = nullptr;

static inline uint64_t CitizenShiftSplitMix64(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

float SimPatches_ComputeDeterministicCitizenShiftSpeedMul(
    int32_t firstNameId, int32_t surnameId, int32_t variantId,
    int32_t foreignNationId, uint64_t sessionSeed)
{
    const uint64_t packedIds = static_cast<uint64_t>(static_cast<uint32_t>(firstNameId)) |
                               (static_cast<uint64_t>(static_cast<uint32_t>(surnameId)) << 32);
    const uint64_t packedVar = static_cast<uint64_t>(static_cast<uint32_t>(variantId)) |
                               (static_cast<uint64_t>(static_cast<uint32_t>(foreignNationId)) << 32);
    uint64_t h = CitizenShiftSplitMix64(sessionSeed ^ 0x517CC1B727220A95ULL);
    h = CitizenShiftSplitMix64(h ^ packedIds);
    h = CitizenShiftSplitMix64(h ^ packedVar);
    const uint32_t frac24 = static_cast<uint32_t>(h >> 40);
    float mul = 0.8f + (static_cast<float>(frac24) * (0.4f / 16777216.0f));
    if (!(mul >= 0.8f)) mul = 0.8f;
    if (mul > 1.2f) mul = 1.2f;
    return mul;
}

static void ApplyCitizenShiftSpeedMulRaw(BYTE* cit, uint64_t sessionSeed)
{
    int32_t firstId = 0;
    int32_t surnameId = 0;
    int32_t variantId = 0;
    int32_t foreignId = 0;
    memcpy(&firstId, cit + CIT_FIRST_NAME_ID_OFFSET, sizeof(firstId));
    memcpy(&surnameId, cit + CIT_SURNAME_ID_OFFSET, sizeof(surnameId));
    memcpy(&variantId, cit + CIT_VARIANT_ID_OFFSET, sizeof(variantId));
    memcpy(&foreignId, cit + CIT_FOREIGN_NATION_OFFSET, sizeof(foreignId));
    const float mul = SimPatches_ComputeDeterministicCitizenShiftSpeedMul(
        firstId, surnameId, variantId, foreignId, sessionSeed);
    memcpy(cit + CIT_WORK_SPEED_MUL_OFFSET, &mul, sizeof(mul));
}

bool SimPatches_ApplyDeterministicCitizenShiftSpeedMul(unsigned char* cit, uint64_t sessionSeed)
{
    if (!cit || !IsPointerLikeX64(reinterpret_cast<uintptr_t>(cit))) return false;
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        ApplyCitizenShiftSpeedMulRaw(cit, sessionSeed);
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static void NormalizeAllCitizenShiftSpeedOnBase(BYTE* base)
{
    uintptr_t vecBegin = 0;
    size_t count = 0;
    if (!base || !SafeReadPtrVecBounds(base + WORLD_RVA + WORLD_CITIZENS_OFFSET, &vecBegin, &count, 500000u)) {
        return;
    }
    const uint64_t seed = Determinism_GetSeed();
    BYTE** begin = reinterpret_cast<BYTE**>(vecBegin);
    BYTE** end = begin + count;
    DiagLog_BeginSafeSeh();
    __try {
        for (BYTE** it = begin; it < end; ++it) {
            BYTE* cit = *it;
            if (!IsCanonicalAlignedPtrX64(cit)) continue;
            ApplyCitizenShiftSpeedMulRaw(cit, seed);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

template <typename Fn>
static inline void RunCitizenVisualPlacementIsolated(BYTE* cit, Fn&& fn)
{
    {
        Determinism_PrivateScope privRng(true);
        fn();
    }
    (void)SimPatches_ApplyDeterministicCitizenShiftSpeedMul(cit, Determinism_GetSeed());
}

static void __fastcall HookedCitizenSet3dModelAnim(void* world, BYTE* cit, int animGroup)
{
    if (!o_citizenSet3dModelAnim) return;
    if (!Determinism_IsActive()) {
        o_citizenSet3dModelAnim(world, cit, animGroup);
        return;
    }
    RunCitizenVisualPlacementIsolated(cit, [&]() {
        o_citizenSet3dModelAnim(world, cit, animGroup);
    });
}

static void __fastcall HookedCitizenPlaceBldMesh(void* world, BYTE* cit, void* bld,
                                                 int slotIdx, unsigned char forceReposition)
{
    if (!o_citizenPlaceBldMesh) return;
    if (!Determinism_IsActive()) {
        o_citizenPlaceBldMesh(world, cit, bld, slotIdx, forceReposition);
        return;
    }
    RunCitizenVisualPlacementIsolated(cit, [&]() {
        o_citizenPlaceBldMesh(world, cit, bld, slotIdx, forceReposition);
    });
}

static void __fastcall HookedCitizenPlaceSiteMesh(void* world, BYTE* cit)
{
    if (!o_citizenPlaceSiteMesh) return;
    if (!Determinism_IsActive()) {
        o_citizenPlaceSiteMesh(world, cit);
        return;
    }
    RunCitizenVisualPlacementIsolated(cit, [&]() {
        o_citizenPlaceSiteMesh(world, cit);
    });
}

static float __fastcall HookedCitizenWorkShiftSpeed(void* world, BYTE* cit)
{
    if (Determinism_IsActive()) {
        (void)SimPatches_ApplyDeterministicCitizenShiftSpeedMul(cit, Determinism_GetSeed());
    }
    return o_citizenWorkShiftSpeed ? o_citizenWorkShiftSpeed(world, cit) : 0.0f;
}

void SimPatches_RunCitizenVisualPlacementForTest(
    unsigned char* cit, void (*mockVisualBody)(unsigned char* cit, void* ctx), void* ctx)
{
    if (!Determinism_IsActive()) {
        if (mockVisualBody) mockVisualBody(cit, ctx);
        return;
    }
    RunCitizenVisualPlacementIsolated(cit, [&]() {
        if (mockVisualBody) mockVisualBody(cit, ctx);
    });
}

float SimPatches_RunCitizenWorkShiftSpeedForTest(
    void* world, unsigned char* cit, float (*mockOrigSpeedFn)(void* world, unsigned char* cit))
{
    CitWorkShiftSpeedFn prev = o_citizenWorkShiftSpeed;
    o_citizenWorkShiftSpeed = mockOrigSpeedFn;
    const float result = HookedCitizenWorkShiftSpeed(world, cit);
    o_citizenWorkShiftSpeed = prev;
    return result;
}

void SimPatches_TestBuildVehicleWaypoints(void* vehicle, unsigned char a2)
{
    // Native SOVIET64.exe 0x683240 early-exits at 0x6832EB when veh[0x67D] != 0 && veh[0xD39] != 0.
    // We intentionally no longer hook RVA_VEH_BUILD_WAYPOINTS or clear +0xD39 before it runs.
    (void)vehicle;
    (void)a2;
}

bool SimPatches_Install()
{
    bool late = InstallInlineHook(g_exeBase + LATE_RVA, (void*)&HookedLate, (void**)&o_late,
                                  kLateExpect, sizeof(kLateExpect), "republicmp late body");
    InstallInlineHook(g_exeBase + BUILDING_RENDER_PASS_RVA, (void*)&HookedBuildingRenderPass,
                      (void**)&o_buildingRenderPass, kBuildingRenderExpect,
                      sizeof(kBuildingRenderExpect), "republicmp building render pass");
    InstallInlineHook(g_exeBase + RVA_VEH_ARRIVAL_STEP, (void*)&HookedVehicleArrivalStep,
                      (void**)&o_vehicleArrivalStep, kVehArrivalStepExpect,
                      sizeof(kVehArrivalStepExpect), "republicmp vehicle arrival step");
    InstallInlineHook(g_exeBase + RVA_IS_VEHICLE_AT_DEPOT_OR_STOP, (void*)&HookedIsVehicleAtDepotOrStop,
                      &o_isVehicleAtDepotOrStop, kIsVehicleAtDepotOrStopExpect,
                      sizeof(kIsVehicleAtDepotOrStopExpect), "republicmp is_vehicle_at_depot");
    InstallInlineHook(g_exeBase + RVA_UPDATE_SIGNAL_BLOCK, (void*)&HookedUpdateSignalBlock,
                      (void**)&o_updateSignalBlock, kUpdateSignalBlockExpect,
                      sizeof(kUpdateSignalBlockExpect), "republicmp update_signal_block");
    InstallInlineHook(g_exeBase + FN_DRAIN_VEH_DELETE_QUEUE_RVA, (void*)&HookedDrainVehDeleteQueue,
                      (void**)&o_drainVehDeleteQueue, kDrainVehDeleteExpect,
                      sizeof(kDrainVehDeleteExpect), "republicmp drain_veh_delete_queue");
    InstallInlineHook(g_exeBase + FN_DRAIN_CITY_DELETE_QUEUE_RVA, (void*)&HookedDrainCityDeleteQueue,
                      (void**)&o_drainCityDeleteQueue, kDrainCityDeleteExpect,
                      sizeof(kDrainCityDeleteExpect), "republicmp drain_city_delete_queue");
    bool okCitAnim = InstallInlineHook(g_exeBase + RVA_CITIZEN_SET_3D_MODEL_ANIM, (void*)&HookedCitizenSet3dModelAnim,
                                       (void**)&o_citizenSet3dModelAnim, kCitSet3dModelAnimExpect,
                                       sizeof(kCitSet3dModelAnimExpect), "republicmp citizen_3d_model_anim");
    bool okCitBld = InstallInlineHook(g_exeBase + RVA_CITIZEN_PLACE_BLD_MESH, (void*)&HookedCitizenPlaceBldMesh,
                                      (void**)&o_citizenPlaceBldMesh, kCitPlaceBldMeshExpect,
                                      sizeof(kCitPlaceBldMeshExpect), "republicmp citizen_place_bld_mesh");
    bool okCitSite = InstallInlineHook(g_exeBase + RVA_CITIZEN_PLACE_SITE_MESH, (void*)&HookedCitizenPlaceSiteMesh,
                                       (void**)&o_citizenPlaceSiteMesh, kCitPlaceSiteMeshExpect,
                                       sizeof(kCitPlaceSiteMeshExpect), "republicmp citizen_place_site_mesh");
    bool okCitShift = InstallInlineHook(g_exeBase + RVA_CITIZEN_WORK_SHIFT_SPEED, (void*)&HookedCitizenWorkShiftSpeed,
                                        (void**)&o_citizenWorkShiftSpeed, kCitWorkShiftSpeedExpect,
                                        sizeof(kCitWorkShiftSpeedExpect), "republicmp citizen_work_shift_speed");
    Logf("republicmp  SIM_PATCHES: citizen shift-speed & visual mesh hooks (anim=%d bld=%d site=%d shift=%d)",
         okCitAnim ? 1 : 0, okCitBld ? 1 : 0, okCitSite ? 1 : 0, okCitShift ? 1 : 0);

    bool sitesOk = memcmp(g_exeBase + GETNODE_SITE, kGetNodeOriginal, 6) == 0 &&
                   memcmp(g_exeBase + SAPLING_RENDER_CALL, kSaplingRenderOriginal, 5) == 0 &&
                   memcmp(g_exeBase + SAPLING_LATE_CALL, kSaplingLateOriginal, 5) == 0 &&
                   memcmp(g_exeBase + FRAME_LOCK_SITE, kFrameLockOriginal, 6) == 0 &&
                   memcmp(g_exeBase + UI_ROUTINE_CALL, kUiCallOriginal, 5) == 0 &&
                   memcmp(g_exeBase + PREPARE_CALL, kPrepareCallOriginal, 5) == 0 &&
                   memcmp(g_exeBase + PLACE_PRESS_SITE, kPlacePressOriginal, 6) == 0 &&
                   memcmp(g_exeBase + BUY_PRESS_SITE, kBuyPressOriginal, 6) == 0 &&
                   memcmp(g_exeBase + RENDER_WORLD_CALL_RVA, kRenderWorldCallOriginal, 5) == 0 &&
                   PickRaySitesAre() && VerifyStepCalls();
    bool relays = false;
    if (sitesOk) g_relay = AllocNear(g_exeBase, 4096);
    if (g_relay) {
        DWORD old;
        VirtualProtect(g_relay, RELAY_SLOTS * 16, PAGE_EXECUTE_READWRITE, &old);
        void* targets[RELAY_SLOTS] = { (void*)&DetGetNode, (void*)&DetSaplingRender, (void*)&DetSaplingLate, (void*)&DetFrameLock,
                              (void*)&DetUiRoutine, (void*)&DetPrepare, (void*)&DetPieceSpeed, (void*)&DetWeather, (void*)&DetRoadWeather,
                              (void*)&DetBuildingLinks, (void*)&DetConnectionChecks, (void*)&DetGroundPaint, (void*)&DetDisplayCost,
                              (void*)&DetPlacePress, (void*)&DetBuyPress, (void*)&DetStopPickVehicle, (void*)&DetStopPickLine,
                              (void*)&DetLineMark, (void*)&DetDepotMark, (void*)&DetPickRay, (void*)&DetCheatKeys,
                              (void*)&HeldFrame_DrawStepVehicles, (void*)&DetVehHighlightMain, (void*)&DetVehHighlightExtra,
                              (void*)&DetHoverPick, (void*)&DetDisasters, (void*)&DetRenderWorld };
        for (int i = 0; i < RELAY_SLOTS; i++) {
            BYTE* r = g_relay + i * 16;
            r[0] = 0xff; r[1] = 0x25; r[2] = r[3] = r[4] = r[5] = 0;
            memcpy(r + 6, &targets[i], 8);
        }
        VirtualProtect(g_relay, RELAY_SLOTS * 16, PAGE_EXECUTE_READ, &old);
        FlushInstructionCache(GetCurrentProcess(), g_relay, RELAY_SLOTS * 16);
        unsigned char getNode[6], render[5], lateCall[5], frameLock[6], uiCall[5], prepareCall[5], placePress[6], buyPress[6],
            renderWorldCall[5], pickRay[PICK_RAY_SITES][6];
        getNode[0] = 0x90;
        bool pickRayOk = true;
        for (int i = 0; i < PICK_RAY_SITES; i++) {
            pickRay[i][0] = 0x90;
            pickRayOk = pickRayOk && CallTo(kPickRaySites[i] + 1, g_relay + 19 * 16, pickRay[i] + 1);
        }
        frameLock[0] = 0x90;
        placePress[0] = 0x90;
        buyPress[0] = 0x90;
        if (CallTo(GETNODE_SITE + 1, g_relay, getNode + 1) && CallTo(SAPLING_RENDER_CALL, g_relay + 16, render) &&
            CallTo(SAPLING_LATE_CALL, g_relay + 32, lateCall) && CallTo(FRAME_LOCK_SITE + 1, g_relay + 48, frameLock + 1) &&
            CallTo(UI_ROUTINE_CALL, g_relay + 64, uiCall) && CallTo(PREPARE_CALL, g_relay + 80, prepareCall) &&
            CallTo(PLACE_PRESS_SITE + 1, g_relay + 13 * 16, placePress + 1) &&
            CallTo(BUY_PRESS_SITE + 1, g_relay + 14 * 16, buyPress + 1) &&
            CallTo(RENDER_WORLD_CALL_RVA, g_relay + 26 * 16, renderWorldCall) && pickRayOk) {
            Write(g_exeBase + GETNODE_SITE, getNode, 6);
            Write(g_exeBase + SAPLING_RENDER_CALL, render, 5);
            Write(g_exeBase + SAPLING_LATE_CALL, lateCall, 5);
            Write(g_exeBase + FRAME_LOCK_SITE, frameLock, 6);
            Write(g_exeBase + UI_ROUTINE_CALL, uiCall, 5);
            Write(g_exeBase + PREPARE_CALL, prepareCall, 5);
            Write(g_exeBase + PLACE_PRESS_SITE, placePress, 6);
            Write(g_exeBase + BUY_PRESS_SITE, buyPress, 6);
            Write(g_exeBase + RENDER_WORLD_CALL_RVA, renderWorldCall, 5);
            for (int i = 0; i < PICK_RAY_SITES; i++) Write(g_exeBase + kPickRaySites[i], pickRay[i], 6);
            relays = true;
            for (int i = 0; i < STEP_CALL_COUNT; i++) {
                unsigned char call[5];
                if (!CallTo(kStepCalls[i], g_relay + kStepSlots[i] * 16, call)) { relays = false; break; }
                Write(g_exeBase + kStepCalls[i], call, 5);
            }
        }
    }
    bool tools = relays && InstallToolStubs();
    GameCalls_Install(); // window buttons; a site that differs is only left alone
    BrushTools_Install(); // the terrain brush's press reads; without them the terrain brushes stay as before
    Commands_InstallHooks(); // remote command sound/popup isolation & 2-SSR notification filter

    PatchIat(g_exe, DLL_ENGINE, "?SaveOriginalValues@C3D_MATERIAL@@QEAAXXZ",
             (void*)&H_C3dSaveOriginalValues, (void**)&o_c3dSaveOriginalValues, "c3d mat save");
    PatchIat(g_exe, DLL_ENGINE, "?ChangeValuesTo@C3D_MATERIAL@@QEAAXVC3DVECTOR4@@@Z",
             (void*)&H_C3dChangeValuesTo, (void**)&o_c3dChangeValuesTo, "c3d mat change");
    PatchIat(g_exe, DLL_ENGINE, "?RestoreOriginalValues@C3D_MATERIAL@@QEAAXXZ",
             (void*)&H_C3dRestoreOriginalValues, (void**)&o_c3dRestoreOriginalValues, "c3d mat restore");
    PatchIat(g_exe, DLL_ENGINE, "?Render@C3D_MESH@@QEAAXH_N0HHPEAVC3DAPI_SHADERS@@0PEAVC3DAPI_BUFFER@@II2IIM@Z",
             (void*)&H_C3dMeshRender, (void**)&o_c3dMeshRender, "c3d mesh render");

    Logf("republicmp  SIM_PATCHES: late hook %d, relays %d (stepCalls=%d incl. 0x32C1DE, render world 0x4A8D15, building visibility, saplings, render before Early, interface searches, Prepare at speed 0, window cost display, placing press, buy press, route tools, pick ray), tool stubs %d (%d calls incl. 0x33337A)%s",
         late, relays, (int)STEP_CALL_COUNT, tools, (int)TOOL_CALL_COUNT, sitesOk ? "" : " - unexpected bytes at a relay site");
    return late && relays && tools;
}

bool SimPatches_Apply()
{
    if (g_on) return true;
    if (g_refused) return false;
    for (size_t i = 0; i < PATCH_COUNT; i++) {
        if (!BytesAre(kPatches[i], kPatches[i].original)) {
            Logf("republicmp  SIM_PATCHES: unexpected bytes at 0x%X (%s) - none applied", kPatches[i].rva,
                 kPatches[i].what);
            g_refused = true;
            return false;
        }
    }
    for (size_t i = 0; i < PATCH_COUNT; i++) Write(g_exeBase + kPatches[i].rva, kPatches[i].patch, kPatches[i].size);
    g_populationLogged = false;
    g_populationFaults = 0;
    g_lastPopulation = -1;
    memset(g_privateSearch, 0, sizeof(g_privateSearch)); // each run's interface starts with empty vectors (the old ones leak)
    g_uiEnclosed = 0;
    g_disasterHeldSkips.store(0, std::memory_order_relaxed);
    g_measurementToolCalls.store(0, std::memory_order_relaxed);
    g_terrainPosDriftFixes.store(0, std::memory_order_relaxed);
    InterlockedExchange(&g_terrainPosDriftLogged, 0);
    g_on = true;
    NormalizeAllBuildingVisibility();
    Logf("republicmp  SIM_PATCHES: %d applied (vehicle visibility and placement, sign zones, follow camera, "
         "debug keys, farm speed gate 0x69BF35, cat6 LShift 0x1EC822) + probe building visibility, saplings, population count, autosave hold", (int)PATCH_COUNT);
    return true;
}

void SimPatches_Tick()
{
    if (!g_on || Determinism_IsActive()) return;
    g_on = false;
    InterlockedExchange(&g_terrainPosDriftLogged, 0);
    for (size_t i = 0; i < PATCH_COUNT; i++)
        if (BytesAre(kPatches[i], kPatches[i].patch)) Write(g_exeBase + kPatches[i].rva, kPatches[i].original, kPatches[i].size);
    AcquireSRWLockExclusive(&g_saplingLock);
    g_saplingQueue.clear(); // the loads that follow rebuild the forest from the list anyway
    ReleaseSRWLockExclusive(&g_saplingLock);
    Logf("republicmp  SIM_PATCHES: restored (%ld interface frame(s) searched in their own vectors)", g_uiEnclosed);
}

bool SimPatches_HasToolCallForTest(unsigned siteRva, unsigned targetRva)
{
    for (size_t i = 0; i < TOOL_CALL_COUNT; ++i) {
        if (kToolCalls[i][0] == siteRva && kToolCalls[i][1] == targetRva) return true;
    }
    return false;
}

size_t SimPatches_GetToolCallCountForTest()
{
    return TOOL_CALL_COUNT;
}

bool SimPatches_AllToolCallSitesUniqueForTest()
{
    for (size_t i = 0; i < TOOL_CALL_COUNT; ++i) {
        if (kToolCalls[i][0] == 0u || kToolCalls[i][1] == 0u) return false;
        for (size_t j = i + 1; j < TOOL_CALL_COUNT; ++j) {
            if (kToolCalls[i][0] == kToolCalls[j][0]) return false;
        }
    }
    return true;
}

bool SimPatches_HasBytePatchForTest(unsigned int rva, unsigned char* outSize)
{
    for (size_t i = 0; i < PATCH_COUNT; ++i) {
        if (kPatches[i].rva == rva) {
            if (outSize) *outSize = kPatches[i].size;
            return true;
        }
    }
    return false;
}

bool SimPatches_GetBytePatchBytesForTest(unsigned int rva, unsigned char* outOrig,
                                         unsigned char* outPatch, unsigned char* outSize)
{
    for (size_t i = 0; i < PATCH_COUNT; ++i) {
        if (kPatches[i].rva == rva) {
            const unsigned char sz = kPatches[i].size;
            if (outOrig) memcpy(outOrig, kPatches[i].original, sz);
            if (outPatch) memcpy(outPatch, kPatches[i].patch, sz);
            if (outSize) *outSize = sz;
            return true;
        }
    }
    return false;
}
