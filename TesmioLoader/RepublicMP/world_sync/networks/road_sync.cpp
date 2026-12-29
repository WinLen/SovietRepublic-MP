// SPDX-License-Identifier: GPL-3.0-only
// See road_sync.h for the overall design.
#include "road_sync.h"
#include "../buildings/build_sync.h"
#include "../../lockstep/commands.h"
#include "../../lockstep/world_refs.h"
#include "../../transport/network.h"
#include "../../ui/debug_log.h"
#include "../local_builds.h" // LocalBuilds_IsToolDragActive, g_origRoadCommit
#include "../terrain/terrain_sync.h"            // TerrainSync_Begin/EndForeignReplay
#include "../../ui/sync_block.h"
#include "../view_list_scope.h"
#include "../replay_menus.h"
#include "../../determinism/determinism.h"
#include "../../session/two_states.h"
#include "../../session/save_sync.h"
#include "../../session/mod_sync.h"
#include "../../ui/native_menu.h"
#include "../../ui/lang.h"
#include "../../core/diag_log.h"
#include "../../core/engine_rva.h"
#include "../../core/safe_mem.h"
#include <intrin.h>
#pragma intrinsic(_ReturnAddress)
#include <algorithm>
#include <vector>
#include <unordered_map>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <math.h>

bool SaveSync_ExtractDlcToken(const char* typeName, char* outToken, size_t outSize);
bool SaveSync_CheckRoadDlcAllowed(int category, int typeId, const char* toolName = nullptr);

#pragma comment(lib, "User32.lib")

// Set to 1 to log every transmitted/received point at full precision.
#define ROAD_SYNC_VERBOSE_LOG 0

// ---------------------------------------------------------------------------
// Engine addresses (RVAs into SOVIET64.exe) and object offsets
// ---------------------------------------------------------------------------

#define FC040_RVA 0x522630                // drag start
#define FCAF0_RVA 0x5230E0                // drag tick
#define COMMIT_RVA 0x53F070               // commit
#define VEC_ASSIGN_RVA 0x238310           // std::vector<24-byte record>::operator=
#define QUEUE_DELETE_MESH_RVA 0x568DC0    // queue preview mesh deletion
#define MANAGER_RESET_RVA 0x568EF0        // FUN_140542a30(manager, manager+0x408): clears the tool's preview state
#define SECOND_RAIL_NETWORK_OFFSET 0xF9B0 // reset-only secondary rail network manager
#define ROAD_DEMOLISH_TYPE 0x65           // fcaf0 type argument of the demolish tool

#define LMB_HELD_RVA 0xA9EF50             // byte: left mouse button held
#define LMB_JUST_PRESSED_RVA 0xA9EF51     // byte: left mouse button pressed this frame
#define PRESET_CURVE_MODE_RVA 0xA32150    // int: preset curve index, -1 = free curve

// Hover state the tools read from the local mouse.
//
// 0xA2E638 / 0xA2E648: the road segment under the cursor. The footpath tool
// (manager+0x258 == 4) copies them at drag start (fc040, 0x4FC650) into
// manager+0x360 / +0x370, and its commit (0x51C9F6) then joins the path to
// that road segment, looking it up in the road manager's list (FUN_14053d510)
// and indexing with the result. Left set, a replayed footpath was joined to
// whatever road the LOCAL player happened to point at - and when that
// pointer was stale (the segment rebuilt meanwhile), the lookup gave -1 and
// the commit crashed half-way (0x56DFE4 via FUN_1405446d0), leaving the tool
// broken and the game crashing on the next frame.
static const unsigned int kHoverPtrRvas[] = { 0xA2E698, 0xA2E610, 0xA2E608, 0xA2E690, 0xA2E688,
                                              0xA2E640, 0xA2E650 };
#define HOVER_FLAG_RVA 0xA2E6A8
// The footpath tool's road link (see RoadSync_ReadFootpathLinks).
#define HOVER_ROAD_EDGE_RVA 0xA2E640   // road edge under the cursor
#define HOVER_ROAD_POINT_RVA 0xA2E648  // int: its point the path would split it at
#define HOVER_ROAD_NODE_RVA 0xA2E650   // road node under the cursor
#define MGR_ROAD_LINK_POINT_OFFSET 0x368
#define ROAD_NETWORK_OFFSET 0xf840      // world+0xf7a0 = DAT_1409e46b0, the road network
#ifndef NET_NODES_OFFSET
#define NET_NODES_OFFSET 0x298          // committed nodes: begin, end
#endif
#define HOVER_NODE_RVA 0xA2E610  // thisPtr+0xf650: hovered path node (fcaf0 DAT_1409e4560)
#define HOVER_PORT_BUILDING_RVA 0xA2E660  // building whose connection port is hovered
#define HOVER_PORT_INDEX_RVA 0xA2E668     // that port's index

// thisPtr fields used by the tool wrappers (TOOL_GUARD1/2/3_OFFSET in engine_rva.h).
#define CONTINUING_Y_OFFSET_OFFSET 0xfc0  // added to cursor Y on drag ticks
#define SNAP_TARGET_PTR_OFFSET 0xf778     // drag-start snap target
#define SNAP_MODE_A_OFFSET 0xf6f8
#define SNAP_MODE_B_OFFSET 0xf708
#define WORLD_DRAG_START_POS_OFFSET 0xD350 // float[3] drag start + 0xD35C..0xD367 hold timer/flags
#define WORLD_DRAG_SCRATCH_BYTES    24
#define WORLD_MODAL_BLOCK_I32_OFFSET 0xBEA8 // int32: UI modal blocker checked by 0x22E8C0/0x22F270/0x22F580
#define WORLD_MODAL_BLOCK_U8_OFFSET  0xBEAC // byte: UI modal blocker checked by 0x22E8C0/0x22F270/0x22F580

// Manager fields.
#define MGR_CURVE_OFFSET 0x48
#define MGR_RELAX_TIMER_OFFSET 0x4c
#define MGR_VALID_OFFSET 0x315            // byte: 1 = current route is buildable
#define MGR_ERROR_CATEGORY_OFFSET 0x318   // int: -1 = no error
#define MGR_ERROR_SUBCODE_OFFSET 0x31c
#ifndef NET_MGR_PREVIEW_ACCUM_OFFSET
#define NET_MGR_PREVIEW_ACCUM_OFFSET 0x0324u // float: preview timer accumulator (0x1405235C2)
#endif
#ifndef NET_MGR_PREVIEW_VALID_OFFSET
#define NET_MGR_PREVIEW_VALID_OFFSET 0x0530u // uint8_t: preview variant/port gate byte (0x1405254EE)
#endif
#define MGR_HOVER_SEGMENT_COPY_OFFSET 0x3b8
#define MGR_ROAD_LINK_OFFSET 0x360        // footpath tool: road segment the path joins (fc040 copies 0xA2E638)
#define MGR_ROAD_LINK_EXTRA_OFFSET 0x370  // ... and 0xA2E648
#define MGR_START_NODE_OFFSET 0x428
#define MGR_END_NODE_OFFSET 0x430
#define MGR_START_ATTACHED_OFFSET 0x748   // byte: start is an existing node
#define MGR_END_ATTACHED_OFFSET 0x749     // byte: end snapped to an existing node
// The network's committed edges. (+0xaa0/+0xaa8 is only what the local
// camera sees - lookups there missed every piece the player looked away
// from; see view_list_scope.h.)
#ifndef MGR_SEGMENTS_BEGIN_OFFSET
#define MGR_SEGMENTS_BEGIN_OFFSET 0x2b0
#endif
#ifndef MGR_SEGMENTS_END_OFFSET
#define MGR_SEGMENTS_END_OFFSET 0x2b8
#endif
// Upgrade branch of the commit (FUN_140518a80 line 303).
#define MGR_UPG_NODE_OFFSET NET_MGR_UPG_NODE_OFFSET
#define MGR_UPG_SEGMENT_OFFSET 0x380
#define MGR_UPG_RANGE_START_OFFSET 0x388
#define MGR_UPG_RANGE_END_OFFSET 0x38c
#define MGR_UPG_GATE_OFFSET 0x390
#define MGR_UPG_OLD_TYPE_OFFSET 0x394
#define MGR_UPG_OLD_VARIANT_OFFSET 0x398
#define MGR_UPG_DIR_OFFSET 0x39c
#define MGR_UPG_MULTI_OFFSET 0x3d0
#define MGR_TYPE_OFFSET 0x528
#define MGR_VARIANT_OFFSET 0x52c
#define MGR_FLAG_5C4_OFFSET 0x5c4

// Segment object.
#define SEG_POINTS_BEGIN_OFFSET 0x08
#define SEG_POINTS_END_OFFSET 0x10
#define SEG_NODE0_OFFSET 0x20
#define SEG_NODE1_OFFSET 0x28
#ifndef SEG_TYPE_OFFSET
#define SEG_TYPE_OFFSET 0x120
#endif
#define SEG_VARIANT_OFFSET 0x124
#define SEG_OWNER_OFFSET 0x138
#define EDGE_PLANNED_OFFSET 0x140
#define EDGE_BUILT_OFFSET 0x141

#define NODE_POS_OFFSET 4                 // node object: float x,y,z
#define BUILDING_POS_OFFSET 0x350         // building object: float x,y,z

typedef void (*ToolWrapperFn)(__int64 thisPtr, int typeId, unsigned int variant);
typedef void (*Fc040Fn)(__int64 manager, float* startPoint, unsigned __int64 p3, char fuzzyMatch,
                        int p5, unsigned __int64 existingNode, float* directionHint);
typedef void (*Fcaf0Fn)(__int64 manager, const float* cursor, int typeId, unsigned int variant,
                        unsigned char p5, unsigned char p6, unsigned char p7,
                        __int64 routeVector, unsigned char p9, unsigned char p10);
typedef __int64* (*VecAssignFn)(__int64* dst, const void* srcVectorHeader);
typedef void (*ManagerResetFn)(__int64 manager, __int64 state);

// ---------------------------------------------------------------------------
// Categories
// ---------------------------------------------------------------------------

// Manager offsets and wrapper RVAs come from each wrapper's decompile; tool
// names from the strcmp chain in FUN_14030d1a0. FACTORYCONN: drawing
// ("factoryconnection", wrapper mode = type id 0) and its demolish mode (100)
// drive the primitives exactly like the footpath wrapper. Only the
// factoryconnection_oneway mode (0x32) differs - it hit-tests existing
// connections (FUN_140546db0) and changes their direction without a commit;
// that travels as RoadSyncDirectionMsg.
static RoadSyncCategoryInfo g_categories[ROAD_SYNC_CATEGORY_COUNT] = {
    { "ROAD",        0xf840, true  },
    { "PIPE",        0xf8f8, true  },
    { "WATERPIPE",   0xfb90, true  },
    { "HEATPIPE",    0xfb38, true  },
    { "RAIL",        0xf9a8, true  },
    { "PEDESTRIAN",  0xfa08, true  },
    { "FENCE",       0xf950, true  },
    { "POWER_HIGH",  0xfab8, true  },
    { "POWER_LOW",   0xfac0, true  },
    { "CONVEYOR",    0xf8a0, true  },
    { "CABLEWAY",    0xfae0, true  },
    { "AIRROAD",     0xfad0, true  },
    { "FACTORYCONN", 0xfa60, true  },
    // The second-road network (pavements and decoration paths: second_road_airplane type 0,
    // _basicroad 1, _l2 2, _l3 -2, _l4 -3). Its handler 3cf6f0 begins on the press and finishes
    // on the release; after a finish that appended an edge it starts the edge's construction
    // (5247f0) and clears the ground under it (3ae120) itself, so the replay's release through
    // the handler makes those steps too. (by SoylentGreed)
    { "SECOND_ROAD", 0xf848, true  },
};

static const unsigned int g_categoryWrapperRva[ROAD_SYNC_CATEGORY_COUNT] = {
    0x3EF150, 0x3CFEC0, 0x3D0310, 0x3D3290, 0x3F3790, 0x3F5910, 0x3D2880,
    0x3D77E0, 0x3D9F30, 0x3CDC90, 0x3EB000, 0x3E8190, 0x3F5ED0, 0x3EE750,
};

const RoadSyncCategoryInfo* RoadSync_GetCategoryInfo(int category)
{
    if (category < 0 || category >= ROAD_SYNC_CATEGORY_COUNT) return nullptr;
    return &g_categories[category];
}

unsigned int RoadSync_GetCategoryWrapperRvaForTest(int category)
{
    if (category < 0 || category >= ROAD_SYNC_CATEGORY_COUNT) return 0;
    return g_categoryWrapperRva[category];
}

int RoadSync_CategoryForManager(__int64 thisPtr, __int64 manager)
{
    if (!thisPtr || !manager) return -1;
    __try {
        for (int c = 0; c < ROAD_SYNC_CATEGORY_COUNT; c++) {
            if (g_categories[c].enabled && *(__int64*)(thisPtr + g_categories[c].managerOffset) == manager)
                return c;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return -1;
}

int RoadSync_SegmentCount(__int64 thisPtr, int category)
{
    if (category < 0 || category >= ROAD_SYNC_CATEGORY_COUNT || !thisPtr) return -1;
    __try {
        __int64 manager = *(__int64*)(thisPtr + g_categories[category].managerOffset);
        if (!IsPointerLikeX64((uint64_t)manager)) return -1;
        __int64 begin = *(__int64*)(manager + MGR_SEGMENTS_BEGIN_OFFSET);
        __int64 end = *(__int64*)(manager + MGR_SEGMENTS_END_OFFSET);
        return (begin && end >= begin) ? (int)((end - begin) / 8) : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

static const char* CategoryName(int category)
{
    if (category == ROAD_SYNC_GROUP_TOOL_CATEGORY) return "GROUP TOOL";
    const RoadSyncCategoryInfo* info = RoadSync_GetCategoryInfo(category);
    return info ? info->name : "?";
}

// fc040's 5th argument as each wrapper passes it: 0xffffffec, except the two
// power-line wrappers, which pass the type id (fc040 compares it with 0x14).
static int Fc040Param5ForCategory(int category, int typeId)
{
    if (category == ROAD_SYNC_CATEGORY_POWER_HIGH || category == ROAD_SYNC_CATEGORY_POWER_LOW)
        return typeId;
    return (int)0xffffffec;
}

// ---------------------------------------------------------------------------
// Module state and small helpers
// ---------------------------------------------------------------------------

static CRITICAL_SECTION g_queueLock;
static volatile LONG g_applyingSegment = 0;

void RoadSync_Bind(const TsmHost* host)
{
    TsmBind(host);
    InitializeCriticalSection(&g_queueLock);
}

// Logs to the file log and to the Debug window.
static void RoadSyncStatus(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    DebugLog_FormatStatus(Logf, "ROAD_SYNC", fmt, ap);
    va_end(ap);
}

static __int64 GetWorldThisPtr()
{
    return (__int64)((uintptr_t)g_exe + UNIVERSAL_THIS_RVA);
}

static bool IsEngineStubCallable(unsigned int rva)
{
    return g_exeBase != nullptr && g_exeBase[rva] != 0x00 && g_exeBase[rva] != 0xC3;
}

static void SafeQueueDeleteMesh(__int64 manager, void* mesh)
{
    if (!mesh || !IsEngineStubCallable(QUEUE_DELETE_MESH_RVA)) return;
    typedef void (*QueueDeleteMeshFn)(__int64 mgr, void* mesh);
    ((QueueDeleteMeshFn)(g_exeBase + QUEUE_DELETE_MESH_RVA))(manager, mesh);
}

static void SafeCallManagerReset(__int64 manager)
{
    if (!manager || !IsEngineStubCallable(MANAGER_RESET_RVA)) return;
    ((ManagerResetFn)(g_exeBase + MANAGER_RESET_RVA))(manager, manager + MANAGER_RESET_STATE_OFFSET);
}

static void SafeCallVecAssign(__int64* dst, const void* srcVectorHeader)
{
    if (!dst || !srcVectorHeader || !IsEngineStubCallable(VEC_ASSIGN_RVA)) return;
    ((VecAssignFn)(g_exeBase + VEC_ASSIGN_RVA))(dst, srcVectorHeader);
}

static bool IsWorldLoaded()
{
    return SafeIsWorldLoaded(g_exeBase);
}

bool RoadSync_IsApplyingSegment()
{
    return InterlockedCompareExchange(&g_applyingSegment, 0, 0) != 0;
}

// True while the tool wrappers' guard bytes are set (some blocking UI is
// open); the wrappers silently do nothing then, so applying must wait.
static bool ToolWrapperGuardBusy(__int64 thisPtr)
{
    return SafeIsToolGuardBusy((uintptr_t)thisPtr);
}

// Clears the local mouse-hover globals so a replay never snaps to whatever
// the local player is pointing at. Not restored afterwards: the commit may
// delete the hovered object, and the game recomputes hover next frame.
static void HoverGlobals_Clear()
{
    __try {
        for (size_t i = 0; i < sizeof(kHoverPtrRvas) / sizeof(kHoverPtrRvas[0]); i++)
            *(long long*)((uintptr_t)g_exe + kHoverPtrRvas[i]) = 0;
        *(unsigned char*)((uintptr_t)g_exe + HOVER_FLAG_RVA) = 0;
        *(unsigned char*)((uintptr_t)g_exe + 0xA2E618) = 0;
        memset((void*)((uintptr_t)g_exe + 0xA2E61C), 0, 12);
        *(unsigned char*)((uintptr_t)g_exe + 0xA2E628) = 0;
        memset((void*)((uintptr_t)g_exe + 0xA2E62C), 0, 12);
        *(int*)((uintptr_t)g_exe + 0xA2E6A0) = 0;
        *(int*)((uintptr_t)g_exe + 0xA2E6A4) = 0;
        // NOTE: Do NOT zero 0xA2E658 here! 0xA2E658 == WORLD_RVA (0xA1EF20) + WORLD_PICK_MODE_B_OFFSET (0xF738),
        // which is the local player's persistent F1 Grid Snap toggle (not a transient hover pointer).
        // Road replay isolates 0xF6A0/0xF738 explicitly via ScopedRoadPickModesGuard.
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void RoadSync_ClearHover()
{
    HoverGlobals_Clear();
    __try {
        *(long long*)((uintptr_t)g_exe + HOVER_PORT_BUILDING_RVA) = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Local building at `pos` (0.5m in x/z, 1m in y), preferring active
// non-demolishing buildings (+0xEA8 == 0) and nearest XZ distance; 0 if none.
static __int64 FindLocalBuildingAt(const float pos[3])
{
    __int64 foundActive = 0;
    float bestActiveD = 1e30f;
    __int64 foundDemol = 0;
    float bestDemolD = 1e30f;
    __try {
        const unsigned int kBeginRvas[2] = { VEC_BUILDINGS_BEGIN_RVA, VEC_CONSTRUCTIONS_BEGIN_RVA };
        const unsigned int kEndRvas[2]   = { VEC_BUILDINGS_END_RVA,   VEC_CONSTRUCTIONS_END_RVA };
        for (int v = 0; v < 2; ++v) {
            __int64* it = *(__int64**)((uintptr_t)g_exeBase + kBeginRvas[v]);
            __int64* end = *(__int64**)((uintptr_t)g_exeBase + kEndRvas[v]);
            for (; it && it < end; ++it) {
                __int64 b = *it;
                if (!b) continue;
                const float* p = (const float*)(b + BUILDING_POS_OFFSET);
                const float dx = p[0] - pos[0];
                const float dz = p[2] - pos[2];
                if (fabsf(dx) >= 0.5f || fabsf(dz) >= 0.5f || fabsf(p[1] - pos[1]) >= 1.0f) continue;
                const float d = dx * dx + dz * dz;
                if (*(const unsigned char*)(b + BLD_IS_DEMOLITION_SITE_OFFSET) == 0) {
                    if (d < bestActiveD) { bestActiveD = d; foundActive = b; }
                } else {
                    if (d < bestDemolD) { bestDemolD = d; foundDemol = b; }
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        foundActive = 0;
        foundDemol = 0;
    }
    return foundActive ? foundActive : foundDemol;
}

// Sets the hovered-port globals to the local copy of `port`'s building, or
// clears them when the end is not on a building.
static void SetHoveredPort(const RoadSyncBuildingPort& port, const char* which)
{
    __int64 bld = 0;
    if (port.valid) {
        bld = FindLocalBuildingAt(port.bldPos);
        Logf("republicmp  ROAD_SYNC:   %s port: building at (%.2f,%.2f,%.2f) port=%d -> %s",
             which, port.bldPos[0], port.bldPos[1], port.bldPos[2], port.portIndex,
             bld ? "found" : "NOT FOUND (end left unconnected)");
    }
    __try {
        *(long long*)((uintptr_t)g_exe + HOVER_PORT_BUILDING_RVA) = bld;
        if (bld) *(int*)((uintptr_t)g_exe + HOVER_PORT_INDEX_RVA) = port.portIndex;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

static void ClearHoveredPort()
{
    __try {
        *(long long*)((uintptr_t)g_exe + HOVER_PORT_BUILDING_RVA) = 0;
        *(int*)((uintptr_t)g_exe + HOVER_PORT_INDEX_RVA) = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

static bool CoordMatchDist2(const float* p, const float* q, float maxXZ, float maxY, float* outDist2)
{
    const float dx = p[0] - q[0];
    const float dy = p[1] - q[1];
    const float dz = p[2] - q[2];
    if (fabsf(dx) >= maxXZ || fabsf(dz) >= maxXZ || fabsf(dy) >= maxY) return false;
    if (outDist2) *outDist2 = dx * dx + dy * dy + dz * dz;
    return true;
}

// Writes a position into a node object.
static void SetNodePos(__int64 node, const float pos[3])
{
    if (!node) return;
    float* p = (float*)(node + NODE_POS_OFFSET);
    p[0] = pos[0]; p[1] = pos[1]; p[2] = pos[2];
}

static bool NodeNear(__int64 node, const float pos[3])
{
    const float* p = (const float*)(node + NODE_POS_OFFSET);
    return fabsf(p[0] - pos[0]) < 0.5f && fabsf(p[2] - pos[2]) < 0.5f && fabsf(p[1] - pos[1]) < 1.0f;
}

static bool IsPowerLine(int category)
{
    return category == ROAD_SYNC_CATEGORY_POWER_HIGH || category == ROAD_SYNC_CATEGORY_POWER_LOW;
}

// The committed node of `network` the drag tick would take for an end at
// `pos` (its own test, 0x4FEFF0: within 1m on each axis), nearest first; 0
// if none.
static __int64 FindNetworkNodeAt(__int64 network, const float pos[3])
{
    __int64 best = 0;
    float bestD = 0.0f;
    __try {
        __int64* it = *(__int64**)(network + NET_NODES_OFFSET);
        __int64* end = *(__int64**)(network + NET_NODES_OFFSET + 8);
        for (; it && it < end; ++it) {
            __int64 node = *it;
            if (!node) continue;
            const float* p = (const float*)(node + NODE_POS_OFFSET);
            float dx = fabsf(p[0] - pos[0]), dy = fabsf(p[1] - pos[1]), dz = fabsf(p[2] - pos[2]);
            if (dx >= 1.0f || dy >= 1.0f || dz >= 1.0f) continue;
            float d = dx * dx + dy * dy + dz * dz;
            if (!best || d < bestD) {
                best = node;
                bestD = d;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return best;
}

// A power-line drag end that took an existing node must sit where the sender's
// did; logs and puts it back if the engine moved it anyway.
static void CheckAttachedPowerNode(__int64 node, const float want[3], const char* which)
{
    if (!node) return;
    const float* p = (const float*)(node + NODE_POS_OFFSET);
    if (fabsf(p[1] - want[1]) <= 0.5f) return;
    Logf("republicmp  ROAD_SYNC:   WARNING %s node at (%.2f,%.2f,%.2f), the sender's at (%.2f,%.2f,%.2f) - put back",
         which, p[0], p[1], p[2], want[0], want[1], want[2]);
    SetNodePos(node, want);
}

// ---------------------------------------------------------------------------
// Footpath road links & Own-network hover links (rail switches, T-junctions)
// ---------------------------------------------------------------------------

static bool InPointerList(__int64 list, __int64 p)
{
    __int64* it = nullptr;
    __int64* end = nullptr;
    if (!SafeReadPod((const void*)list, &it) || !SafeReadPod((const void*)(list + 8), &end))
        return false;
    if (!it || !end || end <= it || !IsPointerLikeX64((uint64_t)(uintptr_t)it)) {
        return false;
    }
    const uintptr_t begAddr = (uintptr_t)it;
    const uintptr_t endAddr = (uintptr_t)end;
    const size_t bytes = (size_t)(endAddr - begAddr);
    if ((bytes % sizeof(__int64)) != 0) return false;
    const size_t count = bytes / sizeof(__int64);
    if (count == 0 || count > 1048576u) return false;
    if (!IsPointerLikeX64((uint64_t)(uintptr_t)(end - 1))) {
        return false;
    }
    bool found = false;
    DiagLog_BeginSafeSeh();
    __try {
        for (; it < end; ++it) {
            if (*it == p) {
                found = true;
                break;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        found = false;
    }
    DiagLog_EndSafeSeh();
    return found;
}

static __int64 RoadNetwork()
{
    __int64 net = 0;
    if (!g_exeBase) return 0;
    if (!SafeReadPod((const void*)(GetWorldThisPtr() + ROAD_NETWORK_OFFSET), &net)) return 0;
    return net;
}

// Caller wraps in __try.
static void ReadNetworkLink(__int64 network, __int64 edge, int pointIndex, __int64 node, RoadSyncRoadLink& out)
{
    memset(&out, 0, sizeof(out));
    if (!network) return;
    if (edge && InPointerList(network + MGR_SEGMENTS_BEGIN_OFFSET, edge)) {
        __int64 n0 = *(__int64*)(edge + SEG_NODE0_OFFSET);
        __int64 n1 = *(__int64*)(edge + SEG_NODE1_OFFSET);
        if (n0 && n1) {
            out.hasEdge = 1;
            out.pointIndex = pointIndex;
            memcpy(out.edgeA, (const float*)(n0 + NODE_POS_OFFSET), 12);
            memcpy(out.edgeB, (const float*)(n1 + NODE_POS_OFFSET), 12);
            out.edgePoints = (int)((*(__int64*)(edge + SEG_POINTS_END_OFFSET) -
                                    *(__int64*)(edge + SEG_POINTS_BEGIN_OFFSET)) / 0x18);
        }
    }
    if (node && InPointerList(network + NET_NODES_OFFSET, node)) {
        out.hasNode = 1;
        memcpy(out.node, (const float*)(node + NODE_POS_OFFSET), 12);
    }
}

static void ReadLink(__int64 edge, int pointIndex, __int64 node, RoadSyncRoadLink& out)
{
    ReadNetworkLink(RoadNetwork(), edge, pointIndex, node, out);
}

void RoadSync_ReadFootpathLinks(__int64 manager, int category, RoadSyncSegment& seg)
{
    memset(&seg.startLink, 0, sizeof(seg.startLink));
    memset(&seg.endLink, 0, sizeof(seg.endLink));
    memset(&seg.startOwnLink, 0, sizeof(seg.startOwnLink));
    memset(&seg.endOwnLink, 0, sizeof(seg.endOwnLink));
    seg.snapModeStart = 0;
    seg.snapModeEnd = 0;
    seg.needsTerrainLevel = 0;
    seg.snapFlags = 0;
    memset(seg.snapOffsetStart, 0, sizeof(seg.snapOffsetStart));
    memset(seg.snapOffsetEnd, 0, sizeof(seg.snapOffsetEnd));

    unsigned char pickBits = 0;
    unsigned char pickA = 0;
    unsigned char pickB = 0;
    if (g_exe &&
        SafeReadPod((const unsigned char*)(GetWorldThisPtr() + WORLD_PICK_MODE_A_OFFSET), &pickA) &&
        SafeReadPod((const unsigned char*)(GetWorldThisPtr() + WORLD_PICK_MODE_B_OFFSET), &pickB)) {
        pickBits = static_cast<unsigned char>((pickA ? ROAD_SYNC_SNAP_PICK_A : 0u) |
                                              (pickB ? ROAD_SYNC_SNAP_PICK_B : 0u) |
                                              ROAD_SYNC_SNAP_HAS_PICK);
    }

    __try {
        // Own-network hover links for ALL categories (rail switches, mid-segment T-junctions):
        // fc040 copies the start hover edge/node from 0xA2E600/0xA2E680 & 0xA2E608/0xA2E688
        // into manager+0x340 (edge) and manager+0x348 (node). At commit time, the end hover
        // edge/node is still in 0xA2E600/0xA2E680 & 0xA2E608/0xA2E688.
        __int64 startOwnEdge = *(__int64*)(manager + 0x340);
        __int64 startOwnNode = *(__int64*)(manager + 0x348);
        ReadNetworkLink(manager, startOwnEdge, 0, startOwnNode, seg.startOwnLink);

        __int64 endOwnEdge = *(__int64*)((uintptr_t)g_exe + 0xA2E608);
        if (!endOwnEdge || !InPointerList(manager + MGR_SEGMENTS_BEGIN_OFFSET, endOwnEdge))
            endOwnEdge = *(__int64*)((uintptr_t)g_exe + 0xA2E688);
        __int64 endOwnNode = *(__int64*)((uintptr_t)g_exe + 0xA2E610);
        if (!endOwnNode || !InPointerList(manager + NET_NODES_OFFSET, endOwnNode))
            endOwnNode = *(__int64*)((uintptr_t)g_exe + 0xA2E690);
        ReadNetworkLink(manager, endOwnEdge, 0, endOwnNode, seg.endOwnLink);

        seg.snapModeStart = *(unsigned char*)(manager + 0x74A);
        seg.snapModeEnd   = *(unsigned char*)(manager + 0x74B);
        seg.needsTerrainLevel = *(unsigned char*)(manager + 0x312);
        seg.snapFlags = static_cast<unsigned char>(
                        (*(unsigned char*)(manager + 0x748) ? 0x01u : 0u) |
                        (*(unsigned char*)(manager + 0x749) ? 0x02u : 0u) |
                        (*(unsigned char*)(manager + 0x5CB) ? 0x04u : 0u) |
                        (*(unsigned char*)(manager + 0x5CC) ? 0x08u : 0u) |
                        pickBits);
        memcpy(seg.snapOffsetStart, (const void*)(manager + 0x74C), 12);
        memcpy(seg.snapOffsetEnd,   (const void*)(manager + 0x758), 12);

        if (category == ROAD_SYNC_CATEGORY_PEDESTRIAN) {
            ReadLink(*(__int64*)(manager + MGR_ROAD_LINK_OFFSET), *(int*)(manager + MGR_ROAD_LINK_POINT_OFFSET),
                     *(__int64*)(manager + MGR_ROAD_LINK_EXTRA_OFFSET), seg.startLink);
            ReadLink(*(__int64*)((uintptr_t)g_exe + HOVER_ROAD_EDGE_RVA), *(int*)((uintptr_t)g_exe + HOVER_ROAD_POINT_RVA),
                     *(__int64*)((uintptr_t)g_exe + HOVER_ROAD_NODE_RVA), seg.endLink);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        memset(&seg.startLink, 0, sizeof(seg.startLink));
        memset(&seg.endLink, 0, sizeof(seg.endLink));
        memset(&seg.startOwnLink, 0, sizeof(seg.startOwnLink));
        memset(&seg.endOwnLink, 0, sizeof(seg.endOwnLink));
        seg.snapModeStart = 0;
        seg.snapModeEnd = 0;
        seg.needsTerrainLevel = 0;
        seg.snapFlags = 0;
    }
}

// Point count on an edge's interior route vector; 0 if empty or invalid. Caller wraps in __try.
static int ReadEdgePointCount(__int64 edge)
{
    if (!edge || !IsPointerLikeX64((uint64_t)edge)) return 0;
    const uintptr_t pBegin = (uintptr_t)*(__int64*)(edge + SEG_POINTS_BEGIN_OFFSET);
    const uintptr_t pEnd = (uintptr_t)*(__int64*)(edge + SEG_POINTS_END_OFFSET);
    if (!pBegin || pEnd <= pBegin || !IsPointerLikeX64((uint64_t)pBegin)) return 0;
    const uintptr_t diff = pEnd - pBegin;
    if ((diff % 0x18u) != 0) return 0;
    const size_t n = diff / 0x18u;
    return (n > 8192u) ? 0 : (int)n;
}

static float ClosestSegmentDistSqXZ(const float a[3], const float b[3], const float p[3], float* outInterpY)
{
    const float abx = b[0] - a[0];
    const float abz = b[2] - a[2];
    const float len2 = abx * abx + abz * abz;
    float t = 0.0f;
    if (len2 > 1e-6f) {
        t = ((p[0] - a[0]) * abx + (p[2] - a[2]) * abz) / len2;
        if (t < 0.0f) t = 0.0f;
        else if (t > 1.0f) t = 1.0f;
    }
    const float cx = a[0] + t * abx;
    const float cz = a[2] + t * abz;
    if (outInterpY) *outInterpY = a[1] + t * (b[1] - a[1]);
    const float dx = p[0] - cx;
    const float dz = p[2] - cz;
    return dx * dx + dz * dz;
}

static __int64 FindNearestEdgeByGeometry(__int64 network, const float joinPos[3],
                                         bool requireInteriorPoint, int* outPointIndex)
{
    if (!network || !joinPos || !IsPointerLikeX64((uint64_t)network)) return 0;
    constexpr float kMaxRadiusSq = 2.5f * 2.5f;
    constexpr float kMaxVertDelta = 4.0f;
    __int64* it = *(__int64**)(network + MGR_SEGMENTS_BEGIN_OFFSET);
    __int64* end = *(__int64**)(network + MGR_SEGMENTS_END_OFFSET);
    if (!it || !end || end < it || !IsPointerLikeX64((uint64_t)it)) return 0;

    __int64 bestEdge = 0;
    int bestPoint = 0;
    float bestDistSq = kMaxRadiusSq;
    for (; it < end; ++it) {
        const __int64 e = *it;
        if (!e || !IsPointerLikeX64((uint64_t)e)) continue;
        const int count = ReadEdgePointCount(e);
        if (count > 0) {
            const unsigned char* pts = *(const unsigned char**)(e + SEG_POINTS_BEGIN_OFFSET);
            for (int k = 0; k < count; ++k) {
                const float* pt = (const float*)(pts + (size_t)k * 0x18u);
                if (fabsf(pt[1] - joinPos[1]) > kMaxVertDelta) continue;
                const float dx = pt[0] - joinPos[0];
                const float dz = pt[2] - joinPos[2];
                const float d2 = dx * dx + dz * dz;
                if (d2 < bestDistSq) {
                    bestDistSq = d2;
                    bestEdge = e;
                    bestPoint = k;
                }
            }
        } else if (!requireInteriorPoint) {
            const __int64 n0 = *(__int64*)(e + SEG_NODE0_OFFSET);
            const __int64 n1 = *(__int64*)(e + SEG_NODE1_OFFSET);
            if (!n0 || !n1 || !IsPointerLikeX64((uint64_t)n0) || !IsPointerLikeX64((uint64_t)n1)) continue;
            float interpY = joinPos[1];
            const float d2 = ClosestSegmentDistSqXZ((const float*)(n0 + NODE_POS_OFFSET),
                                                    (const float*)(n1 + NODE_POS_OFFSET),
                                                    joinPos, &interpY);
            if (fabsf(interpY - joinPos[1]) <= kMaxVertDelta && d2 < bestDistSq) {
                bestDistSq = d2;
                bestEdge = e;
                bestPoint = 0;
            }
        }
    }
    if (bestEdge && outPointIndex) *outPointIndex = bestPoint;
    return bestEdge;
}

// Local edge of `l` in `network`: tries exact (edgeA->edgeB), reversed (edgeB->edgeA with mirrored
// pointIndex), then geometric fallback by `joinPos`. Caller wraps in __try.
static __int64 FindNetworkLinkEdgeEx(__int64 network, const RoadSyncRoadLink& l, const float* joinPos,
                                      bool requireInteriorPoint, int* outPointIndex, int* outMatchMode)
{
    if (outPointIndex) *outPointIndex = l.pointIndex;
    if (outMatchMode) *outMatchMode = ROAD_LINK_MATCH_NONE;
    if (!network || !l.hasEdge || !IsPointerLikeX64((uint64_t)network)) return 0;

    __int64* it = *(__int64**)(network + MGR_SEGMENTS_BEGIN_OFFSET);
    __int64* end = *(__int64**)(network + MGR_SEGMENTS_END_OFFSET);
    __int64 reversedEdge = 0;
    int reversedCount = 0;
    if (it && end && end >= it && IsPointerLikeX64((uint64_t)it)) {
        for (; it < end; ++it) {
            const __int64 e = *it;
            if (!e || !IsPointerLikeX64((uint64_t)e)) continue;
            const __int64 n0 = *(__int64*)(e + SEG_NODE0_OFFSET);
            const __int64 n1 = *(__int64*)(e + SEG_NODE1_OFFSET);
            if (!n0 || !n1 || !IsPointerLikeX64((uint64_t)n0) || !IsPointerLikeX64((uint64_t)n1)) continue;
            const int count = ReadEdgePointCount(e);
            if (count != l.edgePoints) continue;
            if (NodeNear(n0, l.edgeA) && NodeNear(n1, l.edgeB)) {
                if (outMatchMode) *outMatchMode = ROAD_LINK_MATCH_EXACT;
                return e;
            }
            if (!reversedEdge && NodeNear(n0, l.edgeB) && NodeNear(n1, l.edgeA)) {
                reversedEdge = e;
                reversedCount = count;
            }
        }
    }
    if (reversedEdge) {
        if (outPointIndex && reversedCount > 0 && l.pointIndex >= 0 && l.pointIndex < reversedCount) {
            *outPointIndex = reversedCount - 1 - l.pointIndex;
        }
        if (outMatchMode) *outMatchMode = ROAD_LINK_MATCH_REVERSED;
        return reversedEdge;
    }

    int geoPt = 0;
    const __int64 geoEdge = FindNearestEdgeByGeometry(network, joinPos, requireInteriorPoint, &geoPt);
    if (geoEdge) {
        if (outPointIndex) *outPointIndex = geoPt;
        if (outMatchMode) *outMatchMode = ROAD_LINK_MATCH_GEOMETRIC;
        return geoEdge;
    }
    return 0;
}

static const char* MatchModeTag(int mode)
{
    if (mode == ROAD_LINK_MATCH_REVERSED) return "(reversed)";
    if (mode == ROAD_LINK_MATCH_GEOMETRIC) return "(geo-fallback)";
    return "";
}

static __int64 FindNetworkLinkNode(__int64 network, const RoadSyncRoadLink& l)
{
    if (!network || !l.hasNode || !IsPointerLikeX64((uint64_t)network)) return 0;
    __int64* it = *(__int64**)(network + NET_NODES_OFFSET);
    __int64* end = *(__int64**)(network + NET_NODES_OFFSET + 8);
    if (!it || !end || end < it || !IsPointerLikeX64((uint64_t)it)) return 0;
    for (; it < end; ++it) {
        const __int64 n = *it;
        if (n && IsPointerLikeX64((uint64_t)n) && NodeNear(n, l.node)) return n;
    }
    return 0;
}

static __int64 FindLinkNode(const RoadSyncRoadLink& l)
{
    return FindNetworkLinkNode(RoadNetwork(), l);
}

// Sets own-network hover globals (0xA2E600/0xA2E680 for edge, 0xA2E608/0xA2E688 for node)
// so fc040 and fcaf0/518A80 split the target segment or attach to the target node identically.
static void SetOwnHover(__int64 manager, const RoadSyncRoadLink& l, const char* which, const float* joinPos)
{
    if (!l.hasEdge && !l.hasNode) return;
    __try {
        int resolvedPoint = l.pointIndex;
        int matchMode = ROAD_LINK_MATCH_NONE;
        const __int64 edge = FindNetworkLinkEdgeEx(manager, l, joinPos, false, &resolvedPoint, &matchMode);
        const __int64 node = FindNetworkLinkNode(manager, l);
        *(long long*)((uintptr_t)g_exe + 0xA2E608) = edge;
        *(long long*)((uintptr_t)g_exe + 0xA2E688) = edge;
        *(long long*)((uintptr_t)g_exe + 0xA2E610) = node;
        *(long long*)((uintptr_t)g_exe + 0xA2E690) = node;
        if (node) {
            *(unsigned char*)((uintptr_t)g_exe + 0xA2E618) = 1;
            memcpy((void*)((uintptr_t)g_exe + 0xA2E61C), (const void*)(node + NODE_POS_OFFSET), 12);
        } else {
            *(unsigned char*)((uintptr_t)g_exe + 0xA2E618) = 0;
        }
        Logf("republicmp  ROAD_SYNC:   %s own-network link: edge %s%s, node %s", which,
             !l.hasEdge ? "-" : edge ? "found" : "NOT FOUND",
             (!l.hasEdge || !edge) ? "" : MatchModeTag(matchMode),
             !l.hasNode ? "-" : node ? "found" : "NOT FOUND");
        if (l.hasEdge && !edge) {
            Logf("republicmp  ROAD_SYNC:     miss details A=(%.2f,%.2f,%.2f) B=(%.2f,%.2f,%.2f) pts=%d join=(%.2f,%.2f,%.2f)",
                 l.edgeA[0], l.edgeA[1], l.edgeA[2], l.edgeB[0], l.edgeB[1], l.edgeB[2], l.edgePoints,
                 joinPos ? joinPos[0] : 0.0f, joinPos ? joinPos[1] : 0.0f, joinPos ? joinPos[2] : 0.0f);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Puts a link into the hover globals (what the footpath tool reads); false
// if a part of it is not here (that part stays 0 - the end only touches).
static bool SetRoadHover(const RoadSyncRoadLink& l, const char* which, const float* joinPos)
{
    if (!l.hasEdge && !l.hasNode) return true;
    __int64 edge = 0, node = 0;
    int resolvedPoint = l.pointIndex;
    int matchMode = ROAD_LINK_MATCH_NONE;
    __try {
        edge = FindNetworkLinkEdgeEx(RoadNetwork(), l, joinPos, true, &resolvedPoint, &matchMode);
        node = FindLinkNode(l);
        const int edgePts = ReadEdgePointCount(edge);
        if (edge && (resolvedPoint < 0 || resolvedPoint >= edgePts)) edge = 0;
        *(long long*)((uintptr_t)g_exe + HOVER_ROAD_EDGE_RVA) = edge;
        *(int*)((uintptr_t)g_exe + HOVER_ROAD_POINT_RVA) = edge ? resolvedPoint : 0;
        *(long long*)((uintptr_t)g_exe + HOVER_ROAD_NODE_RVA) = node;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    const bool ok = (!l.hasEdge || edge) && (!l.hasNode || node);
    Logf("republicmp  ROAD_SYNC:   %s joins a road: edge %s%s (point %d), node %s", which,
         !l.hasEdge ? "-" : edge ? "found" : "NOT FOUND",
         (!l.hasEdge || !edge) ? "" : MatchModeTag(matchMode),
         resolvedPoint,
         !l.hasNode ? "-" : node ? "found" : "NOT FOUND");
    if (l.hasEdge && !edge) {
        Logf("republicmp  ROAD_SYNC:     miss details A=(%.2f,%.2f,%.2f) B=(%.2f,%.2f,%.2f) pts=%d join=(%.2f,%.2f,%.2f)",
             l.edgeA[0], l.edgeA[1], l.edgeA[2], l.edgeB[0], l.edgeB[1], l.edgeB[2], l.edgePoints,
             joinPos ? joinPos[0] : 0.0f, joinPos ? joinPos[1] : 0.0f, joinPos ? joinPos[2] : 0.0f);
    }
    return ok;
}

// Layout of an MSVC std::vector header; lets fcaf0 / FUN_14021d2b0 read a
// route we own without constructing a std::vector inside an SEH function.
struct RawVectorHeader {
    const void* first;
    const void* last;
    const void* end;
};

// ---------------------------------------------------------------------------
// Segment replay
// ---------------------------------------------------------------------------

// True if the same path is already built: a segment between the same two
// nodes with the same number of interior points and the same middle point
// (either direction). Two different routes between the same nodes are both
// kept.
static bool SegmentBetweenNodesExists(const RoadSyncSegment& want)
{
    const float* a = want.startNode;
    const float* b = want.endNode;
    const RoadSyncCategoryInfo* info = RoadSync_GetCategoryInfo(want.category);
    if (!info) return false;
    __try {
        __int64 manager = *(__int64*)(GetWorldThisPtr() + info->managerOffset);
        if (!manager) return false;
        __int64* it = *(__int64**)(manager + MGR_SEGMENTS_BEGIN_OFFSET);
        __int64* end = *(__int64**)(manager + MGR_SEGMENTS_END_OFFSET);
        for (; it && it < end; ++it) {
            __int64 seg = *it;
            if (!seg) continue;
            __int64 n0 = *(__int64*)(seg + SEG_NODE0_OFFSET);
            __int64 n1 = *(__int64*)(seg + SEG_NODE1_OFFSET);
            if (!n0 || !n1) continue;
            bool forward = NodeNear(n0, a) && NodeNear(n1, b);
            bool backward = NodeNear(n0, b) && NodeNear(n1, a);
            if (!forward && !backward) continue;
            const RoadSyncPoint* pts = *(const RoadSyncPoint**)(seg + SEG_POINTS_BEGIN_OFFSET);
            const RoadSyncPoint* pend = *(const RoadSyncPoint**)(seg + SEG_POINTS_END_OFFSET);
            int count = (pts && pend > pts) ? (int)(pend - pts) : 0;
            if (count != want.pointCount) continue;
            if (count == 0) return true;
            int mid = count / 2;
            const float* q = pts[forward ? mid : count - 1 - mid].pos;
            const float* w = want.points[mid].pos;
            if (fabsf(q[0] - w[0]) < 0.5f && fabsf(q[2] - w[2]) < 0.5f) return true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}

// Rebuilds `seg` on this machine through the tool's own primitives (see
// road_sync.h). Returns false only if the replay threw; *outEngineAccepted is
// the engine's verdict right before the commit (+0x315 valid, no error).
// All spoofed input state is restored before returning.
// Set by ApplySegmentImpl: the last replay threw inside the engine.
static bool g_lastApplyThrew = false;

// Margin around a replayed piece for the view-list scope (80 m around a
// road, 150 m around a building).
#define SCOPE_ROAD_MARGIN 80.0f

struct ScopeBox {
    float minX, minZ, maxX, maxZ;
    bool any;
};

static void BoxAdd(ScopeBox& b, const float p[3])
{
    if (!b.any) { b.minX = b.maxX = p[0]; b.minZ = b.maxZ = p[2]; b.any = true; return; }
    if (p[0] < b.minX) b.minX = p[0];
    if (p[0] > b.maxX) b.maxX = p[0];
    if (p[2] < b.minZ) b.minZ = p[2];
    if (p[2] > b.maxZ) b.maxZ = p[2];
}

static bool BeginScope(const ScopeBox& b, float margin)
{
    return b.any && ViewListScope_Begin(b.minX - margin, b.minZ - margin, b.maxX + margin, b.maxZ + margin);
}

static void DetachDragNode(__int64 manager, int nodeOffset, int attachedOffset, const float target[3]);

static __int64 FindAttachedPortNode(__int64 manager, const RoadSyncBuildingPort& port)
{
    if (!manager || !port.valid || port.portIndex < 0) return 0;
    __int64 node = 0;
    __try {
        const __int64 bld = FindLocalBuildingAt(port.bldPos);
        if (bld) {
            const BYTE* portBegin = *(const BYTE* const*)(bld + 0xA10);
            const BYTE* portEnd = *(const BYTE* const*)(bld + 0xA18);
            if (portBegin && portEnd > portBegin && ((uintptr_t)(portEnd - portBegin) % 0x60u) == 0) {
                const size_t portCount = (size_t)(portEnd - portBegin) / 0x60u;
                if ((size_t)port.portIndex < portCount) {
                    const __int64 cand = *(const __int64*)(portBegin + (size_t)port.portIndex * 0x60u + 0x30u);
                    if (cand && InPointerList(manager + NET_NODES_OFFSET, cand)) {
                        node = cand;
                    }
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        node = 0;
    }
    return node;
}

static bool ApplySegmentImplInner(const RoadSyncSegment& seg, bool* outEngineAccepted);

#if defined(__SANITIZE_ADDRESS__)
extern "C" void* __asan_region_is_poisoned(void* beg, size_t size);
#endif

static bool CanAccessManagerShortlist(__int64 manager)
{
    if (!IsPointerLikeX64((uint64_t)manager)) return false;
#if defined(__SANITIZE_ADDRESS__)
    if (__asan_region_is_poisoned((void*)manager, 0xB18u) != nullptr) return false;
#endif
    unsigned char probe = 0;
    return SafeMemcpyPod(&probe, (const void*)(manager + 0xB17), 1);
}

// Empties the per-camera spatial query shortlist (+0xB00..+0xB08) in place while keeping
// the engine's allocated buffer/capacity untouched so 0x590250, 0x58FF30, and 0x58FA90
// never iterate stale demolished or camera-frustum segments during deterministic replays.
static bool EmptyManagerShortlist(__int64 manager)
{
    if (!CanAccessManagerShortlist(manager)) return false;
    __int64 b = 0, e = 0;
    if (!SafeReadPod((const void*)(manager + NET_SHORTLIST_BEGIN_OFFSET), &b) ||
        !SafeReadPod((const void*)(manager + NET_SHORTLIST_END_OFFSET), &e)) {
        return false;
    }
    if (e < b || ((e - b) & 7) != 0) return false;
    if (e != b) {
        (void)SafeWritePod((void*)(manager + NET_SHORTLIST_END_OFFSET), b);
        return true;
    }
    return false;
}

static int EmptyAllManagersShortlists(__int64 thisPtr)
{
    if (!IsPointerLikeX64((uint64_t)thisPtr)) return 0;
    int cleared = 0;
    for (int c = 0; c < ROAD_SYNC_CATEGORY_COUNT; ++c) {
        __int64 mgr = 0;
        if (SafeReadPod((const void*)(thisPtr + g_categories[c].managerOffset), &mgr) &&
            EmptyManagerShortlist(mgr)) {
            ++cleared;
        }
    }
    __int64 secondRailMgr = 0;
    if (SafeReadPod((const void*)(thisPtr + SECOND_RAIL_NETWORK_OFFSET), &secondRailMgr) &&
        EmptyManagerShortlist(secondRailMgr)) {
        ++cleared;
    }
    return cleared;
}

int RoadSync_EmptyAllShortlists(__int64 worldPtr)
{
    return EmptyAllManagersShortlists(worldPtr);
}

int RoadSync_EmptyAllShortlistsForTest(__int64 worldPtr)
{
    return RoadSync_EmptyAllShortlists(worldPtr);
}

static void ClearManagerUpgradeDemolishState(__int64 manager)
{
    *(__int64*)(manager + MGR_UPG_NODE_OFFSET) = 0;
    *(__int64*)(manager + MGR_UPG_SEGMENT_OFFSET) = 0;
    *(int*)(manager + MGR_UPG_RANGE_START_OFFSET) = -1;
    *(int*)(manager + MGR_UPG_RANGE_END_OFFSET) = -1;
    *(unsigned char*)(manager + MGR_UPG_GATE_OFFSET) = 0;
    *(int*)(manager + MGR_UPG_OLD_TYPE_OFFSET) = -1;
    *(int*)(manager + MGR_UPG_OLD_VARIANT_OFFSET) = 0;
    *(int*)(manager + MGR_UPG_DIR_OFFSET) = -1;
    *(unsigned char*)(manager + MGR_UPG_MULTI_OFFSET) = 0;
}

static void ClearWorldToolDragScratch(__int64 thisPtr)
{
    if (!IsPointerLikeX64((uint64_t)thisPtr)) return;
    SafeWritePod((void*)(thisPtr + SNAP_TARGET_PTR_OFFSET), (long long)0);
    SafeWritePod((void*)(thisPtr + SNAP_MODE_A_OFFSET), (unsigned char)0);
    SafeWritePod((void*)(thisPtr + SNAP_MODE_B_OFFSET), (unsigned char)0);
    SafeWritePod((void*)(thisPtr + CONTINUING_Y_OFFSET_OFFSET), 0.0f);
    unsigned char zeroScratch[WORLD_DRAG_SCRATCH_BYTES] = {};
    unsigned char probe = 0;
    if (SafeMemcpyPod(&probe, (const void*)(thisPtr + WORLD_DRAG_START_POS_OFFSET + WORLD_DRAG_SCRATCH_BYTES - 1), 1)) {
        SafeMemcpyPod((void*)(thisPtr + WORLD_DRAG_START_POS_OFFSET), zeroScratch, sizeof(zeroScratch));
    }
}

struct RoadReplayInputGuard {
    bool active;
    float mouseRay[3];
    float cameraEye[3];
    unsigned char keys[INPUT_STATE_WITH_BUTTONS_BYTES];
};

static void UpdateRoadReplayInputRay(uintptr_t exeBase, __int64 thisPtr, const float cursorPos[3])
{
    if (!exeBase || !thisPtr || !cursorPos) return;
    float* ray = (float*)(thisPtr + WORLD_MOUSE_RAY_OFFSET);
    float* eye = (float*)(exeBase + CAMERA_EYE_RVA);
    ray[0] = cursorPos[0];
    ray[1] = cursorPos[1];
    ray[2] = cursorPos[2];
    eye[0] = cursorPos[0];
    eye[1] = cursorPos[1] + 100.0f;
    eye[2] = cursorPos[2];
}

static void ApplyRoadReplayInputGuard(uintptr_t exeBase, __int64 thisPtr, const float cursorPos[3],
                                      RoadReplayInputGuard* saved)
{
    if (!saved || !exeBase || !thisPtr || !cursorPos) return;
    memset(saved, 0, sizeof(*saved));
    float* ray = (float*)(thisPtr + WORLD_MOUSE_RAY_OFFSET);
    float* eye = (float*)(exeBase + CAMERA_EYE_RVA);
    unsigned char* keys = (unsigned char*)(exeBase + HUD_MOUSE_STATE_RVA);
    memcpy(saved->mouseRay, ray, sizeof(saved->mouseRay));
    memcpy(saved->cameraEye, eye, sizeof(saved->cameraEye));
    memcpy(saved->keys, keys, sizeof(saved->keys));
    UpdateRoadReplayInputRay(exeBase, thisPtr, cursorPos);
    memset(keys, 0, sizeof(saved->keys));
    saved->active = true;
}

static void RestoreRoadReplayInputGuard(uintptr_t exeBase, __int64 thisPtr, const RoadReplayInputGuard* saved)
{
    if (!saved || !saved->active || !exeBase || !thisPtr) return;
    memcpy((void*)(thisPtr + WORLD_MOUSE_RAY_OFFSET), saved->mouseRay, sizeof(saved->mouseRay));
    memcpy((void*)(exeBase + CAMERA_EYE_RVA), saved->cameraEye, sizeof(saved->cameraEye));
    memcpy((void*)(exeBase + HUD_MOUSE_STATE_RVA), saved->keys, sizeof(saved->keys));
}

// Isolates local F4 near-snap (+0xF6A0) and F1 grid-snap (+0xF738) during road/upgrade/demolish
// replay: saves local bytes, writes sender's pickModes (or 0 if absent), and restores on scope exit.
struct ScopedRoadPickModesGuard {
    __int64 thisPtr;
    unsigned char savedA;
    unsigned char savedB;
    bool active;

    ScopedRoadPickModesGuard(__int64 worldPtr, bool hasPick, unsigned char pickModes)
        : thisPtr(worldPtr), savedA(0), savedB(0), active(false)
    {
        if (!thisPtr || !IsPointerLikeX64((uint64_t)thisPtr)) return;
        if (!SafeReadPod((const unsigned char*)(thisPtr + WORLD_PICK_MODE_A_OFFSET), &savedA) ||
            !SafeReadPod((const unsigned char*)(thisPtr + WORLD_PICK_MODE_B_OFFSET), &savedB)) {
            return;
        }
        active = true;
        const unsigned char targetA = (hasPick && (pickModes & 0x01u) != 0u) ? 1u : 0u;
        const unsigned char targetB = (hasPick && (pickModes & 0x02u) != 0u) ? 1u : 0u;
        (void)SafeWritePod((unsigned char*)(thisPtr + WORLD_PICK_MODE_A_OFFSET), targetA);
        (void)SafeWritePod((unsigned char*)(thisPtr + WORLD_PICK_MODE_B_OFFSET), targetB);
    }

    ~ScopedRoadPickModesGuard()
    {
        if (!active) return;
        (void)SafeWritePod((unsigned char*)(thisPtr + WORLD_PICK_MODE_A_OFFSET), savedA);
        (void)SafeWritePod((unsigned char*)(thisPtr + WORLD_PICK_MODE_B_OFFSET), savedB);
        active = false;
    }

    ScopedRoadPickModesGuard(const ScopedRoadPickModesGuard&) = delete;
    ScopedRoadPickModesGuard& operator=(const ScopedRoadPickModesGuard&) = delete;
};

static void EnsureDragNodes(__int64 manager, bool logOnAlloc);

static void ResetManagerDragState(__int64 manager)
{
    if (!IsPointerLikeX64((uint64_t)manager)) return;
    unsigned char tailProbe = 0;
    if (!SafeMemcpyPod(&tailProbe, (const void*)(manager + 0x74B), 1)) return;
    DiagLog_BeginSafeSeh();
    __try {
        const int kExtraPreviewOffsets[2] = { 0x5F8, 0x600 };
        for (int off : kExtraPreviewOffsets) {
            void* p = *(void**)(manager + off);
            if (p) {
                SafeQueueDeleteMesh(manager, p);
                *(void**)(manager + off) = nullptr;
            }
        }
        *(unsigned char*)(manager + 0x312) = 0;
        memset((void*)(manager + 0x328), 0, 24);
        *(long long*)(manager + MGR_ROAD_LINK_OFFSET) = 0;
        *(long long*)(manager + MGR_ROAD_LINK_EXTRA_OFFSET) = 0;
        *(long long*)(manager + 0x340) = 0;
        *(long long*)(manager + 0x348) = 0;
        *(long long*)(manager + 0x350) = 0;
        *(int*)(manager + 0x358) = 0;
        *(long long*)(manager + 0x360) = 0;
        *(int*)(manager + 0x368) = 0;
        *(long long*)(manager + 0x370) = 0;
        *(__int64*)(manager + MGR_UPG_NODE_OFFSET) = 0;
        *(__int64*)(manager + MGR_UPG_SEGMENT_OFFSET) = 0;
        *(int*)(manager + MGR_UPG_RANGE_START_OFFSET) = -1;
        *(int*)(manager + MGR_UPG_RANGE_END_OFFSET) = -1;
        *(unsigned char*)(manager + MGR_UPG_GATE_OFFSET) = 0;
        *(long long*)(manager + MGR_HOVER_SEGMENT_COPY_OFFSET) = 0;
        *(unsigned char*)(manager + MGR_UPG_MULTI_OFFSET) = 0;
        *(unsigned char*)(manager + MGR_VALID_OFFSET) = 0;
        *(int*)(manager + MGR_ERROR_CATEGORY_OFFSET) = -1;
        *(unsigned int*)(manager + MGR_ERROR_SUBCODE_OFFSET) = 0;
        *(unsigned char*)(manager + 0x5CB) = 0;
        *(unsigned char*)(manager + 0x5CC) = 0;
        *(long long*)(manager + 0x740) = 0;
        *(unsigned char*)(manager + MGR_START_ATTACHED_OFFSET) = 0;
        *(unsigned char*)(manager + MGR_END_ATTACHED_OFFSET) = 0;
        *(unsigned char*)(manager + 0x74A) = 0;
        *(unsigned char*)(manager + 0x74B) = 0;
        if (SafeMemcpyPod(&tailProbe, (const void*)(manager + 0x763), 1)) {
            memset((void*)(manager + 0x74C), 0, 24);
        }
        (void)EmptyManagerShortlist(manager);
        *(__int64*)(manager + MGR_START_NODE_OFFSET) = 0;
        *(__int64*)(manager + MGR_END_NODE_OFFSET) = 0;
        SafeCallManagerReset(manager);
        // Re-allocate idle temp start/end nodes so active/hover road tool ticks (FCAF0 +0x5235ED)
        // never dereference NULL +0x428/+0x430 on the frame after a reset or drag cancellation.
        EnsureDragNodes(manager, false);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

static std::unordered_map<__int64, uint8_t> g_plannedSegOwner;
static std::vector<__int64> g_placementPlannedSnap;
static bool g_placementPlannedScopeActive = false;
static volatile LONG g_readSegOwnerRejectLogs = 0;

static void LogReadSegOwnerReject(__int64 seg, const char* reason, __int64 ownerBld, __int64 n0, __int64 n1)
{
    if (InterlockedIncrement(&g_readSegOwnerRejectLogs) <= 16) {
        DiagLog_Printf("WARN", "[ROAD_SYNC] read_seg_owner_reject seg=%llX reason=%s ownerBld=%llX n0=%llX n1=%llX",
                       (unsigned long long)seg, reason,
                       (unsigned long long)ownerBld, (unsigned long long)n0, (unsigned long long)n1);
    }
}

static bool ReadSegOwnerCoords(__int64 seg, float* outX, float* outZ)
{
    if (!outX || !outZ) return false;
    if (!IsPointerLikeX64((uintptr_t)seg)) {
        LogReadSegOwnerReject(seg, "bad_seg", 0, 0, 0);
        return false;
    }
    __int64 ownerBld = 0;
    bool sawBadOwner = false;
    bool sawNonFinite = false;
    if (SafeReadPod((const void*)(seg + SEG_OWNER_OFFSET), &ownerBld) && ownerBld != 0) {
        if (IsPointerLikeX64((uintptr_t)ownerBld)) {
            float bx = 0.0f, bz = 0.0f;
            if (SafeReadPod((const void*)(ownerBld + BUILDING_POS_OFFSET), &bx) &&
                SafeReadPod((const void*)(ownerBld + BUILDING_POS_OFFSET + 8), &bz)) {
                if (isfinite(bx) && isfinite(bz)) {
                    *outX = bx;
                    *outZ = bz;
                    return true;
                }
                sawNonFinite = true;
            } else {
                sawBadOwner = true;
            }
        } else {
            sawBadOwner = true;
        }
    }
    __int64 n0 = 0, n1 = 0;
    if (SafeReadPod((const void*)(seg + SEG_NODE0_OFFSET), &n0) &&
        SafeReadPod((const void*)(seg + SEG_NODE1_OFFSET), &n1) &&
        IsPointerLikeX64((uintptr_t)n0) && IsPointerLikeX64((uintptr_t)n1)) {
        float p0[3] = {}, p1[3] = {};
        if (SafeMemcpyPod(p0, (const void*)(n0 + NODE_POS_OFFSET), sizeof(p0)) &&
            SafeMemcpyPod(p1, (const void*)(n1 + NODE_POS_OFFSET), sizeof(p1))) {
            if (isfinite(p0[0]) && isfinite(p0[2]) && isfinite(p1[0]) && isfinite(p1[2])) {
                *outX = 0.5f * (p0[0] + p1[0]);
                *outZ = 0.5f * (p0[2] + p1[2]);
                return true;
            }
            LogReadSegOwnerReject(seg, "nonfinite", ownerBld, n0, n1);
            return false;
        }
    }
    const char* reason = sawNonFinite ? "nonfinite" : (sawBadOwner ? "bad_owner" : "bad_nodes");
    LogReadSegOwnerReject(seg, reason, ownerBld, n0, n1);
    return false;
}

bool RoadSync_ReadSegOwnerCoordsForTest(__int64 seg, float* outX, float* outZ)
{
    return ReadSegOwnerCoords(seg, outX, outZ);
}

void RoadSync_RegisterPlannedSegmentOwner(__int64 seg, int owner)
{
    if (!seg || (owner != 1 && owner != 2)) return;
    g_plannedSegOwner[seg] = (uint8_t)owner;
    float mx = 0.0f, mz = 0.0f;
    if (ReadSegOwnerCoords(seg, &mx, &mz)) {
        TwoStates_RegisterBuildingOwner(TwoStates_BuildingPosKey(mx, mz), owner);
    }
}

void RoadSync_SetPlannedSegmentOwnerForTest(__int64 seg, int owner)
{
    if (!seg) return;
    if (owner == 1 || owner == 2)
        g_plannedSegOwner[seg] = (uint8_t)owner;
    else
        g_plannedSegOwner.erase(seg);
}

int RoadSync_GetPlannedSegmentOwner(__int64 seg)
{
    if (!seg) return 0;
    auto it = g_plannedSegOwner.find(seg);
    if (it != g_plannedSegOwner.end() && (it->second == 1 || it->second == 2))
        return (int)it->second;
    float mx = 0.0f, mz = 0.0f;
    if (ReadSegOwnerCoords(seg, &mx, &mz))
        return TwoStates_GetBuildingOwner(0, mx, mz);
    return 0;
}

void RoadSync_ClearPlannedSegments()
{
    g_plannedSegOwner.clear();
    g_placementPlannedSnap.clear();
    g_placementPlannedScopeActive = false;
    InterlockedExchange(&g_readSegOwnerRejectLogs, 0);
}

static void AppendManagerSegmentsToSnapshot(__int64 manager, std::vector<__int64>& out)
{
    if (!IsPointerLikeX64((uint64_t)manager)) return;
    __int64* begin = nullptr;
    __int64* end = nullptr;
    if (!SafeReadPod((const void*)(manager + MGR_SEGMENTS_BEGIN_OFFSET), &begin) ||
        !SafeReadPod((const void*)(manager + MGR_SEGMENTS_END_OFFSET), &end)) {
        return;
    }
    if (!begin || end <= begin || (end - begin) > 65536) return;
    const size_t count = (size_t)(end - begin);
    const size_t oldSize = out.size();
    out.resize(oldSize + count);
    if (!SafeMemcpyPod(out.data() + oldSize, begin, count * sizeof(__int64))) {
        out.resize(oldSize);
    }
}

void RoadSync_BeginPlacementPlannedOwnerScope(int owner)
{
    g_placementPlannedSnap.clear();
    g_placementPlannedScopeActive = false;
    if ((owner != 1 && owner != 2) || !g_exe) return;
    const __int64 thisPtr = GetWorldThisPtr();
    if (!IsPointerLikeX64((uint64_t)thisPtr)) return;
    for (int c = 0; c < ROAD_SYNC_CATEGORY_COUNT; ++c) {
        __int64 mgr = 0;
        if (SafeReadPod((const void*)(thisPtr + g_categories[c].managerOffset), &mgr) && mgr) {
            AppendManagerSegmentsToSnapshot(mgr, g_placementPlannedSnap);
        }
    }
    std::sort(g_placementPlannedSnap.begin(), g_placementPlannedSnap.end());
    g_placementPlannedSnap.erase(
        std::unique(g_placementPlannedSnap.begin(), g_placementPlannedSnap.end()),
        g_placementPlannedSnap.end());
    g_placementPlannedScopeActive = true;
}

static void SnapshotManagerSegments(__int64 manager, std::vector<__int64>& out);

static int TagNewPlannedSegmentsInManager(__int64 manager, const std::vector<__int64>& beforeSorted, int owner)
{
    std::vector<__int64> cur;
    SnapshotManagerSegments(manager, cur);
    int tagged = 0;
    for (__int64 seg : cur) {
        if (!seg || !IsPointerLikeX64((uint64_t)seg)) continue;
        if (std::binary_search(beforeSorted.begin(), beforeSorted.end(), seg)) continue;
        uint8_t planned = 0;
        if (!SafeReadPod((const void*)(seg + EDGE_PLANNED_OFFSET), &planned) || planned == 0) continue;
        RoadSync_RegisterPlannedSegmentOwner(seg, owner);
        ++tagged;
    }
    return tagged;
}

int RoadSync_EndPlacementPlannedOwnerScope(int owner)
{
    if ((owner != 1 && owner != 2) || !g_placementPlannedScopeActive || !g_exe) {
        g_placementPlannedSnap.clear();
        g_placementPlannedScopeActive = false;
        return 0;
    }
    const __int64 thisPtr = GetWorldThisPtr();
    int tagged = 0;
    if (IsPointerLikeX64((uint64_t)thisPtr)) {
        for (int c = 0; c < ROAD_SYNC_CATEGORY_COUNT; ++c) {
            __int64 mgr = 0;
            if (SafeReadPod((const void*)(thisPtr + g_categories[c].managerOffset), &mgr) &&
                IsPointerLikeX64((uint64_t)mgr)) {
                tagged += TagNewPlannedSegmentsInManager(mgr, g_placementPlannedSnap, owner);
            }
        }
    }
    g_placementPlannedSnap.clear();
    g_placementPlannedScopeActive = false;
    return tagged;
}

static void SnapshotManagerSegments(__int64 manager, std::vector<__int64>& out)
{
    out.clear();
    if (!manager) return;
    __int64* begin = nullptr;
    __int64* end = nullptr;
    if (!SafeReadPod((const void*)(manager + MGR_SEGMENTS_BEGIN_OFFSET), &begin) ||
        !SafeReadPod((const void*)(manager + MGR_SEGMENTS_END_OFFSET), &end))
        return;
    if (!begin || end <= begin || (end - begin) > 65536) return;
    size_t count = (size_t)(end - begin);
    out.resize(count);
    if (!SafeMemcpyPod(out.data(), begin, count * sizeof(__int64)))
        out.clear();
}

static void TagNewManagerSegments(__int64 manager, const std::vector<__int64>& before, int owner)
{
    if (!manager || (owner != 1 && owner != 2)) return;
    std::vector<__int64> after;
    SnapshotManagerSegments(manager, after);
    for (__int64 seg : after) {
        if (!seg) continue;
        bool existed = false;
        for (__int64 oldSeg : before) {
            if (oldSeg == seg) { existed = true; break; }
        }
        if (!existed) {
            RoadSync_RegisterPlannedSegmentOwner(seg, owner);
        }
    }
}

// The replay sees the same "camera-visible" edges as the sender's does.
static bool ApplySegmentImpl(const RoadSyncSegment& seg, bool* outEngineAccepted)
{
    const RoadSyncCategoryInfo* info = RoadSync_GetCategoryInfo(seg.category);
    __int64 manager = 0;
    if (info && info->enabled)
        SafeReadPod((const void*)(GetWorldThisPtr() + info->managerOffset), &manager);
    int owner = TwoStates_GetCommandOwner();
    if (owner == 0) owner = TwoStates_LocalState();
    std::vector<__int64> beforeSegs;
    if (manager && (owner == 1 || owner == 2))
        SnapshotManagerSegments(manager, beforeSegs);

    ScopeBox box = {};
    BoxAdd(box, seg.startNode);
    BoxAdd(box, seg.endNode);
    for (int i = 0; i < seg.pointCount && i < ROAD_SYNC_MAX_POINTS; i++) BoxAdd(box, seg.points[i].pos);
    bool scoped = BeginScope(box, SCOPE_ROAD_MARGIN);
    bool ok = false;
    {
        const bool hasPick = (seg.snapFlags & ROAD_SYNC_SNAP_HAS_PICK) != 0u;
        const unsigned char pickModes = static_cast<unsigned char>(
            ((seg.snapFlags & ROAD_SYNC_SNAP_PICK_A) ? 0x01u : 0u) |
            ((seg.snapFlags & ROAD_SYNC_SNAP_PICK_B) ? 0x02u : 0u));
        ScopedRoadPickModesGuard pickGuard(GetWorldThisPtr(), hasPick, pickModes);
        ok = ApplySegmentImplInner(seg, outEngineAccepted);
    }
    if (scoped) ViewListScope_End();

    if (ok && manager && (owner == 1 || owner == 2))
        TagNewManagerSegments(manager, beforeSegs, owner);
    return ok;
}

#define OPERATOR_NEW_RVA 0x890C14
#define NODE_ALLOC_RVA 0x890C14 // operator new
#define NODE_CTOR_RVA 0x1173D0  // node constructor (returns the node)
#define NODE_OBJECT_SIZE 0xE8

static const unsigned char kOperatorNewEntry[16] = { 0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b,
                                                     0xd9, 0xeb, 0x21, 0x48, 0x8b, 0xcb, 0xe8, 0xcd };
static __int64 (*g_dragNodeAllocForTest)() = nullptr;
static bool g_warnedOpNewMismatch = false;

static __int64 AllocFreshDragNode()
{
    if (g_dragNodeAllocForTest) return g_dragNodeAllocForTest();
    if (!g_exeBase) return 0;
    if (!SafeBytesMatch(g_exeBase + OPERATOR_NEW_RVA, kOperatorNewEntry, sizeof(kOperatorNewEntry))) {
        uint16_t mzMagic = 0;
        if (SafeReadPod(g_exeBase, &mzMagic) && mzMagic == 0x5A4Du && !g_warnedOpNewMismatch) {
            g_warnedOpNewMismatch = true;
            Logf("republicmp  ROAD_SYNC: WARNING operator new signature mismatch at RVA 0x%X - skipping drag node alloc",
                 (unsigned)OPERATOR_NEW_RVA);
        }
        return 0;
    }
    typedef void* (*NewFn)(size_t);
    typedef __int64 (*NodeCtorVoidFn)(void*);
    void* raw = ((NewFn)(g_exeBase + NODE_ALLOC_RVA))(NODE_OBJECT_SIZE);
    if (!raw) return 0;
    return ((NodeCtorVoidFn)(g_exeBase + NODE_CTOR_RVA))(raw);
}

static void EnsureDragNode(__int64 manager, int nodeOffset, bool logOnAlloc = true)
{
    __int64 existing = 0;
    if (!SafeReadPod((const void*)(manager + nodeOffset), &existing) || existing != 0) return;
    __int64 node = AllocFreshDragNode();
    if (!node) return;
    SafeWritePod((void*)(manager + nodeOffset), node);
    if (logOnAlloc) {
        Logf("republicmp  ROAD_SYNC:   made the manager's %s drag node", nodeOffset == MGR_START_NODE_OFFSET ? "start" : "end");
    }
}

static void EnsureDragNodes(__int64 manager, bool logOnAlloc)
{
    EnsureDragNode(manager, MGR_START_NODE_OFFSET, logOnAlloc);
    EnsureDragNode(manager, MGR_END_NODE_OFFSET, logOnAlloc);
}

static RoadSyncPoint* SnapshotManagerRoute(__int64 manager, int* outCount)
{
    if (outCount) *outCount = 0;
    if (!IsPointerLikeX64((uint64_t)manager)) return nullptr;
    const char* rBeg = nullptr;
    const char* rEnd = nullptr;
    if (!SafeReadPod((const void*)(manager + MGR_ROUTE_BEGIN_OFFSET), &rBeg) ||
        !SafeReadPod((const void*)(manager + MGR_ROUTE_END_OFFSET), &rEnd)) {
        return nullptr;
    }
    if (!rBeg || !rEnd || rEnd <= rBeg || !IsPointerLikeX64((uint64_t)(uintptr_t)rBeg)) {
        return nullptr;
    }
    const uintptr_t begAddr = (uintptr_t)rBeg;
    const uintptr_t endAddr = (uintptr_t)rEnd;
    const size_t bytes = (size_t)(endAddr - begAddr);
    if ((bytes % sizeof(RoadSyncPoint)) != 0) return nullptr;
    const size_t count = bytes / sizeof(RoadSyncPoint);
    if (count == 0 || count > ROAD_SYNC_MAX_POINTS) return nullptr;
    const RoadSyncPoint* lastElem = (const RoadSyncPoint*)rEnd - 1;
    if (!IsPointerLikeX64((uint64_t)(uintptr_t)lastElem)) return nullptr;
    RoadSyncPoint* pts = (RoadSyncPoint*)malloc(count * sizeof(RoadSyncPoint));
    if (!pts) return nullptr;
    if (!SafeMemcpyPod(pts, rBeg, count * sizeof(RoadSyncPoint))) {
        free(pts);
        return nullptr;
    }
    if (outCount) *outCount = (int)count;
    return pts;
}

static void RestoreManagerRoute(__int64 manager, const RoadSyncPoint* pts, int count)
{
    if (!manager || !pts || count <= 0) return;
    RawVectorHeader route = { pts, pts + count, pts + count };
    SafeCallVecAssign((__int64*)(manager + MGR_ROUTE_BEGIN_OFFSET), &route);
}

using SavedManagerDragState = RoadSyncManagerDragState;

static void FreeSavedManagerRoute(SavedManagerDragState* st)
{
    if (!st) return;
    RoadSyncPoint* pts = st->routePts;
    st->routePts = nullptr;
    st->routeCount = 0;
    if (pts) free(pts);
}

static bool SavedDragAnchorsValid(__int64 manager, const SavedManagerDragState& st)
{
    if (st.startNodeWasInNet && !InPointerList(manager + NET_NODES_OFFSET, st.startNode)) return false;
    if (st.field740WasInNet && !InPointerList(manager + NET_NODES_OFFSET, st.field740)) return false;
    if (st.edge340WasInMgr && !InPointerList(manager + MGR_SEGMENTS_BEGIN_OFFSET, st.portBldStart)) return false;
    if (st.node348WasInMgr && !InPointerList(manager + NET_NODES_OFFSET, st.portIdxStart)) return false;
    __int64 roadNet = (st.seg360WasInRoad || st.node370WasInRoad) ? RoadNetwork() : 0;
    if (st.seg360WasInRoad && (!roadNet || !InPointerList(roadNet + MGR_SEGMENTS_BEGIN_OFFSET, st.ownSegStart))) return false;
    if (st.node370WasInRoad && (!roadNet || !InPointerList(roadNet + NET_NODES_OFFSET, st.ownNodeStart))) return false;
    return true;
}

// True for NULL or an idle placeholder node allocated by ResetManagerDragState / NODE_CTOR_RVA
// (id == -1, pos == {0,0,0}, not in NET_NODES). Distinguishes idle managers from active drags.
static bool IsIdlePlaceholderDragNode(__int64 mgr, __int64 node, int* outNodeId = nullptr)
{
    if (outNodeId) *outNodeId = 0;
    if (node == 0) return true;
    if (!IsPointerLikeX64((uint64_t)node)) return false;
    int nodeId = 0;
    float pos[3] = {};
    if (!SafeReadPod((const void*)node, &nodeId) ||
        !SafeMemcpyPod(pos, (const void*)(node + NODE_POS_OFFSET), sizeof(pos))) {
        return false;
    }
    if (outNodeId) *outNodeId = nodeId;
    return nodeId == -1 && pos[0] == 0.0f && pos[1] == 0.0f && pos[2] == 0.0f &&
           !InPointerList(mgr + NET_NODES_OFFSET, node);
}

static void SaveManagerDragState(__int64 thisPtr, __int64 manager, SavedManagerDragState* out,
                                 const char* categoryName)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!IsPointerLikeX64((uint64_t)thisPtr) || !IsPointerLikeX64((uint64_t)manager)) return;
    unsigned char dragActive = 0;
    if (!SafeReadPod((const void*)(thisPtr + TOOL_DRAG_ACTIVE_OFFSET), &dragActive)) return;
    out->dragActive = dragActive;
    if (dragActive == 0) return;
    unsigned char tailProbe = 0;
    if (!SafeMemcpyPod(&tailProbe, (const void*)(manager + 0x763), 1)) return;

    bool logRejectedEndNode = false;
    __int64 rejectedEndNodeVal = 0;
    bool sehThrew = false;

    DiagLog_BeginSafeSeh();
    __try {
        void* previewA = *(void**)(manager + 0x5F8);
        void* previewB = *(void**)(manager + 0x600);
        __int64 startNode = *(__int64*)(manager + MGR_START_NODE_OFFSET);
        __int64 endNode = *(__int64*)(manager + MGR_END_NODE_OFFSET);
        unsigned char startAtt = *(unsigned char*)(manager + MGR_START_ATTACHED_OFFSET);
        unsigned char endAtt = *(unsigned char*)(manager + MGR_END_ATTACHED_OFFSET);
        // Invariant: a committed live node in NET_NODES can never be restored into +0x430 (endNode).
        if (endNode != 0 && InPointerList(manager + NET_NODES_OFFSET, endNode)) {
            out->managerHadDrag = false;
            out->endNodeRejected = true;
            logRejectedEndNode = true;
            rejectedEndNodeVal = endNode;
            __leave;
        }
        RoadSyncPoint* routePts = SnapshotManagerRoute(manager, &out->routeCount);
        out->routePts = routePts;
        int endNodeId = 0;
        const bool startIdle = IsIdlePlaceholderDragNode(manager, startNode);
        const bool endIdle = IsIdlePlaceholderDragNode(manager, endNode, &endNodeId);
        if (!previewA && !previewB && out->routeCount == 0 && startAtt == 0 && endAtt == 0 &&
            startIdle && (endIdle || endNodeId == -1)) {
            FreeSavedManagerRoute(out);
            __leave;
        }
        out->startNode = startNode;
        out->endNode = endNode;
        out->field740 = *(__int64*)(manager + 0x740);
        out->startAttached = *(unsigned char*)(manager + MGR_START_ATTACHED_OFFSET);
        out->endAttached = *(unsigned char*)(manager + MGR_END_ATTACHED_OFFSET);
        out->snapModeStart = *(unsigned char*)(manager + 0x74A);
        out->snapModeEnd = *(unsigned char*)(manager + 0x74B);
        out->snapFlag5CB = *(unsigned char*)(manager + 0x5CB);
        out->snapFlag5CC = *(unsigned char*)(manager + 0x5CC);
        out->needsTerrainLevel = *(unsigned char*)(manager + 0x312);
        memcpy(out->startDir, (const void*)(manager + 0x328), sizeof(out->startDir));
        memcpy(out->snapOffsetStart, (const void*)(manager + 0x74C), 12);
        memcpy(out->snapOffsetEnd, (const void*)(manager + 0x758), 12);
        out->portBldStart = *(long long*)(manager + 0x340);
        out->portIdxStart = *(long long*)(manager + 0x348);
        out->portBldEnd = *(long long*)(manager + 0x350);
        out->portIdxEnd = *(int*)(manager + 0x358);
        out->ownSegStart = *(long long*)(manager + 0x360);
        out->ownPtStart = *(int*)(manager + 0x368);
        out->ownNodeStart = *(long long*)(manager + 0x370);
        out->startNodeWasInNet = (out->startNode != 0 && InPointerList(manager + NET_NODES_OFFSET, out->startNode));
        out->field740WasInNet = (out->field740 != 0 && InPointerList(manager + NET_NODES_OFFSET, out->field740));
        out->edge340WasInMgr = (out->portBldStart != 0 && InPointerList(manager + MGR_SEGMENTS_BEGIN_OFFSET, out->portBldStart));
        out->node348WasInMgr = (out->portIdxStart != 0 && InPointerList(manager + NET_NODES_OFFSET, out->portIdxStart));
        __int64 roadNet = (out->ownSegStart != 0 || out->ownNodeStart != 0) ? RoadNetwork() : 0;
        out->seg360WasInRoad = (roadNet != 0 && out->ownSegStart != 0 &&
                                InPointerList(roadNet + MGR_SEGMENTS_BEGIN_OFFSET, out->ownSegStart));
        out->node370WasInRoad = (roadNet != 0 && out->ownNodeStart != 0 &&
                                 InPointerList(roadNet + NET_NODES_OFFSET, out->ownNodeStart));
        // Commit preview ownership only after all reads succeed so mid-save SEH never strands previews.
        out->previewA = previewA;
        out->previewB = previewB;
        out->managerHadDrag = true;
        *(void**)(manager + 0x5F8) = nullptr;
        *(void**)(manager + 0x600) = nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        sehThrew = true;
    }
    DiagLog_EndSafeSeh();

    if (sehThrew) {
        FreeSavedManagerRoute(out);
        out->managerHadDrag = false;
        out->saveFaulted = true;
        out->previewA = nullptr;
        out->previewB = nullptr;
    }
    if (logRejectedEndNode && H && H->log) {
        Logf("republicmp  ROAD_SYNC: rejected committed endNode in %s (endNode=0x%llX)",
             (categoryName && categoryName[0]) ? categoryName : "?",
             (unsigned long long)rejectedEndNodeVal);
    }
}

static bool ManagerHasLiveDragFields(__int64 mgr)
{
    if (!IsPointerLikeX64((uint64_t)mgr)) return false;
    __int64 sNode = 0;
    __int64 eNode = 0;
    void* pA = nullptr;
    void* pB = nullptr;
    const char* rBeg = nullptr;
    const char* rEnd = nullptr;
    unsigned char sAtt = 0;
    unsigned char eAtt = 0;
    if (!SafeReadPod((const void*)(mgr + MGR_START_NODE_OFFSET), &sNode) ||
        !SafeReadPod((const void*)(mgr + MGR_END_NODE_OFFSET), &eNode) ||
        !SafeReadPod((const void*)(mgr + 0x5F8), &pA) ||
        !SafeReadPod((const void*)(mgr + 0x600), &pB) ||
        !SafeReadPod((const void*)(mgr + MGR_ROUTE_BEGIN_OFFSET), &rBeg) ||
        !SafeReadPod((const void*)(mgr + MGR_ROUTE_END_OFFSET), &rEnd) ||
        !SafeReadPod((const void*)(mgr + MGR_START_ATTACHED_OFFSET), &sAtt) ||
        !SafeReadPod((const void*)(mgr + MGR_END_ATTACHED_OFFSET), &eAtt)) {
        return false;
    }
    if (eNode != 0 && InPointerList(mgr + NET_NODES_OFFSET, eNode)) {
        return false;
    }
    const bool hasRoute = (rBeg && rEnd && rEnd > rBeg);
    if (pA != nullptr || pB != nullptr || hasRoute || sAtt != 0 || eAtt != 0) {
        return true;
    }
    if (!IsIdlePlaceholderDragNode(mgr, sNode)) {
        return true;
    }
    int eNodeId = 0;
    if (eNode != 0 && !IsIdlePlaceholderDragNode(mgr, eNode, &eNodeId) && eNodeId != -1) {
        return true;
    }
    return false;
}

static bool HasOtherManagerActiveDrag(__int64 thisPtr, __int64 excludeMgr)
{
    if (!IsPointerLikeX64((uint64_t)thisPtr)) return false;
    for (int c = 0; c < ROAD_SYNC_CATEGORY_COUNT; ++c) {
        __int64 mgr = 0;
        if (!SafeReadPod((const void*)(thisPtr + g_categories[c].managerOffset), &mgr)) continue;
        if (!mgr || mgr == excludeMgr) continue;
        if (ManagerHasLiveDragFields(mgr)) return true;
    }
    return false;
}

static void CancelOrKeepOtherDragActive(__int64 thisPtr, __int64 manager, unsigned char restoredDragActive)
{
    if (HasOtherManagerActiveDrag(thisPtr, manager)) {
        SafeWritePod((void*)(thisPtr + TOOL_DRAG_ACTIVE_OFFSET), restoredDragActive);
    } else {
        ClearWorldToolDragScratch(thisPtr);
        SafeWritePod((void*)(thisPtr + TOOL_DRAG_ACTIVE_OFFSET), (unsigned char)0);
    }
}

static void RestoreManagerDragStateFields(__int64 thisPtr, __int64 manager, const SavedManagerDragState* st,
                                          bool writeDragActive, bool* outInvalidated, bool* outRestored = nullptr)
{
    if (!st || !thisPtr || !manager || st->dragActive == 0) return;
    if (!st->managerHadDrag) {
        if (writeDragActive) {
            if (st->endNodeRejected || st->saveFaulted) {
                CancelOrKeepOtherDragActive(thisPtr, manager, st->dragActive);
            } else {
                *(unsigned char*)(thisPtr + TOOL_DRAG_ACTIVE_OFFSET) = st->dragActive;
            }
        }
        return;
    }
    unsigned char tailProbe = 0;
    if (!SafeMemcpyPod(&tailProbe, (const void*)(manager + 0x763), 1) ||
        !SavedDragAnchorsValid(manager, *st)) {
        SafeQueueDeleteMesh(manager, st->previewA);
        SafeQueueDeleteMesh(manager, st->previewB);
        ResetManagerDragState(manager);
        if (writeDragActive) {
            CancelOrKeepOtherDragActive(thisPtr, manager, st->dragActive);
        }
        if (outInvalidated) *outInvalidated = true;
        Logf("republicmp  ROAD_SYNC: cancelled saved local drag because replayed command invalidated its anchor");
        return;
    }
    *(void**)(manager + 0x5F8) = st->previewA;
    *(void**)(manager + 0x600) = st->previewB;
    if (st->startNode) *(__int64*)(manager + MGR_START_NODE_OFFSET) = st->startNode;
    if (st->endNode) *(__int64*)(manager + MGR_END_NODE_OFFSET) = st->endNode;
    EnsureDragNode(manager, MGR_START_NODE_OFFSET);
    EnsureDragNode(manager, MGR_END_NODE_OFFSET);
    *(__int64*)(manager + 0x740) = st->field740;
    *(unsigned char*)(manager + MGR_START_ATTACHED_OFFSET) = st->startAttached;
    *(unsigned char*)(manager + MGR_END_ATTACHED_OFFSET) = st->endAttached;
    *(unsigned char*)(manager + 0x74A) = st->snapModeStart;
    *(unsigned char*)(manager + 0x74B) = st->snapModeEnd;
    *(unsigned char*)(manager + 0x5CB) = st->snapFlag5CB;
    *(unsigned char*)(manager + 0x5CC) = st->snapFlag5CC;
    *(unsigned char*)(manager + 0x312) = st->needsTerrainLevel;
    memcpy((void*)(manager + 0x328), st->startDir, sizeof(st->startDir));
    memcpy((void*)(manager + 0x74C), st->snapOffsetStart, 12);
    memcpy((void*)(manager + 0x758), st->snapOffsetEnd, 12);
    *(long long*)(manager + 0x340) = st->portBldStart;
    *(long long*)(manager + 0x348) = st->portIdxStart;
    *(long long*)(manager + 0x350) = st->portBldEnd;
    *(int*)(manager + 0x358) = st->portIdxEnd;
    *(long long*)(manager + 0x360) = st->ownSegStart;
    *(int*)(manager + 0x368) = st->ownPtStart;
    *(long long*)(manager + 0x370) = st->ownNodeStart;
    RestoreManagerRoute(manager, st->routePts, st->routeCount);
    if (outRestored) *outRestored = true;
    if (writeDragActive) {
        *(unsigned char*)(thisPtr + TOOL_DRAG_ACTIVE_OFFSET) = st->dragActive;
    }
}

static void RestoreManagerDragState(__int64 thisPtr, __int64 manager, SavedManagerDragState* st)
{
    if (!st) return;
    RestoreManagerDragStateFields(thisPtr, manager, st, true, nullptr);
    FreeSavedManagerRoute(st);
}

static bool CanAccessManagerPreviewAutoConnState(__int64 manager)
{
    if (!IsPointerLikeX64((uint64_t)manager)) return false;
#if defined(__SANITIZE_ADDRESS__)
    if (__asan_region_is_poisoned((void*)manager, NET_MGR_PREVIEW_VALID_OFFSET + 1u) != nullptr) return false;
#endif
    return true;
}

// Isolates [mgr + 0x324] (float preview dt accumulator, 0x1405235C2) and [mgr + 0x530]
// (uint8_t variant/port validation byte, 0x1405254EE) during building placement auto-connections.
static void NormalizeFootpathManagerForAutoConn(__int64 manager, bool* outHasPreviewState,
                                                float* outPreviewAccum, unsigned char* outPreviewValid)
{
    *outHasPreviewState = false;
    *outPreviewAccum = 0.0f;
    *outPreviewValid = 0u;
    if (!CanAccessManagerPreviewAutoConnState(manager)) return;
    if (!SafeReadPod((const void*)(manager + NET_MGR_PREVIEW_ACCUM_OFFSET), outPreviewAccum) ||
        !SafeReadPod((const void*)(manager + NET_MGR_PREVIEW_VALID_OFFSET), outPreviewValid)) {
        return;
    }
    *outHasPreviewState = true;
    (void)SafeWritePod((void*)(manager + NET_MGR_PREVIEW_ACCUM_OFFSET), 0.0f);
    (void)SafeWritePod((void*)(manager + NET_MGR_PREVIEW_VALID_OFFSET), (unsigned char)0u);
}

static void RestoreFootpathManagerAfterAutoConn(__int64 manager, bool hasPreviewState,
                                                float previewAccum, unsigned char previewValid)
{
    if (!hasPreviewState || !CanAccessManagerPreviewAutoConnState(manager)) return;
    (void)SafeWritePod((void*)(manager + NET_MGR_PREVIEW_ACCUM_OFFSET), previewAccum);
    (void)SafeWritePod((void*)(manager + NET_MGR_PREVIEW_VALID_OFFSET), previewValid);
}

static void SaveAndNormalizeManagerCurve(__int64 manager, bool* outHasCurve, float* outCurve, float* outAux)
{
    if (!IsPointerLikeX64((uint64_t)manager)) return;
    float c0 = 0.0f;
    float c1 = 0.0f;
    if (SafeReadPod((const void*)(manager + NET_MGR_CURVE_OFFSET), &c0) &&
        SafeReadPod((const void*)(manager + NET_MGR_CURVE_AUX_OFFSET), &c1)) {
        *outHasCurve = true;
        *outCurve = c0;
        *outAux = c1;
        SafeWritePod((void*)(manager + NET_MGR_CURVE_OFFSET), 0.0f);
        SafeWritePod((void*)(manager + NET_MGR_CURVE_AUX_OFFSET), 2.0f);
    }
}

static void RestoreManagerCurve(__int64 manager, bool hasCurve, float curve, float aux)
{
    if (!hasCurve || !IsPointerLikeX64((uint64_t)manager)) return;
    SafeWritePod((void*)(manager + NET_MGR_CURVE_OFFSET), curve);
    SafeWritePod((void*)(manager + NET_MGR_CURVE_AUX_OFFSET), aux);
}

static void ResetRestoredManagers(__int64 thisPtr, const bool restoredPerCat[ROAD_SYNC_CATEGORY_COUNT])
{
    for (int c = 0; c < ROAD_SYNC_CATEGORY_COUNT; ++c) {
        if (!restoredPerCat[c]) continue;
        __int64 mgr = 0;
        if (SafeReadPod((const void*)(thisPtr + g_categories[c].managerOffset), &mgr) &&
            IsPointerLikeX64((uint64_t)mgr)) {
            ResetManagerDragState(mgr);
        }
    }
}

void RoadSync_SaveAllManagersDragState(RoadSyncAllDragGuard* out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!g_exeBase) return;
    const __int64 thisPtr = GetWorldThisPtr();
    if (!IsPointerLikeX64((uint64_t)thisPtr)) return;
    out->thisPtr = thisPtr;
    SafeReadPod((const void*)(thisPtr + TOOL_DRAG_ACTIVE_OFFSET), &out->dragActive);
    SafeReadPod((const void*)(thisPtr + CONTINUING_Y_OFFSET_OFFSET), &out->continuingY);
    SafeMemcpyPod(out->dragScratch, (const void*)(thisPtr + WORLD_DRAG_START_POS_OFFSET), sizeof(out->dragScratch));
    // Mark active before looping managers so mid-save SEH still triggers __finally restore/cleanup.
    out->active = true;

    int activeMgrs = 0;
    int rejectedMgrs = 0;
    const char* primaryActiveCat = nullptr;
    const char* primaryRejectedCat = nullptr;

    for (int c = 0; c < ROAD_SYNC_CATEGORY_COUNT; ++c) {
        __int64 mgr = 0;
        if (!SafeReadPod((const void*)(thisPtr + g_categories[c].managerOffset), &mgr) ||
            !IsPointerLikeX64((uint64_t)mgr)) {
            continue;
        }
        SaveManagerDragState(thisPtr, mgr, &out->managers[c], g_categories[c].name);
        if (out->managers[c].managerHadDrag) {
            ++activeMgrs;
            if (!primaryActiveCat) primaryActiveCat = g_categories[c].name;
        }
        if (out->managers[c].endNodeRejected) {
            ++rejectedMgrs;
            if (!primaryRejectedCat) primaryRejectedCat = g_categories[c].name;
        }
        SaveAndNormalizeManagerCurve(mgr, &out->managers[c].hasCurve,
                                     &out->managers[c].curveValue, &out->managers[c].curveAux);
        NormalizeFootpathManagerForAutoConn(mgr, &out->managers[c].hasPreviewState,
                                            &out->managers[c].previewAccum, &out->managers[c].previewValid);
        ResetManagerDragState(mgr);
    }

    __int64 secondRailMgr = 0;
    if (SafeReadPod((const void*)(thisPtr + SECOND_RAIL_NETWORK_OFFSET), &secondRailMgr) &&
        IsPointerLikeX64((uint64_t)secondRailMgr)) {
        SaveAndNormalizeManagerCurve(secondRailMgr, &out->hasSecondRailCurve,
                                     &out->secondRailCurve, &out->secondRailCurveAux);
        NormalizeFootpathManagerForAutoConn(secondRailMgr, &out->hasSecondRailPreviewState,
                                            &out->secondRailPreviewAccum, &out->secondRailPreviewValid);
        ResetManagerDragState(secondRailMgr);
    }

    SafeWritePod((void*)(thisPtr + TOOL_DRAG_ACTIVE_OFFSET), (unsigned char)0);
    ClearWorldToolDragScratch(thisPtr);

    if ((activeMgrs > 0 || rejectedMgrs > 0) && H && H->log) {
        const char* primaryCat = primaryActiveCat ? primaryActiveCat : (primaryRejectedCat ? primaryRejectedCat : "NONE");
        Logf("republicmp  ROAD_SYNC: saved drag guard (dragActive=%u, activeMgrs=%d, rejectedMgrs=%d, primary=%s)",
             (unsigned)out->dragActive, activeMgrs, rejectedMgrs, primaryCat);
    }
}

void RoadSync_RestoreAllManagersDragState(RoadSyncAllDragGuard* saved)
{
    if (!saved) return;
    if (!saved->active || !g_exeBase || !IsPointerLikeX64((uint64_t)saved->thisPtr)) {
        for (int c = 0; c < ROAD_SYNC_CATEGORY_COUNT; ++c) {
            FreeSavedManagerRoute(&saved->managers[c]);
        }
        saved->active = false;
        return;
    }
    const __int64 thisPtr = saved->thisPtr;

    // Reset EVERY manager first so newly committed live nodes in +0x428/+0x430
    // are always detached even when saved->dragActive == 0.
    for (int c = 0; c < ROAD_SYNC_CATEGORY_COUNT; ++c) {
        __int64 mgr = 0;
        if (SafeReadPod((const void*)(thisPtr + g_categories[c].managerOffset), &mgr) &&
            IsPointerLikeX64((uint64_t)mgr)) {
            ResetManagerDragState(mgr);
        }
    }
    __int64 secondRailMgr = 0;
    if (SafeReadPod((const void*)(thisPtr + SECOND_RAIL_NETWORK_OFFSET), &secondRailMgr) &&
        IsPointerLikeX64((uint64_t)secondRailMgr)) {
        ResetManagerDragState(secondRailMgr);
        RestoreManagerCurve(secondRailMgr, saved->hasSecondRailCurve,
                            saved->secondRailCurve, saved->secondRailCurveAux);
        RestoreFootpathManagerAfterAutoConn(secondRailMgr, saved->hasSecondRailPreviewState,
                                            saved->secondRailPreviewAccum, saved->secondRailPreviewValid);
    }

    SafeWritePod((void*)(thisPtr + CONTINUING_Y_OFFSET_OFFSET), saved->continuingY);
    unsigned char scratchProbe = 0;
    if (SafeMemcpyPod(&scratchProbe, (const void*)(thisPtr + WORLD_DRAG_START_POS_OFFSET + WORLD_DRAG_SCRATCH_BYTES - 1), 1)) {
        SafeMemcpyPod((void*)(thisPtr + WORLD_DRAG_START_POS_OFFSET), saved->dragScratch, sizeof(saved->dragScratch));
    }

    bool anyInvalidated = false;
    bool anyRestored = false;
    bool anyEndNodeRejected = false;
    bool anySaveFaulted = false;
    bool restoredPerCat[ROAD_SYNC_CATEGORY_COUNT] = {};
    int restoredMgrs = 0;
    for (int c = 0; c < ROAD_SYNC_CATEGORY_COUNT; ++c) {
        if (saved->managers[c].endNodeRejected) {
            anyEndNodeRejected = true;
        }
        if (saved->managers[c].saveFaulted) {
            anySaveFaulted = true;
        }
        __int64 mgr = 0;
        if (SafeReadPod((const void*)(thisPtr + g_categories[c].managerOffset), &mgr) &&
            IsPointerLikeX64((uint64_t)mgr)) {
            RestoreManagerCurve(mgr, saved->managers[c].hasCurve,
                                saved->managers[c].curveValue, saved->managers[c].curveAux);
            RestoreFootpathManagerAfterAutoConn(mgr, saved->managers[c].hasPreviewState,
                                                saved->managers[c].previewAccum, saved->managers[c].previewValid);
            bool mgrRestored = false;
            DiagLog_BeginSafeSeh();
            __try {
                RestoreManagerDragStateFields(thisPtr, mgr, &saved->managers[c], false, &anyInvalidated, &mgrRestored);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                anyInvalidated = true;
            }
            DiagLog_EndSafeSeh();
            if (mgrRestored) {
                anyRestored = true;
                restoredPerCat[c] = true;
                ++restoredMgrs;
            }
        } else if (saved->managers[c].managerHadDrag) {
            anyInvalidated = true;
        }
        FreeSavedManagerRoute(&saved->managers[c]);
    }
    if ((anyEndNodeRejected || anySaveFaulted) && !anyRestored) {
        anyInvalidated = true;
    }

    if (anyInvalidated) {
        ResetRestoredManagers(thisPtr, restoredPerCat);
        restoredMgrs = 0;
        ClearWorldToolDragScratch(thisPtr);
    }
    const unsigned char dragActiveAfter = (unsigned char)(anyInvalidated ? 0 : saved->dragActive);
    SafeWritePod((void*)(thisPtr + TOOL_DRAG_ACTIVE_OFFSET), dragActiveAfter);

    if (saved->dragActive != 0 && (restoredMgrs > 0 || anyInvalidated || anyEndNodeRejected || anySaveFaulted) &&
        H && H->log) {
        Logf("republicmp  ROAD_SYNC: drag guard %s (restoredMgrs=%d, invalidated=%d, endNodeRejected=%d, dragActiveAfter=%u)",
             anyInvalidated ? "cancelled" : "restored",
             restoredMgrs,
             anyInvalidated ? 1 : 0,
             anyEndNodeRejected ? 1 : 0,
             (unsigned)dragActiveAfter);
    }
    saved->active = false;
}

static void PrimeReplayStartHoverNode(__int64 manager, const RoadSyncSegment& seg, bool wantStartAttached)
{
    if (wantStartAttached && *(long long*)((uintptr_t)g_exe + 0xA2E610) == 0) {
        __int64 fallbackStart = FindAttachedPortNode(manager, seg.startPort);
        if (!fallbackStart) fallbackStart = FindNetworkNodeAt(manager, seg.startNode);
        if (fallbackStart) {
            *(long long*)((uintptr_t)g_exe + 0xA2E610) = fallbackStart;
            *(long long*)((uintptr_t)g_exe + 0xA2E690) = fallbackStart;
            *(unsigned char*)((uintptr_t)g_exe + 0xA2E618) = 1;
            memcpy((void*)((uintptr_t)g_exe + 0xA2E61C), (const void*)(fallbackStart + NODE_POS_OFFSET), 12);
        }
    }
    if (seg.snapModeStart == 2) {
        *(unsigned char*)((uintptr_t)g_exe + 0xA2E628) = 1;
        float* snapPtA = (float*)((uintptr_t)g_exe + 0xA2E62C);
        snapPtA[0] = seg.startNode[0] - seg.snapOffsetStart[0];
        snapPtA[1] = seg.startNode[1] - seg.snapOffsetStart[1];
        snapPtA[2] = seg.startNode[2] - seg.snapOffsetStart[2];
    }
}

static void FinalizeReplayStartNode(__int64 manager, const RoadSyncSegment& seg, bool wantStartAttached)
{
    float start[3] = { seg.startNode[0], seg.startNode[1], seg.startNode[2] };
    float startDir[3] = {
        (seg.snapModeStart == 2) ? (seg.startNode[0] - seg.snapOffsetStart[0]) : 0.0f,
        (seg.snapModeStart == 2) ? (seg.startNode[1] - seg.snapOffsetStart[1]) : 0.0f,
        (seg.snapModeStart == 2) ? (seg.startNode[2] - seg.snapOffsetStart[2]) : 0.0f
    };
    if (wantStartAttached) {
        unsigned __int64 existingStartHover = *(unsigned __int64*)((uintptr_t)g_exe + 0xA2E610);
        // fc040's fuzzy=1 scan (0x5226F0) ignores Y completely; avoid it when an explicit
        // hover/port node was resolved or for power lines (underground type=20 vs overhead poles).
        char fuzzyStart = (seg.snapModeStart == 2 || existingStartHover != 0 || IsPowerLine(seg.category)) ? 0 : 1;
        ((Fc040Fn)((uintptr_t)g_exe + FC040_RVA))(manager, start, 0, fuzzyStart,
            Fc040Param5ForCategory(seg.category, seg.typeId), existingStartHover, startDir);
    } else {
        ((Fc040Fn)((uintptr_t)g_exe + FC040_RVA))(manager, start, 0, 0,
            Fc040Param5ForCategory(seg.category, seg.typeId), 0, startDir);
    }
    if (wantStartAttached && *(unsigned char*)(manager + MGR_START_ATTACHED_OFFSET) == 0) {
        __int64 existingStart = FindAttachedPortNode(manager, seg.startPort);
        if (!existingStart) existingStart = FindNetworkNodeAt(manager, seg.startNode);
        if (existingStart) {
            *(__int64*)(manager + MGR_START_NODE_OFFSET) = existingStart;
            *(unsigned char*)(manager + MGR_START_ATTACHED_OFFSET) = 1;
        }
    } else if (!wantStartAttached && *(unsigned char*)(manager + MGR_START_ATTACHED_OFFSET) != 0) {
        // fc040's non-fuzzy exact X/Z check (0x52275F) also ignores Y; detach if the sender
        // created a fresh node (e.g. underground type=20 below an existing overhead node).
        DetachDragNode(manager, MGR_START_NODE_OFFSET, MGR_START_ATTACHED_OFFSET, seg.startNode);
    }
    EnsureDragNode(manager, MGR_START_NODE_OFFSET);
    EnsureDragNode(manager, MGR_END_NODE_OFFSET);
    *(unsigned char*)(manager + 0x74A) = 0;
    *(unsigned char*)(manager + 0x74B) = 0;
    *(long long*)(manager + MGR_HOVER_SEGMENT_COPY_OFFSET) = 0;
    if (*(unsigned char*)(manager + MGR_START_ATTACHED_OFFSET) == 0)
        SetNodePos(*(__int64*)(manager + MGR_START_NODE_OFFSET), seg.startNode);
    else if (IsPowerLine(seg.category))
        CheckAttachedPowerNode(*(__int64*)(manager + MGR_START_NODE_OFFSET), seg.startNode, "start");
    *(float*)(manager + MGR_RELAX_TIMER_OFFSET) = 2.0f;
}

static void FinalizeReplayEndNodeAfterFcaf0(__int64 manager, const RoadSyncSegment& seg, __int64 endHoverNode)
{
    if (*(unsigned char*)(manager + MGR_START_ATTACHED_OFFSET) == 0 && *(__int64*)(manager + MGR_START_NODE_OFFSET))
        SetNodePos(*(__int64*)(manager + MGR_START_NODE_OFFSET), seg.startNode);
    __int64 existingEnd = 0;
    if (*(__int64*)(manager + MGR_END_NODE_OFFSET)) {
        const bool wantEndAttached = ((seg.snapFlags & 0x02) != 0) || (endHoverNode != 0) || (seg.endPort.valid != 0);
        if (wantEndAttached) {
            existingEnd = endHoverNode ? endHoverNode : FindAttachedPortNode(manager, seg.endPort);
            if (!existingEnd) existingEnd = FindNetworkNodeAt(manager, seg.endNode);
        }
        if (existingEnd) {
            SetNodePos(*(__int64*)(manager + MGR_END_NODE_OFFSET), (const float*)(existingEnd + NODE_POS_OFFSET));
            *(__int64*)(manager + 0x740) = existingEnd;
            *(unsigned char*)(manager + MGR_END_ATTACHED_OFFSET) = 1;
        } else {
            SetNodePos(*(__int64*)(manager + MGR_END_NODE_OFFSET), seg.endNode);
            *(__int64*)(manager + 0x740) = 0;
            *(unsigned char*)(manager + MGR_END_ATTACHED_OFFSET) = 0;
        }
    }
    if (IsPowerLine(seg.category) && !existingEnd && *(unsigned char*)(manager + MGR_END_ATTACHED_OFFSET) != 0)
        CheckAttachedPowerNode(*(__int64*)(manager + MGR_END_NODE_OFFSET), seg.endNode, "end");
    if (IsPowerLine(seg.category)) {
        const char* endDesc = endHoverNode ? "on an existing node (hovered)"
                            : existingEnd  ? "on an existing port/node"
                                           : "free";
        Logf("republicmp  ROAD_SYNC:   power line end: %s", endDesc);
    }
}

static bool ApplySegmentImplInner(const RoadSyncSegment& seg, bool* outEngineAccepted)
{
    *outEngineAccepted = false;
    g_lastApplyThrew = false;

    const RoadSyncCategoryInfo* info = RoadSync_GetCategoryInfo(seg.category);
    if (!info || !info->enabled || seg.pointCount < 0 || seg.pointCount > ROAD_SYNC_MAX_POINTS) {
        Logf("republicmp  ROAD_SYNC: refusing segment category=%d points=%d", seg.category, seg.pointCount);
        return false;
    }

    __int64 thisPtr = GetWorldThisPtr();
    unsigned char* lmbHeld = (unsigned char*)((uintptr_t)g_exe + LMB_HELD_RVA);
    unsigned char* lmbJustPressed = (unsigned char*)((uintptr_t)g_exe + LMB_JUST_PRESSED_RVA);
    int* presetCurveMode = (int*)((uintptr_t)g_exe + PRESET_CURVE_MODE_RVA);
    ToolWrapperFn wrapper = (ToolWrapperFn)((uintptr_t)g_exe + g_categoryWrapperRva[seg.category]);

    __int64 manager = 0;
    __try {
        manager = *(__int64*)(thisPtr + info->managerOffset);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    if (!manager) {
        Logf("republicmp  ROAD_SYNC: %s manager is null", info->name);
        return false;
    }
    if (!Determinism_IsActive() && ToolWrapperGuardBusy(thisPtr)) {
        Logf("republicmp  ROAD_SYNC: tool wrapper guard set, not applying");
        return false;
    }

    bool saved = false;
    unsigned char savedSnapModeA = 0, savedSnapModeB = 0;
    long long savedSnapTarget = 0;
    float savedContinuingY = 0.0f, savedCurve = 0.0f, savedRelax = 0.0f;
    float savedCursor[3] = { 0.0f, 0.0f, 0.0f };
    unsigned char savedDragScratch[WORLD_DRAG_SCRATCH_BYTES] = {};
    int savedPresetCurveMode = -1;
    int savedMgrType = 0, savedMgrVariant = 0, savedMgrFlag5c4 = 0;
    bool threw = false;
    SavedManagerDragState savedDrag = {};
    RoadReplayInputGuard inputGuard = {};

    __try {
        __try {
            Logf("republicmp  ROAD_SYNC: applying %s type=%d variant=%d points=%d start=(%.2f,%.2f,%.2f) end=(%.2f,%.2f,%.2f)",
                 info->name, seg.typeId, seg.variant, seg.pointCount,
                 seg.startNode[0], seg.startNode[1], seg.startNode[2],
                 seg.endNode[0], seg.endNode[1], seg.endNode[2]);

            // Save and neutralise the local player's input/camera ray state before clearing hover globals.
            ApplyRoadReplayInputGuard((uintptr_t)g_exe, thisPtr, seg.startNode, &inputGuard);
            savedSnapTarget = *(long long*)(thisPtr + SNAP_TARGET_PTR_OFFSET);
            savedSnapModeA = *(unsigned char*)(thisPtr + SNAP_MODE_A_OFFSET);
            savedSnapModeB = *(unsigned char*)(thisPtr + SNAP_MODE_B_OFFSET);
            memcpy(savedDragScratch, (const void*)(thisPtr + WORLD_DRAG_START_POS_OFFSET), sizeof(savedDragScratch));
            HoverGlobals_Clear();
            savedContinuingY = *(float*)(thisPtr + CONTINUING_Y_OFFSET_OFFSET);
            savedCursor[0] = *(float*)(thisPtr + CURSOR_X_OFFSET);
            savedCursor[1] = *(float*)(thisPtr + CURSOR_Y_OFFSET);
            savedCursor[2] = *(float*)(thisPtr + CURSOR_Z_OFFSET);
            savedCurve = *(float*)(manager + MGR_CURVE_OFFSET);
            savedRelax = *(float*)(manager + MGR_RELAX_TIMER_OFFSET);
            savedMgrType = *(int*)(manager + MGR_TYPE_OFFSET);
            savedMgrVariant = *(int*)(manager + MGR_VARIANT_OFFSET);
            savedMgrFlag5c4 = *(int*)(manager + MGR_FLAG_5C4_OFFSET);
            savedPresetCurveMode = *presetCurveMode;
            saved = true;
            SaveManagerDragState(thisPtr, manager, &savedDrag, info->name);
            ResetManagerDragState(manager);
            *(unsigned char*)(thisPtr + TOOL_DRAG_ACTIVE_OFFSET) = 0;

            ClearWorldToolDragScratch(thisPtr);
            *presetCurveMode = -1;
            *(float*)(manager + MGR_CURVE_OFFSET) = seg.curveValue;
            *(int*)(manager + MGR_TYPE_OFFSET) = seg.typeId;
            *(int*)(manager + MGR_VARIANT_OFFSET) = seg.variant;

            // Drag start: the wrapper sets up its drag state and calls fc040;
            // fc040 is then re-run with fuzzy node matching so the start
            // attaches to the node already at this position. A footpath takes
            // its start's road link from the hover globals there; own-network
            // hover links (rail switches, mid-segment T-junctions) are also set.
            if (seg.category == ROAD_SYNC_CATEGORY_PEDESTRIAN) SetRoadHover(seg.startLink, "start", seg.startNode);
            SetOwnHover(manager, seg.startOwnLink, "start", seg.startNode);
            SetHoveredPort(seg.startPort, "start");
            bool wantStartAttached = ((seg.snapFlags & 0x01) != 0) || (seg.startPort.valid != 0);
            PrimeReplayStartHoverNode(manager, seg, wantStartAttached);
            *(float*)(thisPtr + CURSOR_X_OFFSET) = seg.startNode[0];
            *(float*)(thisPtr + CURSOR_Y_OFFSET) = seg.startNode[1];
            *(float*)(thisPtr + CURSOR_Z_OFFSET) = seg.startNode[2];
            *lmbHeld = 0;
            *lmbJustPressed = 1;
            wrapper(thisPtr, seg.typeId, (unsigned int)seg.variant);
            *lmbJustPressed = 0;
            EnsureDragNode(manager, MGR_START_NODE_OFFSET);
            EnsureDragNode(manager, MGR_END_NODE_OFFSET);
            FinalizeReplayStartNode(manager, seg, wantStartAttached);

            // One drag tick with the sender's route as param_8: the engine
            // copies it into its route buffer instead of routing itself, and
            // matches the end node against existing nodes within +-1m.
            HoverGlobals_Clear();
            SetHoveredPort(seg.endPort, "end");
            if (seg.category == ROAD_SYNC_CATEGORY_PEDESTRIAN) {
                SetRoadHover(seg.endLink, "end", seg.endNode);
            }
            SetOwnHover(manager, seg.endOwnLink, "end", seg.endNode);
            if (seg.snapModeEnd == 2) {
                *(unsigned char*)((uintptr_t)g_exe + 0xA2E628) = 1;
                float* snapPt = (float*)((uintptr_t)g_exe + 0xA2E62C);
                snapPt[0] = seg.endNode[0] - seg.snapOffsetEnd[0];
                snapPt[1] = seg.endNode[1] - seg.snapOffsetEnd[1];
                snapPt[2] = seg.endNode[2] - seg.snapOffsetEnd[2];
            }
            // Power lines: the tick then lifts the end by the pole height
            // (manager+0x24, 0x4FF3D4) unless a node or an edge is hovered -
            // even when the end matched a node. The sender pointed at the
            // node it ends on, so the replay hovers that node too; without it
            // the end hung 20m above the node, a separate node, and the line
            // carried no power on that PC (#22) and was missed by the
            // sender's demolition (#23).
            __int64 endHoverNode = 0;
            if (IsPowerLine(seg.category) && (seg.snapFlags & 0x02) != 0 && !seg.endPort.valid) {
                endHoverNode = FindNetworkNodeAt(manager, seg.endNode);
                if (endHoverNode) *(long long*)((uintptr_t)g_exe + HOVER_NODE_RVA) = endHoverNode;
            }
            RawVectorHeader route = { seg.points, seg.points + seg.pointCount, seg.points + seg.pointCount };
            if (endHoverNode) {
                *(unsigned char*)((uintptr_t)g_exe + 0xA2E618) = 1;
                memcpy((void*)((uintptr_t)g_exe + 0xA2E61C), (const void*)(endHoverNode + NODE_POS_OFFSET), 12);
            }
            float end[3] = { seg.endNode[0], seg.endNode[1], seg.endNode[2] };
            UpdateRoadReplayInputRay((uintptr_t)g_exe, thisPtr, seg.endNode);
            *(float*)(thisPtr + CURSOR_X_OFFSET) = seg.endNode[0];
            *(float*)(thisPtr + CURSOR_Y_OFFSET) = seg.endNode[1];
            *(float*)(thisPtr + CURSOR_Z_OFFSET) = seg.endNode[2];
            EnsureDragNode(manager, MGR_START_NODE_OFFSET);
            EnsureDragNode(manager, MGR_END_NODE_OFFSET);
            *lmbHeld = 1;
            ((Fcaf0Fn)((uintptr_t)g_exe + FCAF0_RVA))(manager, end, seg.typeId, (unsigned int)seg.variant,
                                                      0, 0, 0, (__int64)&route, 0, 0);
            // Explicitly assign seg.points (route) to manager+0x408 after fcaf0 in case fcaf0
            // took an early exit on its internal Bézier curve [rbp+0x170] or mutated +0x410.
            SafeCallVecAssign((__int64*)(manager + MGR_ROUTE_BEGIN_OFFSET), &route);
            EnsureDragNode(manager, MGR_START_NODE_OFFSET);
            EnsureDragNode(manager, MGR_END_NODE_OFFSET);

            FinalizeReplayEndNodeAfterFcaf0(manager, seg, endHoverNode);

            // Restore snap modes, offsets, +0x5CB/+0x5CC, and terrain auto-level flag (+0x312)
            // for RoadCommit (0x518A80).
            *(unsigned char*)(manager + 0x74A) = seg.snapModeStart;
            memcpy((void*)(manager + 0x74C), seg.snapOffsetStart, 12);
            *(unsigned char*)(manager + 0x5CB) = (seg.snapFlags & 0x04) ? 1 : 0;
            *(unsigned char*)(manager + 0x74B) = seg.snapModeEnd;
            memcpy((void*)(manager + 0x758), seg.snapOffsetEnd, 12);
            *(unsigned char*)(manager + 0x5CC) = (seg.snapFlags & 0x08) ? 1 : 0;
            *(unsigned char*)(manager + 0x312) = seg.needsTerrainLevel;

            // Ensure hover globals are still set for RoadCommit (0x518A80)
            SetHoveredPort(seg.endPort, "end");
            if (seg.category == ROAD_SYNC_CATEGORY_PEDESTRIAN) SetRoadHover(seg.endLink, "end", seg.endNode);
            SetOwnHover(manager, seg.endOwnLink, "end", seg.endNode);
            if (endHoverNode) *(long long*)((uintptr_t)g_exe + HOVER_NODE_RVA) = endHoverNode;

            // Force valid state so a false-positive obstacle/slope check on fcaf0's internal
            // curve [rbp+0x170] never drops a segment that the sender already validated.
            if (endHoverNode) {
                *(unsigned char*)((uintptr_t)g_exe + 0xA2E618) = 1;
                memcpy((void*)((uintptr_t)g_exe + 0xA2E61C), (const void*)(endHoverNode + NODE_POS_OFFSET), 12);
            }
            ClearManagerUpgradeDemolishState(manager);
            *(unsigned char*)(manager + MGR_VALID_OFFSET) = 1;
            *(int*)(manager + MGR_ERROR_CATEGORY_OFFSET) = -1;
            *(unsigned int*)(manager + MGR_ERROR_SUBCODE_OFFSET) = 0;

            unsigned char valid = *(unsigned char*)(manager + MGR_VALID_OFFSET);
            int errCategory = *(int*)(manager + MGR_ERROR_CATEGORY_OFFSET);
            unsigned int errSubcode = *(unsigned int*)(manager + MGR_ERROR_SUBCODE_OFFSET);
            Logf("republicmp  ROAD_SYNC:   attach start=%d end=%d snap=%d/%d terrLvl=%d valid=%d errCategory=%d errSubcode=0x%x",
                 (int)*(unsigned char*)(manager + MGR_START_ATTACHED_OFFSET),
                 (int)*(unsigned char*)(manager + MGR_END_ATTACHED_OFFSET),
                 (int)*(unsigned char*)(manager + 0x74A),
                 (int)*(unsigned char*)(manager + 0x74B),
                 (int)*(unsigned char*)(manager + 0x312),
                 (int)valid, errCategory, errSubcode);
            *outEngineAccepted = (valid == 1) && (errCategory == -1);

            // Release: the wrapper commits and ends its drag.
            *lmbHeld = 0;
            wrapper(thisPtr, seg.typeId, (unsigned int)seg.variant);
            if (*(char*)(thisPtr + TOOL_DRAG_ACTIVE_OFFSET) != 0)
                Logf("republicmp  ROAD_SYNC:   WARNING drag still active after release");
            *(unsigned char*)(thisPtr + TOOL_DRAG_ACTIVE_OFFSET) = 0;
            ResetManagerDragState(manager);
            if (endHoverNode) *(long long*)((uintptr_t)g_exe + HOVER_NODE_RVA) = 0;
        } __finally {
            if (saved) {
                *(long long*)(thisPtr + SNAP_TARGET_PTR_OFFSET) = savedSnapTarget;
                *(unsigned char*)(thisPtr + SNAP_MODE_A_OFFSET) = savedSnapModeA;
                *(unsigned char*)(thisPtr + SNAP_MODE_B_OFFSET) = savedSnapModeB;
                memcpy((void*)(thisPtr + WORLD_DRAG_START_POS_OFFSET), savedDragScratch, sizeof(savedDragScratch));
                *(float*)(thisPtr + CONTINUING_Y_OFFSET_OFFSET) = savedContinuingY;
                *(float*)(thisPtr + CURSOR_X_OFFSET) = savedCursor[0];
                *(float*)(thisPtr + CURSOR_Y_OFFSET) = savedCursor[1];
                *(float*)(thisPtr + CURSOR_Z_OFFSET) = savedCursor[2];
                *presetCurveMode = savedPresetCurveMode;
                *(float*)(manager + MGR_CURVE_OFFSET) = savedCurve;
                *(float*)(manager + MGR_RELAX_TIMER_OFFSET) = savedRelax;
                *(int*)(manager + MGR_TYPE_OFFSET) = savedMgrType;
                *(int*)(manager + MGR_VARIANT_OFFSET) = savedMgrVariant;
                *(int*)(manager + MGR_FLAG_5C4_OFFSET) = savedMgrFlag5c4;
                RestoreManagerDragState(thisPtr, manager, &savedDrag);
            } else {
                FreeSavedManagerRoute(&savedDrag);
            }
            RestoreRoadReplayInputGuard((uintptr_t)g_exe, thisPtr, &inputGuard);
            *(unsigned char*)((uintptr_t)g_exe + 0xA2E628) = 0;
            ClearHoveredPort();
            HoverGlobals_Clear();
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        threw = true;
    }

    g_lastApplyThrew = threw;
    if (threw) {
        Logf("republicmp  ROAD_SYNC: <exception applying segment>");
        *outEngineAccepted = false;
        // The release never reached the wrapper's own end of the drag
        // (0x3D6A3F: thisPtr+0xd2ac = 0). Left set, the per-frame tool code
        // (FUN_14030d1a0) keeps working on the half-built drag and crashes
        // the game a frame later (0x310E58). End it the way the wrapper and
        // the demolish replay do.
        __try {
            *(unsigned char*)(thisPtr + TOOL_DRAG_ACTIVE_OFFSET) = 0;
            ResetManagerDragState(manager);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Logf("republicmp  ROAD_SYNC: resetting the tool after the exception threw too");
        }
        HoverGlobals_Clear();
        return false;
    }
    Logf("republicmp  ROAD_SYNC:   apply done - %s", *outEngineAccepted ? "engine ACCEPTED" : "engine REJECTED");
    return true;
}

static bool ApplySegment(const RoadSyncSegment& seg, bool* outEngineAccepted)
{
    InterlockedIncrement(&g_applyingSegment);
    // In legacy non-lockstep mode, the sender's terrain deformation arrives over
    // terrain sync; in Lockstep, the commit was intercepted before running locally,
    // so both PCs must execute the commit's own terrain deformation identically.
    bool foreignReplay = !Determinism_IsActive();
    if (foreignReplay) TerrainSync_BeginForeignReplay();
    bool result = ApplySegmentImpl(seg, outEngineAccepted);
    if (!foreignReplay && result) BuildSync_DrainPendingLevellingQueue(GetWorldThisPtr());
    if (foreignReplay) TerrainSync_EndForeignReplay();
    InterlockedDecrement(&g_applyingSegment);
    return result;
}

// ---------------------------------------------------------------------------
// Upgrade replay
// ---------------------------------------------------------------------------

// Local segment matching the piece by node positions and point count, in
// either orientation, selecting the closest 3D match (prefers <1m Y, falls back <2m Y).
// Caller wraps in __try.
static __int64 FindLocalSegmentPass(__int64 manager, const RoadSyncUpgradePiece& piece, float maxY, bool* outReversed)
{
    __int64* it = *(__int64**)(manager + MGR_SEGMENTS_BEGIN_OFFSET);
    __int64* end = *(__int64**)(manager + MGR_SEGMENTS_END_OFFSET);
    __int64 bestSeg = 0;
    bool bestRev = false;
    float bestErr2 = 0.0f;
    for (; it && it < end; ++it) {
        __int64 seg = *it;
        if (!seg) continue;
        long long count = (*(__int64*)(seg + SEG_POINTS_END_OFFSET) - *(__int64*)(seg + SEG_POINTS_BEGIN_OFFSET)) / 0x18;
        if (count != piece.segPointCount) continue;
        __int64 n0 = *(__int64*)(seg + SEG_NODE0_OFFSET);
        __int64 n1 = *(__int64*)(seg + SEG_NODE1_OFFSET);
        if (!n0 || !n1) continue;
        const float* p0 = (const float*)(n0 + NODE_POS_OFFSET);
        const float* p1 = (const float*)(n1 + NODE_POS_OFFSET);
        float e0 = 0.0f, e1 = 0.0f;
        if (CoordMatchDist2(p0, piece.segStart, 0.5f, maxY, &e0) &&
            CoordMatchDist2(p1, piece.segEnd, 0.5f, maxY, &e1)) {
            const float sum = e0 + e1;
            if (!bestSeg || sum < bestErr2) {
                bestSeg = seg; bestRev = false; bestErr2 = sum;
            }
        }
        if (CoordMatchDist2(p0, piece.segEnd, 0.5f, maxY, &e0) &&
            CoordMatchDist2(p1, piece.segStart, 0.5f, maxY, &e1)) {
            const float sum = e0 + e1;
            if (!bestSeg || sum < bestErr2) {
                bestSeg = seg; bestRev = true; bestErr2 = sum;
            }
        }
    }
    if (bestSeg) *outReversed = bestRev;
    return bestSeg;
}

static __int64 FindLocalSegment(__int64 manager, const RoadSyncUpgradePiece& piece, bool* outReversed)
{
    __int64 seg = FindLocalSegmentPass(manager, piece, 1.0f, outReversed);
    return seg ? seg : FindLocalSegmentPass(manager, piece, 2.0f, outReversed);
}

static bool NodeHasPedestrianAttachment(__int64 pedMgr, __int64 node)
{
    if (!pedMgr || !node) return false;
    __try {
        __int64* it = *(__int64**)(pedMgr + MGR_SEGMENTS_BEGIN_OFFSET);
        __int64* end = *(__int64**)(pedMgr + MGR_SEGMENTS_END_OFFSET);
        const float* np = (const float*)(node + NODE_POS_OFFSET);
        for (; it && it < end; ++it) {
            __int64 seg = *it;
            if (!seg) continue;
            __int64 pn0 = *(__int64*)(seg + SEG_NODE0_OFFSET);
            __int64 pn1 = *(__int64*)(seg + SEG_NODE1_OFFSET);
            if (pn0 == node || pn1 == node) return true;
            if (pn0 && np && NodeNear(pn0, np)) return true;
            if (pn1 && np && NodeNear(pn1, np)) return true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}

static __int64 ResolvePedestrianAnchorNode(__int64 pedMgr, __int64 seg, int rs, int re, int totalPoints)
{
    __int64 n0 = 0, n1 = 0;
    __try {
        n0 = *(__int64*)(seg + SEG_NODE0_OFFSET);
        n1 = *(__int64*)(seg + SEG_NODE1_OFFSET);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    if (!pedMgr) return n0;
    bool has0 = NodeHasPedestrianAttachment(pedMgr, n0);
    bool has1 = NodeHasPedestrianAttachment(pedMgr, n1);
    if (has1 && !has0) return n1;
    if (has0 && !has1) return n0;
    if (has1 && has0) {
        if (rs >= 0 && re >= totalPoints) return n1;
        return n0;
    }
    return n0 ? n0 : n1;
}

// Re-types one segment range: resets the manager with fc040, fills in the
// fields the engine's own re-type drag leaves behind (fcaf0 lines 1864-1907)
// and runs the commit, which takes its upgrade branch.
static bool ApplyUpgradePieceInner(int category, const RoadSyncUpgradeMsg& msg, const RoadSyncUpgradePiece& piece);

static bool ApplyUpgradePiece(int category, const RoadSyncUpgradeMsg& msg, const RoadSyncUpgradePiece& piece)
{
    ScopeBox box = {};
    BoxAdd(box, piece.segStart);
    BoxAdd(box, piece.segEnd);
    bool scoped = BeginScope(box, SCOPE_ROAD_MARGIN * 2);
    bool ok = false;
    {
        ScopedRoadPickModesGuard pickGuard(GetWorldThisPtr(), msg.mode.hasPickModes != 0u, msg.mode.pickModes);
        ok = ApplyUpgradePieceInner(category, msg, piece);
    }
    if (scoped) ViewListScope_End();
    return ok;
}

static void ResolveUpgradeTarget(int pieceOldType, int pieceOldVariant,
                                 int msgNewType, int msgNewVariant,
                                 int segType, int segVariant, int dirFlag,
                                 int* outType394, int* outVar398)
{
    if (pieceOldType >= 0) {
        *outType394 = pieceOldType;
        *outVar398 = pieceOldVariant;
    } else if (msgNewType >= 0 && dirFlag >= 0 && segType >= 0) {
        // Direction toggles (One-Way/Two-Way) preserve the segment's surface type instead of
        // overwriting it with msg.newType when piece.oldType was omitted.
        *outType394 = segType;
        *outVar398 = segVariant;
    } else {
        *outType394 = msgNewType;
        *outVar398 = msgNewVariant;
    }
}

static bool ApplyUpgradePieceInner(int category, const RoadSyncUpgradeMsg& msg, const RoadSyncUpgradePiece& piece)
{
    const RoadSyncCategoryInfo* info = RoadSync_GetCategoryInfo(category);
    __try {
        __int64 thisPtr = GetWorldThisPtr();
        __int64 manager = *(__int64*)(thisPtr + info->managerOffset);
        if (!manager) return false;

        bool reversed = false;
        __int64 seg = FindLocalSegment(manager, piece, &reversed);
        if (!seg) {
            Logf("republicmp  ROAD_SYNC: upgrade: no local %s segment at start=(%.2f,%.2f,%.2f) end=(%.2f,%.2f,%.2f) points=%d",
                 info->name, piece.segStart[0], piece.segStart[1], piece.segStart[2],
                 piece.segEnd[0], piece.segEnd[1], piece.segEnd[2], piece.segPointCount);
            return false;
        }

        int count = piece.segPointCount;
        int rs = piece.rangeStart, re = piece.rangeEnd, dir = piece.flag39c;
        if (reversed) {
            int nrs = count - 1 - re, nre = count - 1 - rs;
            rs = nrs; re = nre;
            if (dir == 1) dir = 2; else if (dir == 2) dir = 1;
        }
        if (rs < -1 || re > count || rs >= re) {
            Logf("republicmp  ROAD_SYNC: upgrade: bad range (%d,%d) for %d points", rs, re, count);
            return false;
        }

        // Range ends: a node or an interior point of the segment.
        const RoadSyncPoint* pts = *(const RoadSyncPoint**)(seg + SEG_POINTS_BEGIN_OFFSET);
        const float* a = (rs < 0) ? (const float*)(*(__int64*)(seg + SEG_NODE0_OFFSET) + NODE_POS_OFFSET) : pts[rs].pos;
        const float* b = (re >= count) ? (const float*)(*(__int64*)(seg + SEG_NODE1_OFFSET) + NODE_POS_OFFSET) : pts[re].pos;
        float splitStart[3] = { a[0], a[1], a[2] };
        float splitEnd[3] = { b[0], b[1], b[2] };

        int type394 = -1;
        int var398 = 0;
        ResolveUpgradeTarget(piece.oldType, piece.oldVariant, msg.newType, msg.newVariant,
                             *(int*)(seg + SEG_TYPE_OFFSET), *(int*)(seg + SEG_VARIANT_OFFSET),
                             dir, &type394, &var398);
        if (type394 < 0) {
            Logf("republicmp  ROAD_SYNC: upgrade: refusing negative target type394=%d newType=%d", piece.oldType, msg.newType);
            return false;
        }

        float* cursor = (float*)(thisPtr + CURSOR_X_OFFSET);
        float savedCursor[3] = { cursor[0], cursor[1], cursor[2] };
        int savedMgrType = *(int*)(manager + MGR_TYPE_OFFSET);
        int savedMgrVariant = *(int*)(manager + MGR_VARIANT_OFFSET);
        int savedMgrFlag5c4 = *(int*)(manager + MGR_FLAG_5C4_OFFSET);
        RoadReplayInputGuard inputGuard = {};
        __int64 pedMgr = 0;
        bool ok = false;
        __try {
            ApplyRoadReplayInputGuard((uintptr_t)g_exe, thisPtr, splitEnd, &inputGuard);
            cursor[0] = splitEnd[0]; cursor[1] = splitEnd[1]; cursor[2] = splitEnd[2];
            HoverGlobals_Clear();
            ClearHoveredPort();
            ResetManagerDragState(manager);
            ClearManagerUpgradeDemolishState(manager);

            float noDirection[3] = { 0.0f, 0.0f, 0.0f };
            EnsureDragNode(manager, MGR_START_NODE_OFFSET);
            EnsureDragNode(manager, MGR_END_NODE_OFFSET);
            ((Fc040Fn)((uintptr_t)g_exe + FC040_RVA))(manager, splitStart, 0, 1,
                Fc040Param5ForCategory(category, msg.newType), 0, noDirection);
            EnsureDragNode(manager, MGR_START_NODE_OFFSET);
            EnsureDragNode(manager, MGR_END_NODE_OFFSET);
            memset((void*)(manager + 0x328), 0, 24);
            *(long long*)(manager + MGR_HOVER_SEGMENT_COPY_OFFSET) = 0;
            *(__int64*)(manager + MGR_UPG_NODE_OFFSET) = 0;
            *(__int64*)(manager + 0x740) = 0;
            *(unsigned char*)(manager + 0x74A) = 0;
            memset((void*)(manager + 0x74C), 0, 12);
            *(unsigned char*)(manager + MGR_END_ATTACHED_OFFSET) = 0;
            DetachDragNode(manager, MGR_START_NODE_OFFSET, MGR_START_ATTACHED_OFFSET, splitStart);
            SetNodePos(*(__int64*)(manager + MGR_START_NODE_OFFSET), splitStart);
            DetachDragNode(manager, MGR_END_NODE_OFFSET, MGR_END_ATTACHED_OFFSET, splitEnd);
            SetNodePos(*(__int64*)(manager + MGR_END_NODE_OFFSET), splitEnd);

            // Route buffer = the segment's own records strictly inside the range.
            int first = rs + 1, n = re - first;
            RawVectorHeader route = { pts + first, pts + first + (n > 0 ? n : 0), pts + first + (n > 0 ? n : 0) };
            SafeCallVecAssign((__int64*)(manager + MGR_ROUTE_BEGIN_OFFSET), &route);

            *(__int64*)(manager + MGR_UPG_SEGMENT_OFFSET) = seg;
            *(int*)(manager + MGR_UPG_RANGE_START_OFFSET) = rs;
            *(int*)(manager + MGR_UPG_RANGE_END_OFFSET) = re;
            *(unsigned char*)(manager + MGR_UPG_GATE_OFFSET) = 1;
            *(unsigned char*)(manager + MGR_UPG_MULTI_OFFSET) = 0;
            *(int*)(manager + MGR_UPG_OLD_TYPE_OFFSET) = type394;
            *(int*)(manager + MGR_UPG_OLD_VARIANT_OFFSET) = var398;
            *(int*)(manager + MGR_UPG_DIR_OFFSET) = dir;
            *(int*)(manager + MGR_TYPE_OFFSET) = msg.newType;
            *(int*)(manager + MGR_VARIANT_OFFSET) = msg.newVariant;
            *(int*)(manager + MGR_FLAG_5C4_OFFSET) = msg.flag5c4;

            if (category == ROAD_SYNC_CATEGORY_ROAD) {
                pedMgr = *(__int64*)(thisPtr + 0xFA08);
                __int64 anchorNode = ResolvePedestrianAnchorNode(pedMgr, seg, rs, re, count);
                *(long long*)(manager + MGR_ROAD_LINK_OFFSET) = seg;
                *(long long*)(manager + MGR_ROAD_LINK_EXTRA_OFFSET) = anchorNode;
                if (pedMgr) {
                    *(long long*)(pedMgr + MGR_ROAD_LINK_OFFSET) = seg;
                    *(long long*)(pedMgr + MGR_ROAD_LINK_EXTRA_OFFSET) = anchorNode;
                }
            }

            Logf("republicmp  ROAD_SYNC: %s %s%s range=(%d,%d)/%d type %d/%d -> %d/%d type394=%d dir=%d",
                 type394 == 0x65 ? "DEMOLISH" : "upgrade",
                 info->name, reversed ? " (reversed)" : "", rs, re, count,
                 *(int*)(seg + SEG_TYPE_OFFSET), *(int*)(seg + SEG_VARIANT_OFFSET), msg.newType, msg.newVariant,
                 type394, dir);

            RoadCommitFn commit = g_origRoadCommit ? g_origRoadCommit : (RoadCommitFn)((uintptr_t)g_exe + COMMIT_RVA);
            commit(manager, 0, 0, 0, 0, 0, 0);
            ok = true;
        } __finally {
            if (pedMgr) {
                *(long long*)(pedMgr + MGR_ROAD_LINK_OFFSET) = 0;
                *(long long*)(pedMgr + MGR_ROAD_LINK_EXTRA_OFFSET) = 0;
            }
            *(int*)(manager + MGR_TYPE_OFFSET) = savedMgrType;
            *(int*)(manager + MGR_VARIANT_OFFSET) = savedMgrVariant;
            *(int*)(manager + MGR_FLAG_5C4_OFFSET) = savedMgrFlag5c4;
            ResetManagerDragState(manager);
            HoverGlobals_Clear();
            RestoreRoadReplayInputGuard((uintptr_t)g_exe, thisPtr, &inputGuard);
            cursor[0] = savedCursor[0]; cursor[1] = savedCursor[1]; cursor[2] = savedCursor[2];
        }
        return ok;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Logf("republicmp  ROAD_SYNC: <exception applying upgrade piece>");
        return false;
    }
}

struct SavedUpgradeWorldGlobals {
    BuildMode savedMode;
    int savedPresetCurveMode;
    float savedCurve;
    float savedRelax;
    float savedContinuingY;
    long long savedSnapTarget;
    unsigned char savedSnapModeA;
    unsigned char savedSnapModeB;
    unsigned char savedDragScratch[WORLD_DRAG_SCRATCH_BYTES];
    bool hasManagerProps;
    bool hasWorldProps;
};

static void SaveAndIsolateUpgradeGlobals(__int64 thisPtr, __int64 manager, const BuildMode& targetMode,
                                         SavedUpgradeWorldGlobals* out)
{
    memset(out, 0, sizeof(*out));
    out->savedMode = BuildMode_Read();
    BuildMode_Write(targetMode);
    if (g_exe) {
        int* presetCurve = (int*)((uintptr_t)g_exe + PRESET_CURVE_MODE_RVA);
        out->savedPresetCurveMode = *presetCurve;
        *presetCurve = -1;
    }
    if (IsPointerLikeX64((uint64_t)thisPtr)) {
        out->savedSnapTarget = *(long long*)(thisPtr + SNAP_TARGET_PTR_OFFSET);
        out->savedSnapModeA = *(unsigned char*)(thisPtr + SNAP_MODE_A_OFFSET);
        out->savedSnapModeB = *(unsigned char*)(thisPtr + SNAP_MODE_B_OFFSET);
        out->savedContinuingY = *(float*)(thisPtr + CONTINUING_Y_OFFSET_OFFSET);
        memcpy(out->savedDragScratch, (const void*)(thisPtr + WORLD_DRAG_START_POS_OFFSET), sizeof(out->savedDragScratch));
        ClearWorldToolDragScratch(thisPtr);
        out->hasWorldProps = true;
    }
    if (IsPointerLikeX64((uint64_t)manager)) {
        out->savedCurve = *(float*)(manager + MGR_CURVE_OFFSET);
        out->savedRelax = *(float*)(manager + MGR_RELAX_TIMER_OFFSET);
        *(float*)(manager + MGR_CURVE_OFFSET) = 0.0f;
        *(float*)(manager + MGR_RELAX_TIMER_OFFSET) = 0.0f;
        out->hasManagerProps = true;
    }
}

static void RestoreUpgradeGlobals(__int64 thisPtr, __int64 manager, const SavedUpgradeWorldGlobals& in)
{
    if (in.hasManagerProps && IsPointerLikeX64((uint64_t)manager)) {
        *(float*)(manager + MGR_CURVE_OFFSET) = in.savedCurve;
        *(float*)(manager + MGR_RELAX_TIMER_OFFSET) = in.savedRelax;
    }
    if (in.hasWorldProps && IsPointerLikeX64((uint64_t)thisPtr)) {
        *(long long*)(thisPtr + SNAP_TARGET_PTR_OFFSET) = in.savedSnapTarget;
        *(unsigned char*)(thisPtr + SNAP_MODE_A_OFFSET) = in.savedSnapModeA;
        *(unsigned char*)(thisPtr + SNAP_MODE_B_OFFSET) = in.savedSnapModeB;
        *(float*)(thisPtr + CONTINUING_Y_OFFSET_OFFSET) = in.savedContinuingY;
        memcpy((void*)(thisPtr + WORLD_DRAG_START_POS_OFFSET), in.savedDragScratch, sizeof(in.savedDragScratch));
    }
    if (g_exe) *(int*)((uintptr_t)g_exe + PRESET_CURVE_MODE_RVA) = in.savedPresetCurveMode;
    BuildMode_Write(in.savedMode);
}

// Returns the number of pieces applied.
static int ApplyUpgrade(const RoadSyncUpgradeMsg& msg)
{
    const RoadSyncCategoryInfo* info = RoadSync_GetCategoryInfo(msg.category);
    if (!info || !info->enabled || msg.pieceCount < 1 || msg.pieceCount > ROAD_SYNC_MAX_UPGRADE_PIECES) {
        Logf("republicmp  ROAD_SYNC: refusing upgrade seq=%d category=%d pieces=%d", msg.seq, msg.category, msg.pieceCount);
        return 0;
    }
    __int64 thisPtr = GetWorldThisPtr();
    if (!Determinism_IsActive() && ToolWrapperGuardBusy(thisPtr)) return 0;

    HoverGlobals_Clear();
    ClearHoveredPort();
    InterlockedIncrement(&g_applyingSegment);
    bool foreignReplay = !Determinism_IsActive();
    if (foreignReplay) TerrainSync_BeginForeignReplay();
    int applied = 0;
    __int64 manager = 0;
    SavedManagerDragState savedDrag = {};
    SavedUpgradeWorldGlobals savedWorld = {};
    bool globalsSaved = false;
    __try {
        manager = *(__int64*)(thisPtr + info->managerOffset);
        if (manager) {
            if (*(unsigned char*)(thisPtr + TOOL_DRAG_ACTIVE_OFFSET) != 0)
                SaveManagerDragState(thisPtr, manager, &savedDrag, info->name);
            ResetManagerDragState(manager);
            ClearManagerUpgradeDemolishState(manager);
            *(unsigned char*)(thisPtr + TOOL_DRAG_ACTIVE_OFFSET) = 0;
        }
        SaveAndIsolateUpgradeGlobals(thisPtr, manager, msg.mode, &savedWorld);
        globalsSaved = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    for (int i = 0; i < msg.pieceCount; i++) {
        if (ApplyUpgradePiece(msg.category, msg, msg.pieces[i])) applied++;
    }
    __try {
        if (globalsSaved) RestoreUpgradeGlobals(thisPtr, manager, savedWorld);
        RestoreManagerDragState(thisPtr, manager, &savedDrag);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    if (foreignReplay) TerrainSync_EndForeignReplay();
    InterlockedDecrement(&g_applyingSegment);
    return applied;
}

// ---------------------------------------------------------------------------
// Demolition (terrain_demolish tool)
// ---------------------------------------------------------------------------

// Where `pos` lies on segment `seg`: -1 = its start node, count = its end
// node, an interior point index, or -2 if it is none of them. Picks the best
// 3D match (prefers <0.5m Y, falls back <2.0m Y for brush/terrain Y drift).
static int IndexOnSegmentPass(__int64 seg, const float pos[3], float maxY, float* outErr2)
{
    const RoadSyncPoint* pts = *(const RoadSyncPoint**)(seg + SEG_POINTS_BEGIN_OFFSET);
    const RoadSyncPoint* end = *(const RoadSyncPoint**)(seg + SEG_POINTS_END_OFFSET);
    int count = (pts && end > pts) ? (int)(end - pts) : 0;
    __int64 n0 = *(__int64*)(seg + SEG_NODE0_OFFSET);
    __int64 n1 = *(__int64*)(seg + SEG_NODE1_OFFSET);
    int bestIdx = -2;
    float bestErr2 = 0.0f;
    float d2 = 0.0f;
    if (n0 && CoordMatchDist2((const float*)(n0 + NODE_POS_OFFSET), pos, 0.5f, maxY, &d2)) {
        bestIdx = -1; bestErr2 = d2;
    }
    if (n1 && CoordMatchDist2((const float*)(n1 + NODE_POS_OFFSET), pos, 0.5f, maxY, &d2)) {
        if (bestIdx == -2 || d2 < bestErr2) { bestIdx = count; bestErr2 = d2; }
    }
    for (int i = 0; i < count; i++) {
        if (CoordMatchDist2(pts[i].pos, pos, 0.05f, maxY, &d2)) {
            if (bestIdx == -2 || d2 < bestErr2) { bestIdx = i; bestErr2 = d2; }
        }
    }
    if (bestIdx != -2 && outErr2) *outErr2 = bestErr2;
    return bestIdx;
}

static int IndexOnSegment(__int64 seg, const float pos[3], float* outErr2 = nullptr)
{
    int idx = IndexOnSegmentPass(seg, pos, 0.5f, outErr2);
    if (idx != -2) return idx;
    return IndexOnSegmentPass(seg, pos, 2.0f, outErr2);
}

// Segment of the manager that has both `a` and `b` on it (nodes or interior points),
// selecting the closest 3D match across stacked segments, or 0.
static __int64 FindSegmentWithRange(__int64 manager, const float a[3], const float b[3])
{
    __int64* it = *(__int64**)(manager + MGR_SEGMENTS_BEGIN_OFFSET);
    __int64* end = *(__int64**)(manager + MGR_SEGMENTS_END_OFFSET);
    __int64 bestSeg = 0;
    float bestErr2 = 0.0f;
    for (; it && it < end; ++it) {
        __int64 seg = *it;
        if (!seg || !*(__int64*)(seg + SEG_NODE0_OFFSET) || !*(__int64*)(seg + SEG_NODE1_OFFSET)) continue;
        float ea = 0.0f, eb = 0.0f;
        int ia = IndexOnSegment(seg, a, &ea);
        if (ia == -2) continue;
        int ib = IndexOnSegment(seg, b, &eb);
        if (ib == -2 || ib == ia) continue;
        const float sum = ea + eb;
        if (!bestSeg || sum < bestErr2) {
            bestSeg = seg;
            bestErr2 = sum;
        }
    }
    return bestSeg;
}

// A pick that reached a segment end may hold that segment's own node as the
// drag's start/end node (+0x748/+0x749 set, the node in the network's list).
// Moving it to a cut point dragged the rest of the line along: a whole-segment
// pick cut down to the sender's middle piece moved the segment's first node
// (at a switch's port) onto the cut, and the next demolitions removed the
// wrong pieces - a couple of spans stayed on the receiver (#23). Before the
// node moves, put a fresh copy in its place, as the drag tick itself does
// (0x4FE448..0x4FE48A).
static void DetachDragNode(__int64 manager, int nodeOffset, int attachedOffset, const float target[3])
{
    __int64 node = *(__int64*)(manager + nodeOffset);
    if (!node) return;
    const float* p = (const float*)(node + NODE_POS_OFFSET);
    if (p[0] == target[0] && p[1] == target[1] && p[2] == target[2]) return; // stays where it is
    if (!*(unsigned char*)(manager + attachedOffset) && !InPointerList(manager + NET_NODES_OFFSET, node)) return;
    __int64 fresh = AllocFreshDragNode();
    if (!fresh) return;
    memcpy((void*)(fresh + NODE_POS_OFFSET), p, 12);
    *(__int64*)(manager + nodeOffset) = fresh;
    *(unsigned char*)(manager + attachedOffset) = 0;
    Logf("republicmp  ROAD_SYNC:   the cut's %s held the segment's own node at (%.2f,%.2f,%.2f) - a fresh node takes its place",
         nodeOffset == MGR_START_NODE_OFFSET ? "start" : "end", p[0], p[1], p[2]);
}

// After fcaf0 armed a demolish on segment +0x380: if its range is not the
// sender's, cut the sender's range instead - indices, the route buffer of
// the points strictly inside, and the two end nodes on the range ends (the
// same state the upgrade replay builds). If the range is on another segment
// of the same type, that segment is cut instead. Returns false if the
// sender's range was not found (nothing is changed then).
static bool AdoptSenderRange(__int64 manager, const RoadSyncDemolishMsg& m, int* engineRs, int* engineRe,
                             int* rsOut, int* reOut)
{
    __int64 seg = *(__int64*)(manager + MGR_UPG_SEGMENT_OFFSET);
    *engineRs = *(int*)(manager + MGR_UPG_RANGE_START_OFFSET);
    *engineRe = *(int*)(manager + MGR_UPG_RANGE_END_OFFSET);
    *rsOut = *engineRs;
    *reOut = *engineRe;
    if (!seg || !m.hasRange || *(unsigned char*)(manager + MGR_UPG_MULTI_OFFSET) != 0) return false;

    int a = IndexOnSegment(seg, m.rangeA);
    int b = IndexOnSegment(seg, m.rangeB);
    bool switched = false;
    if (a == -2 || b == -2 || a == b) {
        // The engine picked another segment (e.g. the first one of a hovered
        // junction node): switch to the sender's matching segment regardless of type/variant.
        __int64 other = FindSegmentWithRange(manager, m.rangeA, m.rangeB);
        if (!other)
            return false;
        seg = other;
        a = IndexOnSegment(seg, m.rangeA);
        b = IndexOnSegment(seg, m.rangeB);
        switched = true; // written to +0x380 only once the range is accepted
    }
    int rs = a < b ? a : b, re = a < b ? b : a;
    const RoadSyncPoint* pts = *(const RoadSyncPoint**)(seg + SEG_POINTS_BEGIN_OFFSET);
    int count = (int)(*(const RoadSyncPoint**)(seg + SEG_POINTS_END_OFFSET) - pts);
    // A cut at the first/last interior point, or a 1-span cut touching an end
    // node ((count-1, count) or (-1, 0)), or a <2-span interior cut, leaves a
    // sub-segment with zero interior points (+0x08 == NULL), which faults at
    // SOVIET64+0x2F5AE2 / +0x526605 for every non-powerline network. Power-line
    // spans (kind 8..9) carry zero interior points by design and are exempt.
    if (!IsPowerLine(m.category)) {
        if (rs == 0) rs = -1;
        if (re == count - 1) re = count;
        if (count > 0 && rs == count - 1 && re == count) {
            rs = (count > 2) ? (count - 2) : -1;
        }
        if (count > 0 && rs == -1 && re == 0) {
            re = (count > 2) ? 1 : count;
        }
        if (rs == 0) rs = -1;
        if (re == count - 1) re = count;
        if (rs > -1 && re < count && (re - rs) < 2) return false;
    }
    if (rs >= re) return false;
    *rsOut = rs;
    *reOut = re;
    if (!switched && rs == *engineRs && re == *engineRe) return true;

    const float* pa = (rs < 0) ? (const float*)(*(__int64*)(seg + SEG_NODE0_OFFSET) + NODE_POS_OFFSET) : pts[rs].pos;
    const float* pb = (re >= count) ? (const float*)(*(__int64*)(seg + SEG_NODE1_OFFSET) + NODE_POS_OFFSET) : pts[re].pos;
    float splitStart[3] = { pa[0], pa[1], pa[2] };
    float splitEnd[3] = { pb[0], pb[1], pb[2] };

    int first = rs + 1, n = re - first;
    RawVectorHeader route = { pts + first, pts + first + (n > 0 ? n : 0), pts + first + (n > 0 ? n : 0) };
    SafeCallVecAssign((__int64*)(manager + MGR_ROUTE_BEGIN_OFFSET), &route);
    *(__int64*)(manager + MGR_UPG_SEGMENT_OFFSET) = seg;
    *(int*)(manager + MGR_UPG_RANGE_START_OFFSET) = rs;
    *(int*)(manager + MGR_UPG_RANGE_END_OFFSET) = re;
    EnsureDragNode(manager, MGR_START_NODE_OFFSET);
    EnsureDragNode(manager, MGR_END_NODE_OFFSET);
    DetachDragNode(manager, MGR_START_NODE_OFFSET, MGR_START_ATTACHED_OFFSET, splitStart);
    DetachDragNode(manager, MGR_END_NODE_OFFSET, MGR_END_ATTACHED_OFFSET, splitEnd);
    SetNodePos(*(__int64*)(manager + MGR_START_NODE_OFFSET), splitStart);
    SetNodePos(*(__int64*)(manager + MGR_END_NODE_OFFSET), splitEnd);
    return true;
}

// Repeats one frame of the demolish tool at the sender's cursor: reset the
// manager's preview state (as the tool does every frame), let fcaf0 pick the
// piece under the cursor, and commit if it found one. outRemoved = the engine
// armed and ran the commit.
static bool ApplyDemolishInner(const RoadSyncDemolishMsg& m, bool* outRemoved);

// The pick finds the piece wherever this player's camera is.
// Lockstep: the hovered node / edge a hover demolition carries (main thread, during its apply).
#define HOVER_SLOT0_EDGE_RVA       0xA2E608u
#define HOVER_SLOT0_NODE_RVA       0xA2E610u
#define HOVER_SLOT0_POS_VALID_RVA  0xA2E618u
#define HOVER_SLOT0_POS_RVA        0xA2E61Cu
#define HOVER_SLOT1_EDGE_RVA       0xA2E688u
#define HOVER_SLOT1_NODE_RVA       0xA2E690u
#define HOVER_SNAP_TARGET_EDGE_RVA 0xA2E698u

static const RoadSyncDemolishHover* g_applyHover = nullptr;
static const unsigned kHoverNodeRvas[2] = { HOVER_SLOT0_NODE_RVA, HOVER_SLOT1_NODE_RVA };
static const unsigned kHoverEdgeRvas[2] = { HOVER_SLOT0_EDGE_RVA, HOVER_SLOT1_EDGE_RVA };

static bool SamePos(const float* a, const float* b)
{
    return fabsf(a[0] - b[0]) < 0.01f && fabsf(a[1] - b[1]) < 0.01f && fabsf(a[2] - b[2]) < 0.01f;
}

static int EdgePointCount(__int64 edge)
{
    return (int)((*(__int64*)(edge + SEG_POINTS_END_OFFSET) - *(__int64*)(edge + SEG_POINTS_BEGIN_OFFSET)) / 0x18);
}

static bool NodeBelongsToManager(__int64 manager, __int64* segBegin, __int64* segEnd, __int64 node)
{
    if (!node || !IsPointerLikeX64((uint64_t)node)) return false;
    for (__int64* it = segBegin; it && it < segEnd; ++it) {
        if (*it && (*(__int64*)(*it + SEG_NODE0_OFFSET) == node || *(__int64*)(*it + SEG_NODE1_OFFSET) == node))
            return true;
    }
    return InPointerList(manager + NET_NODES_OFFSET, node);
}

static bool RecordDemolishHoverEdge(__int64 edge, __int64* segBegin, __int64* segEnd, int kind, RoadSyncDemolishHover* h)
{
    if (!edge || !IsPointerLikeX64((uint64_t)edge)) return false;
    for (__int64* it = segBegin; it && it < segEnd; ++it) {
        if (*it == edge) {
            __int64 n0 = *(__int64*)(edge + SEG_NODE0_OFFSET);
            __int64 n1 = *(__int64*)(edge + SEG_NODE1_OFFSET);
            if (!n0 || !n1) return false;
            h->edgeKind = kind;
            memcpy(h->edgeA, (const float*)(n0 + NODE_POS_OFFSET), 12);
            memcpy(h->edgeB, (const float*)(n1 + NODE_POS_OFFSET), 12);
            h->edgePoints = EdgePointCount(edge);
            return true;
        }
    }
    return false;
}

bool RoadSync_ReadDemolishHover(__int64 manager, RoadSyncDemolishHover* h)
{
    memset(h, 0, sizeof(*h));
    if (!manager || !IsPointerLikeX64((uint64_t)manager)) return false;
    __try {
        __int64* begin = *(__int64**)(manager + MGR_SEGMENTS_BEGIN_OFFSET);
        __int64* end = *(__int64**)(manager + MGR_SEGMENTS_END_OFFSET);
        __int64 armedNode = *(__int64*)(manager + MGR_UPG_NODE_OFFSET);
        if (NodeBelongsToManager(manager, begin, end, armedNode)) {
            h->nodeKind = 1;
            memcpy(h->node, (const float*)(armedNode + NODE_POS_OFFSET), 12);
        }
        for (int k = 0; k < 2 && !h->nodeKind; k++) {
            __int64 node = *(__int64*)((uintptr_t)g_exe + kHoverNodeRvas[k]);
            if (NodeBelongsToManager(manager, begin, end, node)) {
                h->nodeKind = k + 1;
                memcpy(h->node, (const float*)(node + NODE_POS_OFFSET), 12);
            }
        }
        for (int k = 0; k < 2 && !h->edgeKind; k++) {
            __int64 edge = *(__int64*)((uintptr_t)g_exe + kHoverEdgeRvas[k]);
            RecordDemolishHoverEdge(edge, begin, end, k + 1, h);
        }
        if (!h->edgeKind) {
            __int64 armedEdge = *(__int64*)(manager + MGR_UPG_SEGMENT_OFFSET);
            RecordDemolishHoverEdge(armedEdge, begin, end, 1, h);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        memset(h, 0, sizeof(*h));
        return false;
    }
    return h->nodeKind || h->edgeKind;
}

static void WriteHoveredNodeGlobals(int nodeKind, __int64 node)
{
    if (!node || !g_exe || nodeKind < 1 || nodeKind > 2) return;
    if (nodeKind == 1) {
        *(__int64*)((uintptr_t)g_exe + HOVER_SLOT0_NODE_RVA) = node;
        *(unsigned char*)((uintptr_t)g_exe + HOVER_SLOT0_POS_VALID_RVA) = 1;
        memcpy((void*)((uintptr_t)g_exe + HOVER_SLOT0_POS_RVA), (const void*)(node + NODE_POS_OFFSET), 12);
    } else {
        // Verified in SOVIET64.exe v1.2.0.9 (0x3EFE02 & 0x526C9B): slot-1 hover node is 0xA2E690,
        // while 0xA2E698 (WORLD+0xF778, SNAP_TARGET_PTR_OFFSET) is a 64-bit SEGMENT* pointer (not a flag!).
        *(__int64*)((uintptr_t)g_exe + HOVER_SLOT1_NODE_RVA) = node;
        *(__int64*)((uintptr_t)g_exe + HOVER_SLOT1_EDGE_RVA) = 0;
        *(__int64*)((uintptr_t)g_exe + HOVER_SNAP_TARGET_EDGE_RVA) = 0;
        *(unsigned char*)((uintptr_t)g_exe + HOVER_SLOT0_POS_VALID_RVA) = 0;
    }
}

// Sets this PC's hovered node / edge to the carried ones (after the replay cleared them).
// Returns the resolved local hovered node pointer (with NET_NODES fallback for standalone nodes), or 0.
static __int64 ApplyHoverRefs(__int64 manager, const RoadSyncDemolishHover& h, __int64* outEdge)
{
    if (outEdge) *outEdge = 0;
    __int64* begin = *(__int64**)(manager + MGR_SEGMENTS_BEGIN_OFFSET);
    __int64* end = *(__int64**)(manager + MGR_SEGMENTS_END_OFFSET);
    __int64 node = 0, edge = 0, nearEdge = 0;
    for (__int64* it = begin; it && it < end; ++it) {
        __int64 e = *it;
        if (!e) continue;
        __int64 n0 = *(__int64*)(e + SEG_NODE0_OFFSET), n1 = *(__int64*)(e + SEG_NODE1_OFFSET);
        if (!n0 || !n1) continue;
        const float* p0 = (const float*)(n0 + NODE_POS_OFFSET);
        const float* p1 = (const float*)(n1 + NODE_POS_OFFSET);
        if (h.nodeKind && !node) {
            if (SamePos(p0, h.node)) node = n0;
            else if (SamePos(p1, h.node)) node = n1;
        }
        if (h.edgeKind && !edge && EdgePointCount(e) == h.edgePoints) {
            if ((SamePos(p0, h.edgeA) && SamePos(p1, h.edgeB)) ||
                (SamePos(p0, h.edgeB) && SamePos(p1, h.edgeA))) {
                edge = e;
            } else if (!nearEdge &&
                       ((NodeNear(n0, h.edgeA) && NodeNear(n1, h.edgeB)) ||
                        (NodeNear(n0, h.edgeB) && NodeNear(n1, h.edgeA)))) {
                nearEdge = e;
            }
        }
    }
    if (!edge) edge = nearEdge;
    if (h.nodeKind && !node) {
        node = FindNetworkNodeAt(manager, h.node);
    }
    if (node) WriteHoveredNodeGlobals(h.nodeKind, node);
    if (edge && h.edgeKind >= 1 && h.edgeKind <= 2) *(__int64*)((uintptr_t)g_exe + kHoverEdgeRvas[h.edgeKind - 1]) = edge;
    if (outEdge) *outEdge = edge;
    Logf("republicmp  ROAD_SYNC:   hover demolition: node %s, edge %s", !h.nodeKind ? "none" : node ? "found" : "MISSING",
         !h.edgeKind ? "none" : edge ? "found" : "MISSING");
    return node;
}

static bool ArmHoverNodeDemolish(__int64 manager, __int64 hoverNode)
{
    if (!manager || !hoverNode || !IsPointerLikeX64((uint64_t)hoverNode)) return false;
    __int64 startNode = 0;
    __int64 endNode = 0;
    if (!SafeReadPod((const void*)(manager + MGR_START_NODE_OFFSET), &startNode) ||
        !SafeReadPod((const void*)(manager + MGR_END_NODE_OFFSET), &endNode) ||
        !IsPointerLikeX64((uint64_t)startNode) || !IsPointerLikeX64((uint64_t)endNode)) {
        return false;
    }
    float nodePos[3] = {};
    if (!SafeReadPod((const void*)(hoverNode + NODE_POS_OFFSET), &nodePos)) return false;
    SetNodePos(startNode, nodePos);
    SetNodePos(endNode, nodePos);
    *(__int64*)(manager + MGR_UPG_NODE_OFFSET) = hoverNode;
    *(__int64*)(manager + MGR_UPG_SEGMENT_OFFSET) = 0;
    *(int*)(manager + MGR_UPG_RANGE_START_OFFSET) = -1;
    *(int*)(manager + MGR_UPG_RANGE_END_OFFSET) = -1;
    *(int*)(manager + MGR_UPG_OLD_TYPE_OFFSET) = -1;
    *(int*)(manager + MGR_UPG_OLD_VARIANT_OFFSET) = 0;
    *(int*)(manager + MGR_UPG_DIR_OFFSET) = -1;
    *(unsigned char*)(manager + MGR_UPG_MULTI_OFFSET) = 0;
    *(unsigned char*)(manager + MGR_UPG_GATE_OFFSET) = 1;
    return true;
}

static bool TryArmHoverEdgeDemolish(__int64 manager, __int64 hoverEdge, const float cursorPos[3], int demType,
                                    Fcaf0Fn fcaf0, bool* outViaNode, bool* outDirect)
{
    if (!manager || !hoverEdge || !IsPointerLikeX64((uint64_t)hoverEdge)) return false;
    __int64 n0 = *(__int64*)(hoverEdge + SEG_NODE0_OFFSET);
    __int64 n1 = *(__int64*)(hoverEdge + SEG_NODE1_OFFSET);
    __int64 tryNodes[2] = { n0, n1 };
    float c[3] = { cursorPos[0], cursorPos[1], cursorPos[2] };
    for (int k = 0; k < 2; k++) {
        if (!tryNodes[k]) continue;
        WriteHoveredNodeGlobals(1, tryNodes[k]);
        SafeCallManagerReset(manager);
        fcaf0(manager, c, demType, 0, 0, 0, 0, 0, 0, 0);
        if (*(unsigned char*)(manager + MGR_UPG_GATE_OFFSET) != 0) {
            if (outViaNode) *outViaNode = true;
            return true;
        }
    }
    if (EdgePointCount(hoverEdge) != 0 || !n0 || !n1) return false;
    EnsureDragNode(manager, MGR_START_NODE_OFFSET);
    EnsureDragNode(manager, MGR_END_NODE_OFFSET);
    __int64 startNode = *(__int64*)(manager + MGR_START_NODE_OFFSET);
    __int64 endNode = *(__int64*)(manager + MGR_END_NODE_OFFSET);
    if (!startNode || !endNode) return false;
    SetNodePos(startNode, (const float*)(n0 + NODE_POS_OFFSET));
    SetNodePos(endNode, (const float*)(n1 + NODE_POS_OFFSET));
    const RoadSyncPoint* pts = *(const RoadSyncPoint**)(hoverEdge + SEG_POINTS_BEGIN_OFFSET);
    RawVectorHeader emptyRoute = { pts, pts, pts };
    SafeCallVecAssign((__int64*)(manager + MGR_ROUTE_BEGIN_OFFSET), &emptyRoute);
    *(__int64*)(manager + MGR_UPG_NODE_OFFSET) = 0;
    *(__int64*)(manager + MGR_UPG_SEGMENT_OFFSET) = hoverEdge;
    *(int*)(manager + MGR_UPG_RANGE_START_OFFSET) = -1;
    *(int*)(manager + MGR_UPG_RANGE_END_OFFSET) = 0;
    *(int*)(manager + MGR_UPG_OLD_TYPE_OFFSET) = -1;
    *(int*)(manager + MGR_UPG_OLD_VARIANT_OFFSET) = 0;
    *(int*)(manager + MGR_UPG_DIR_OFFSET) = -1;
    *(unsigned char*)(manager + MGR_UPG_MULTI_OFFSET) = 0;
    *(unsigned char*)(manager + MGR_UPG_GATE_OFFSET) = 1;
    if (outDirect) *outDirect = true;
    return true;
}

static bool ShouldForceHoverNodeDemolish(bool hasRange, int hoverNodeKind, int hoverEdgeKind, __int64 resolvedHoverNode)
{
    return !hasRange && hoverNodeKind != 0 && hoverEdgeKind == 0 && resolvedHoverNode != 0;
}

static bool ShouldRearmHoverNodeOnly(bool hoverNodeOnly, __int64 resolvedHoverNode,
                                     unsigned char gate, __int64 upgSeg, __int64 upgNode)
{
    return hoverNodeOnly && resolvedHoverNode != 0 &&
           (gate == 0 || upgSeg != 0 || upgNode == 0 || upgNode != resolvedHoverNode);
}

static bool ShouldCommitDemolish(bool hasRange, bool adopted, bool hoverNodeDirect)
{
    if (hoverNodeDirect) return true;
    return hasRange ? adopted : true;
}

static void TryArmDemolishFallback(__int64 manager, const RoadSyncDemolishMsg& m, int demType,
                                   __int64 resolvedHoverNode, __int64 resolvedHoverEdge,
                                   Fcaf0Fn fcaf0,
                                   bool* viaNode, bool* direct, bool* hoverNodeDirect)
{
    unsigned char gate = *(unsigned char*)(manager + MGR_UPG_GATE_OFFSET);
    __int64 upgSeg = *(__int64*)(manager + MGR_UPG_SEGMENT_OFFSET);
    __int64 upgNode = *(__int64*)(manager + MGR_UPG_NODE_OFFSET);
    float c[3] = { m.cursor[0], m.cursor[1], m.cursor[2] };
    const bool hoverNodeOnly = (g_applyHover != nullptr) &&
        ShouldForceHoverNodeDemolish(m.hasRange != 0, g_applyHover->nodeKind, g_applyHover->edgeKind, resolvedHoverNode);

    if (gate == 0 && m.hasRange) {
        __int64 seg = FindSegmentWithRange(manager, m.rangeA, m.rangeB);
        if (!seg) return;
        int ia = IndexOnSegment(seg, m.rangeA), ib = IndexOnSegment(seg, m.rangeB);
        int lo = ia < ib ? ia : ib, hi = ia < ib ? ib : ia;
        const RoadSyncPoint* pb = *(const RoadSyncPoint**)(seg + SEG_POINTS_BEGIN_OFFSET);
        const RoadSyncPoint* pe = *(const RoadSyncPoint**)(seg + SEG_POINTS_END_OFFSET);
        int count = (pb && pe > pb) ? (int)(pe - pb) : 0;
        __int64 first = *(__int64*)(seg + (lo < 0 || hi < count ? SEG_NODE0_OFFSET : SEG_NODE1_OFFSET));
        __int64 other = *(__int64*)(seg + (lo < 0 || hi < count ? SEG_NODE1_OFFSET : SEG_NODE0_OFFSET));
        __int64 tryNodes[2] = { first, other };
        for (int k = 0; k < 2 && !*viaNode && fcaf0 != nullptr; k++) {
            if (!tryNodes[k]) continue;
            WriteHoveredNodeGlobals(1, tryNodes[k]);
            SafeCallManagerReset(manager);
            fcaf0(manager, c, demType, 0, 0, 0, 0, 0, 0, 0);
            *viaNode = *(unsigned char*)(manager + MGR_UPG_GATE_OFFSET) != 0;
        }
        if (!*viaNode) {
            EnsureDragNode(manager, MGR_START_NODE_OFFSET);
            EnsureDragNode(manager, MGR_END_NODE_OFFSET);
        }
        if (!*viaNode && *(__int64*)(manager + MGR_START_NODE_OFFSET) &&
            *(__int64*)(manager + MGR_END_NODE_OFFSET)) {
            *(__int64*)(manager + MGR_UPG_NODE_OFFSET) = 0;
            *(__int64*)(manager + MGR_UPG_SEGMENT_OFFSET) = seg;
            *(int*)(manager + MGR_UPG_RANGE_START_OFFSET) = -2;
            *(int*)(manager + MGR_UPG_RANGE_END_OFFSET) = -2;
            *(int*)(manager + MGR_UPG_OLD_TYPE_OFFSET) = -1;
            *(unsigned char*)(manager + MGR_UPG_GATE_OFFSET) = 1;
            *direct = true;
        }
    } else if (ShouldRearmHoverNodeOnly(hoverNodeOnly, resolvedHoverNode, gate, upgSeg, upgNode)) {
        EnsureDragNode(manager, MGR_START_NODE_OFFSET);
        EnsureDragNode(manager, MGR_END_NODE_OFFSET);
        *hoverNodeDirect = ArmHoverNodeDemolish(manager, resolvedHoverNode);
    } else if (!m.hasRange && resolvedHoverNode != 0 && (gate == 0 || (upgSeg == 0 && upgNode == 0))) {
        EnsureDragNode(manager, MGR_START_NODE_OFFSET);
        EnsureDragNode(manager, MGR_END_NODE_OFFSET);
        *hoverNodeDirect = ArmHoverNodeDemolish(manager, resolvedHoverNode);
    } else if (gate == 0 && !m.hasRange && resolvedHoverNode == 0 && resolvedHoverEdge != 0) {
        TryArmHoverEdgeDemolish(manager, resolvedHoverEdge, m.cursor, demType, fcaf0, viaNode, direct);
    }
}

bool RoadSync_TestArmHoverNodeDemolish(__int64 manager, __int64 hoverNode)
{
    return ArmHoverNodeDemolish(manager, hoverNode);
}

bool RoadSync_TestTryArmHoverNodeMismatch(__int64 manager, __int64 wrongArmedNode,
                                          __int64 resolvedHoverNode)
{
    if (!IsPointerLikeX64((uint64_t)manager) || !IsPointerLikeX64((uint64_t)resolvedHoverNode)) {
        return false;
    }
    *(__int64*)(manager + MGR_UPG_NODE_OFFSET) = wrongArmedNode;
    *(__int64*)(manager + MGR_UPG_SEGMENT_OFFSET) = 0;
    *(unsigned char*)(manager + MGR_UPG_GATE_OFFSET) = (wrongArmedNode != 0) ? 1u : 0u;

    RoadSyncDemolishHover hover = {};
    hover.nodeKind = 1;
    hover.edgeKind = 0;
    RoadSyncDemolishMsg msg = {};
    msg.category = ROAD_SYNC_CATEGORY_PEDESTRIAN;
    msg.hasRange = 0;

    bool viaNode = false;
    bool direct = false;
    bool hoverNodeDirect = false;
    const RoadSyncDemolishHover* prevHover = g_applyHover;
    g_applyHover = &hover;
    TryArmDemolishFallback(manager, msg, ROAD_DEMOLISH_TYPE, resolvedHoverNode, 0, nullptr,
                           &viaNode, &direct, &hoverNodeDirect);
    g_applyHover = prevHover;
    return hoverNodeDirect &&
           *(__int64*)(manager + MGR_UPG_NODE_OFFSET) == resolvedHoverNode &&
           *(__int64*)(manager + MGR_UPG_SEGMENT_OFFSET) == 0 &&
           *(unsigned char*)(manager + MGR_UPG_GATE_OFFSET) == 1u;
}

bool RoadSync_TestWriteHoverSlot2(__int64 node)
{
    if (!g_exe || !node || !IsPointerLikeX64((uint64_t)node)) return false;
    HoverGlobals_Clear();
    WriteHoveredNodeGlobals(2, node);
    return *(__int64*)((uintptr_t)g_exe + HOVER_SLOT1_NODE_RVA) == node &&
           *(__int64*)((uintptr_t)g_exe + HOVER_SLOT0_NODE_RVA) == 0 &&
           *(unsigned char*)((uintptr_t)g_exe + HOVER_SLOT0_POS_VALID_RVA) == 0 &&
           *(__int64*)((uintptr_t)g_exe + HOVER_SNAP_TARGET_EDGE_RVA) == 0;
}

bool RoadSync_ApplyCommandDemolishHover(const LsDemolishHoverMsg& msg)
{
    g_applyHover = &msg.hover;
    bool ok = RoadSync_ApplyCommandDemolish(msg.m);
    g_applyHover = nullptr;
    return ok;
}

static bool ApplyDemolish(const RoadSyncDemolishMsg& m, bool* outRemoved)
{
    ScopeBox box = {};
    BoxAdd(box, m.cursor);
    if (m.hasRange) { BoxAdd(box, m.rangeA); BoxAdd(box, m.rangeB); }
    if (g_applyHover) {
        if (g_applyHover->nodeKind) BoxAdd(box, g_applyHover->node);
        if (g_applyHover->edgeKind) {
            BoxAdd(box, g_applyHover->edgeA);
            BoxAdd(box, g_applyHover->edgeB);
        }
    }
    bool scoped = BeginScope(box, SCOPE_ROAD_MARGIN);
    bool ok = false;
    {
        ScopedRoadPickModesGuard pickGuard(GetWorldThisPtr(), m.mode.hasPickModes != 0u, m.mode.pickModes);
        ok = ApplyDemolishInner(m, outRemoved);
    }
    if (scoped) ViewListScope_End();
    return ok;
}

#define SEG_OCCUPANTS_BEGIN_OFFSET 0x38
#define SEG_OCCUPANTS_END_OFFSET   0x40
#define NODE_ATTACHED_SEGS_BEGIN_OFFSET 0x28
#define NODE_ATTACHED_SEGS_END_OFFSET   0x30
#define NODE_CROSSING_OFFSET       0xD0u
#define OCC_PATH_SEGS_BEGIN_OFFSET 0x7B8u
#define OCC_PATH_SEGS_END_OFFSET   0x7C0u
#define WORLD_ACTIVE_WALKERS_BEGIN_RVA 0xA318D0u
#define WORLD_ACTIVE_WALKERS_END_RVA   0xA318D8u
#define WALKER_PATH_NODES_BEGIN_OFFSET 0x6A0u
#define WALKER_PATH_NODES_END_OFFSET   0x6A8u
#define WALKER_CUR_NODE_IDX_OFFSET     0x700u
#define MAX_PED_SEG_OCCUPANTS 64
#define MAX_MASKED_PED_SEGS   48

struct ManagerDemolishTopology {
    int segCount;
    int nodeCount;
    long long totalInteriorPts;
    unsigned long long segMix;
    unsigned long long nodeMix;
};

struct SavedPedOccupantSlice {
    __int64 ownerManager;
    __int64 seg;
    __int64 origBeg;
    __int64 origEnd;
    int occCount;
    uintptr_t occPtrs[MAX_PED_SEG_OCCUPANTS];
};

static SavedPedOccupantSlice g_savedPedOccScratch[MAX_MASKED_PED_SEGS];

static void MeasureManagerDemolishTopology(__int64 manager, ManagerDemolishTopology* out)
{
    memset(out, 0, sizeof(*out));
    if (!manager || !IsPointerLikeX64((uint64_t)manager)) return;
    __int64* segBeg = nullptr;
    __int64* segEnd = nullptr;
    if (SafeReadPod((const void*)(manager + MGR_SEGMENTS_BEGIN_OFFSET), &segBeg) &&
        SafeReadPod((const void*)(manager + MGR_SEGMENTS_END_OFFSET), &segEnd) &&
        segBeg && segEnd > segBeg && (segEnd - segBeg) <= 131072) {
        for (__int64* it = segBeg; it < segEnd; ++it) {
            __int64 seg = *it;
            if (!seg) continue;
            ++out->segCount;
            out->segMix += ((unsigned long long)(uintptr_t)seg) * 0x9E3779B97F4A7C15ULL;
            __int64 pb = 0, pe = 0;
            if (SafeReadPod((const void*)(seg + SEG_POINTS_BEGIN_OFFSET), &pb) &&
                SafeReadPod((const void*)(seg + SEG_POINTS_END_OFFSET), &pe) &&
                pb && pe > pb) {
                out->totalInteriorPts += (pe - pb) / 0x18;
            }
        }
    }
    __int64* nodeBeg = nullptr;
    __int64* nodeEnd = nullptr;
    if (SafeReadPod((const void*)(manager + NET_NODES_OFFSET), &nodeBeg) &&
        SafeReadPod((const void*)(manager + NET_NODES_OFFSET + 8), &nodeEnd) &&
        nodeBeg && nodeEnd > nodeBeg && (nodeEnd - nodeBeg) <= 262144) {
        for (__int64* it = nodeBeg; it < nodeEnd; ++it) {
            __int64 n = *it;
            if (!n) continue;
            ++out->nodeCount;
            out->nodeMix += ((unsigned long long)(uintptr_t)n) * 0x9E3779B97F4A7C15ULL;
        }
    }
}

static bool HasDemolishTopologyChanged(const ManagerDemolishTopology& a, const ManagerDemolishTopology& b)
{
    return a.segCount != b.segCount ||
           a.nodeCount != b.nodeCount ||
           a.totalInteriorPts != b.totalInteriorPts ||
           a.segMix != b.segMix ||
           a.nodeMix != b.nodeMix;
}

static bool IsRealEngineRoadCommit(RoadCommitFn commit)
{
    static const unsigned char kRoadCommitPrologue[10] = {
        0x48, 0x8B, 0xC4, 0x55, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56
    };
    if (g_origRoadCommit != nullptr) return true;
    if (!commit) return false;
    return SafeOriginalBytesMatch(reinterpret_cast<const BYTE*>(commit),
                                  kRoadCommitPrologue, sizeof(kRoadCommitPrologue));
}

static bool DidDemolishCommitRemove(__int64 manager, RoadCommitFn commit,
                                    const ManagerDemolishTopology& before,
                                    const ManagerDemolishTopology& after)
{
    if (HasDemolishTopologyChanged(before, after)) return true;
    if (IsRealEngineRoadCommit(commit)) return false;
    const bool isMockJmp = g_exeBase != nullptr &&
        ((g_exeBase[COMMIT_RVA] == 0x48u && g_exeBase[COMMIT_RVA + 1] == 0xB8u) ||
         g_exeBase[COMMIT_RVA] == 0xE9u);
    if (!isMockJmp) return false;
    unsigned char gateAfter = 0;
    int errAfter = -1;
    SafeReadPod((const void*)(manager + MGR_UPG_GATE_OFFSET), &gateAfter);
    SafeReadPod((const void*)(manager + MGR_ERROR_CATEGORY_OFFSET), &errAfter);
    return gateAfter != 0u && errAfter == -1;
}

static __int64 ResolveSegmentOwnerManager(__int64 worldPtr, __int64 primaryManager, __int64 seg)
{
    if (!seg) return 0;
    if (primaryManager && InPointerList(primaryManager + MGR_SEGMENTS_BEGIN_OFFSET, seg)) {
        return primaryManager;
    }
    if (!worldPtr || !IsPointerLikeX64((uint64_t)worldPtr)) return 0;
    for (int c = 0; c < ROAD_SYNC_CATEGORY_COUNT; ++c) {
        const RoadSyncCategoryInfo* info = RoadSync_GetCategoryInfo(c);
        if (!info || info->managerOffset <= 0) continue;
        __int64 mgr = 0;
        if (!SafeReadPod((const void*)(worldPtr + info->managerOffset), &mgr) || !mgr || mgr == primaryManager) {
            continue;
        }
        if (IsPointerLikeX64((uint64_t)mgr) && InPointerList(mgr + MGR_SEGMENTS_BEGIN_OFFSET, seg)) {
            return mgr;
        }
    }
    return 0;
}

static void TryMaskSingleDemolishSegment(__int64 worldPtr, __int64 manager, __int64 seg,
                                         bool requireInManager,
                                         SavedPedOccupantSlice* outSaved, int maxSaved, int* ioCount)
{
    if (!seg || !IsPointerLikeX64((uint64_t)seg) || !ioCount || *ioCount >= maxSaved) return;
    if (requireInManager && !InPointerList(manager + MGR_SEGMENTS_BEGIN_OFFSET, seg)) return;
    for (int i = 0; i < *ioCount; ++i) {
        if (outSaved[i].seg == seg) return;
    }
    uintptr_t occBeg = 0, occEnd = 0;
    if (!SafeReadPod((const void*)(seg + SEG_OCCUPANTS_BEGIN_OFFSET), &occBeg) ||
        !SafeReadPod((const void*)(seg + SEG_OCCUPANTS_END_OFFSET), &occEnd)) {
        return;
    }
    if (!occBeg || occEnd <= occBeg || !IsPointerLikeX64((uint64_t)occBeg)) return;
    const uintptr_t occBytes = occEnd - occBeg;
    if ((occBytes & 7u) != 0u) return;
    const size_t occCount = (size_t)(occBytes >> 3);
    if (occCount == 0u || occCount > MAX_PED_SEG_OCCUPANTS) return;

    SavedPedOccupantSlice& slice = outSaved[*ioCount];
    if (!SafeMemcpyPod(slice.occPtrs, (const void*)occBeg, occCount * sizeof(uintptr_t))) {
        return;
    }
    if (!SafeWritePod((void*)(seg + SEG_OCCUPANTS_END_OFFSET), (__int64)occBeg)) {
        return;
    }
    slice.ownerManager = requireInManager ? manager : ResolveSegmentOwnerManager(worldPtr, manager, seg);
    slice.seg = seg;
    slice.origBeg = (__int64)occBeg;
    slice.origEnd = (__int64)occEnd;
    slice.occCount = (int)occCount;
    ++(*ioCount);
}

static void MaskSegmentVectorRange(__int64 worldPtr, __int64 manager,
                                   const __int64* segBeg, const __int64* segEnd,
                                   bool requireInManager,
                                   SavedPedOccupantSlice* outSaved, int maxSaved, int* ioCount)
{
    if (!segBeg || !segEnd || segEnd <= segBeg) return;
    const uintptr_t byteSpan = reinterpret_cast<uintptr_t>(segEnd) - reinterpret_cast<uintptr_t>(segBeg);
    if ((byteSpan & 7u) != 0u || byteSpan > 64u * sizeof(__int64)) return;
    for (const __int64* it = segBeg; it < segEnd && *ioCount < maxSaved; ++it) {
        __int64 seg = 0;
        if (SafeReadPod((const void*)it, &seg) && seg) {
            TryMaskSingleDemolishSegment(worldPtr, manager, seg, requireInManager, outSaved, maxSaved, ioCount);
        }
    }
}

static void MaskCrossingNodeSegments(__int64 worldPtr, __int64 manager, __int64 upgNode,
                                     SavedPedOccupantSlice* outSaved, int maxSaved, int* ioCount)
{
    // SOVIET64.exe+0x5649C3: *(NODE**)(upgNode + 0xD0) points to the linked crossing NODE,
    // whose attached road/crossing segments live in [crossNode + 0x28 .. +0x30).
    uintptr_t crossNode = 0;
    if (!SafeReadPod((const void*)(upgNode + NODE_CROSSING_OFFSET), &crossNode) ||
        !crossNode || !IsPointerLikeX64((uint64_t)crossNode)) {
        return;
    }
    const __int64* crossBeg = nullptr;
    const __int64* crossEnd = nullptr;
    if (SafeReadPod((const void*)(crossNode + NODE_ATTACHED_SEGS_BEGIN_OFFSET), &crossBeg) &&
        SafeReadPod((const void*)(crossNode + NODE_ATTACHED_SEGS_END_OFFSET), &crossEnd)) {
        MaskSegmentVectorRange(worldPtr, manager, crossBeg, crossEnd, false, outSaved, maxSaved, ioCount);
    }
}

// Masks transient occupants ([seg+0x38..0x40]) on all authoritative footpath demolish
// targets/attached segments (no <7-pt cap) and on [upgNode+0xD0] crossing segments so
// CanDemolishNode (0x564890) / CanDemolishFootpathSeg (0x56D180) never abort asymmetrically.
static int MaskPedestrianDemolishOccupants(__int64 worldPtr, __int64 manager, int category,
                                           SavedPedOccupantSlice* outSaved, int maxSaved)
{
    if (!manager || !outSaved || maxSaved <= 0) return 0;
    int count = 0;
    if (category == ROAD_SYNC_CATEGORY_PEDESTRIAN) {
        __int64 upgSeg = 0;
        if (SafeReadPod((const void*)(manager + MGR_UPG_SEGMENT_OFFSET), &upgSeg) && upgSeg) {
            TryMaskSingleDemolishSegment(worldPtr, manager, upgSeg, true, outSaved, maxSaved, &count);
        }
    }
    __int64 upgNode = 0;
    if (SafeReadPod((const void*)(manager + MGR_UPG_NODE_OFFSET), &upgNode) &&
        upgNode && IsPointerLikeX64((uint64_t)upgNode)) {
        if (category == ROAD_SYNC_CATEGORY_PEDESTRIAN) {
            const __int64* attBeg = nullptr;
            const __int64* attEnd = nullptr;
            if (SafeReadPod((const void*)(upgNode + NODE_ATTACHED_SEGS_BEGIN_OFFSET), &attBeg) &&
                SafeReadPod((const void*)(upgNode + NODE_ATTACHED_SEGS_END_OFFSET), &attEnd)) {
                MaskSegmentVectorRange(worldPtr, manager, attBeg, attEnd, true, outSaved, maxSaved, &count);
            }
        }
        MaskCrossingNodeSegments(worldPtr, manager, upgNode, outSaved, maxSaved, &count);
    }
    return count;
}

// Replicates 0x568F40..0x568FEE when a masked segment was destroyed & freed during commit:
// erases deletedSeg from [occ + 0x7B8 .. occ + 0x7C0) so occupants never keep a dangling SEGMENT*.
static void DetachDeletedSegFromOccupant(uintptr_t occ, uintptr_t deletedSeg)
{
    if (!deletedSeg || !IsPointerLikeX64((uint64_t)occ)) return;
    uintptr_t pb = 0, pe = 0;
    if (!SafeReadPod((const void*)(occ + OCC_PATH_SEGS_BEGIN_OFFSET), &pb) ||
        !SafeReadPod((const void*)(occ + OCC_PATH_SEGS_END_OFFSET), &pe)) {
        return;
    }
    if (!pb || pe <= pb || ((pe - pb) & 7u) != 0u) return;
    const size_t n = (size_t)((pe - pb) >> 3);
    if (n == 0u || n > 4096u || !IsPointerLikeX64((uint64_t)pb) ||
        !IsPointerLikeX64((uint64_t)(pe - sizeof(uintptr_t)))) {
        return;
    }
    size_t writeIdx = 0;
    for (size_t r = 0; r < n; ++r) {
        uintptr_t entry = 0;
        if (!SafeReadPod((const void*)(pb + r * sizeof(uintptr_t)), &entry)) return;
        if (entry == deletedSeg) continue;
        if (writeIdx != r) {
            if (!SafeWritePod((void*)(pb + writeIdx * sizeof(uintptr_t)), entry)) return;
        }
        ++writeIdx;
    }
    if (writeIdx != n) {
        const uintptr_t newPe = pb + writeIdx * sizeof(uintptr_t);
        (void)SafeWritePod((void*)(occ + OCC_PATH_SEGS_END_OFFSET), newPe);
    }
}

static void RestoreLivePedestrianDemolishOccupants(__int64 manager,
                                                   const SavedPedOccupantSlice* saved, int count)
{
    if (!manager || !saved || count <= 0) return;
    for (int i = 0; i < count; ++i) {
        const __int64 seg = saved[i].seg;
        if (!seg) continue;
        const __int64 ownerMgr = saved[i].ownerManager;
        bool stillAlive = false;
        if (ownerMgr != 0) {
            stillAlive = InPointerList(ownerMgr + MGR_SEGMENTS_BEGIN_OFFSET, seg);
        } else {
            __int64 curBeg = 0;
            stillAlive = SafeReadPod((const void*)(seg + SEG_OCCUPANTS_BEGIN_OFFSET), &curBeg) &&
                         curBeg == saved[i].origBeg;
        }
        if (stillAlive) {
            (void)SafeWritePod((void*)(seg + SEG_OCCUPANTS_END_OFFSET), saved[i].origEnd);
        } else {
            const int occCount = (saved[i].occCount <= MAX_PED_SEG_OCCUPANTS)
                ? saved[i].occCount : MAX_PED_SEG_OCCUPANTS;
            for (int k = 0; k < occCount; ++k) {
                DetachDeletedSegFromOccupant(saved[i].occPtrs[k], (uintptr_t)seg);
            }
        }
    }
}

static bool MaskActiveWalkersForPedDemolishLeaf(unsigned char* exeBase,
                                                uintptr_t* outSavedBeg,
                                                uintptr_t* outSavedEnd)
{
    *outSavedBeg = 0;
    *outSavedEnd = 0;
    if (!exeBase) return false;
    bool masked = false;
    DiagLog_BeginSafeSeh();
    __try {
        const uintptr_t beg = *reinterpret_cast<const uintptr_t*>(exeBase + WORLD_ACTIVE_WALKERS_BEGIN_RVA);
        const uintptr_t end = *reinterpret_cast<const uintptr_t*>(exeBase + WORLD_ACTIVE_WALKERS_END_RVA);
        if (end > beg && ((end - beg) & 7u) == 0u && IsPointerLikeX64(static_cast<uint64_t>(beg))) {
            *outSavedBeg = beg;
            *outSavedEnd = end;
            *reinterpret_cast<uintptr_t*>(exeBase + WORLD_ACTIVE_WALKERS_END_RVA) = beg;
            masked = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        masked = false;
    }
    DiagLog_EndSafeSeh();
    return masked;
}

static void RestoreActiveWalkersAfterPedDemolishLeaf(unsigned char* exeBase,
                                                     uintptr_t savedBeg,
                                                     uintptr_t savedEnd)
{
    if (!exeBase || savedEnd <= savedBeg) return;
    DiagLog_BeginSafeSeh();
    __try {
        if (*reinterpret_cast<const uintptr_t*>(exeBase + WORLD_ACTIVE_WALKERS_BEGIN_RVA) == savedBeg &&
            *reinterpret_cast<const uintptr_t*>(exeBase + WORLD_ACTIVE_WALKERS_END_RVA) == savedBeg) {
            *reinterpret_cast<uintptr_t*>(exeBase + WORLD_ACTIVE_WALKERS_END_RVA) = savedEnd;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

static bool ScrubSingleWalkerPathLeaf(uintptr_t walker,
                                      const __int64* sortedLiveNodes,
                                      size_t liveNodeCount)
{
    if (!walker || !IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(walker))) return false;
    bool truncated = false;
    DiagLog_BeginSafeSeh();
    __try {
        const uintptr_t pathBeg = *reinterpret_cast<const uintptr_t*>(walker + WALKER_PATH_NODES_BEGIN_OFFSET);
        const uintptr_t pathEnd = *reinterpret_cast<const uintptr_t*>(walker + WALKER_PATH_NODES_END_OFFSET);
        if (pathBeg != 0 && pathEnd > pathBeg && ((pathEnd - pathBeg) & 7u) == 0u &&
            IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(pathBeg))) {
            const size_t pathCount = static_cast<size_t>((pathEnd - pathBeg) >> 3);
            if (pathCount <= 16384u) {
                const __int64* nodes = reinterpret_cast<const __int64*>(pathBeg);
                for (size_t idx = 0; idx < pathCount; ++idx) {
                    const __int64 n = nodes[idx];
                    if (!n || !std::binary_search(sortedLiveNodes, sortedLiveNodes + liveNodeCount, n)) {
                        *reinterpret_cast<uintptr_t*>(walker + WALKER_PATH_NODES_END_OFFSET) =
                            pathBeg + idx * sizeof(uintptr_t);
                        int32_t curIdx = *reinterpret_cast<const int32_t*>(walker + WALKER_CUR_NODE_IDX_OFFSET);
                        if (idx == 0u || curIdx < 0) {
                            curIdx = 0;
                        } else if (curIdx >= static_cast<int32_t>(idx)) {
                            curIdx = static_cast<int32_t>(idx) - 1;
                        }
                        *reinterpret_cast<int32_t*>(walker + WALKER_CUR_NODE_IDX_OFFSET) = curIdx;
                        truncated = true;
                        break;
                    }
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        truncated = false;
    }
    DiagLog_EndSafeSeh();
    return truncated;
}

size_t RoadSync_ScrubDeletedPedestrianWalkerNodesForTest(
    const uintptr_t* walkers, size_t walkerCount,
    const __int64* liveNodes, size_t liveNodeCount)
{
    if (!walkers || walkerCount == 0u || walkerCount > 262144u) return 0u;
    std::vector<__int64> sortedLive;
    if (liveNodes && liveNodeCount > 0u) {
        const size_t clampedLive = liveNodeCount <= 262144u ? liveNodeCount : 262144u;
        sortedLive.resize(clampedLive);
        if (!SafeMemcpyPod(sortedLive.data(), liveNodes, clampedLive * sizeof(__int64))) {
            return 0u;
        }
        std::sort(sortedLive.begin(), sortedLive.end());
    }
    size_t scrubbed = 0u;
    for (size_t i = 0; i < walkerCount; ++i) {
        uintptr_t walker = 0;
        if (!SafeReadPod(&walkers[i], &walker) || !walker) continue;
        if (ScrubSingleWalkerPathLeaf(walker, sortedLive.data(), sortedLive.size())) {
            ++scrubbed;
        }
    }
    return scrubbed;
}

static size_t ScrubDeletedPedestrianWalkersForWorld(unsigned char* exeBase, __int64 manager)
{
    if (!exeBase || !manager || !IsPointerLikeX64((uint64_t)manager)) return 0u;
    uintptr_t wBeg = 0, wEnd = 0;
    if (!SafeReadPod(exeBase + WORLD_ACTIVE_WALKERS_BEGIN_RVA, &wBeg) ||
        !SafeReadPod(exeBase + WORLD_ACTIVE_WALKERS_END_RVA, &wEnd) ||
        !wBeg || wEnd <= wBeg || ((wEnd - wBeg) & 7u) != 0u ||
        !IsPointerLikeX64((uint64_t)wBeg)) {
        return 0u;
    }
    const size_t walkerCount = static_cast<size_t>((wEnd - wBeg) >> 3);
    if (walkerCount == 0u || walkerCount > 262144u) return 0u;

    __int64 nBeg = 0, nEnd = 0;
    if (!SafeReadPod((const void*)(manager + NET_NODES_OFFSET), &nBeg) ||
        !SafeReadPod((const void*)(manager + NET_NODES_OFFSET + 8), &nEnd) ||
        nEnd < nBeg || ((nEnd - nBeg) & 7u) != 0 ||
        (nBeg != 0 && !IsPointerLikeX64((uint64_t)nBeg))) {
        return 0u;
    }
    const size_t liveNodeCount = (nBeg != 0 && nEnd > nBeg) ? static_cast<size_t>((nEnd - nBeg) >> 3) : 0u;
    return RoadSync_ScrubDeletedPedestrianWalkerNodesForTest(
        reinterpret_cast<const uintptr_t*>(wBeg), walkerCount,
        reinterpret_cast<const __int64*>(nBeg), liveNodeCount);
}

size_t RoadSync_ScrubWorldPedestrianWalkersForTest(unsigned char* exeBase, __int64 manager)
{
    return ScrubDeletedPedestrianWalkersForWorld(exeBase, manager);
}

bool RoadSync_TestShortPedDemolishOccupantMask(bool simulateSegmentDeleted)
{
    std::vector<BYTE> mgrBuf(0x800u, 0);
    std::vector<BYTE> nodeBuf(0x100u, 0);
    std::vector<BYTE> crossNodeBuf(0x100u, 0);
    std::vector<BYTE> shortSegBuf(0x180u, 0);
    std::vector<BYTE> longSegBuf(0x180u, 0);
    std::vector<BYTE> crossSegBuf(0x180u, 0);
    std::vector<BYTE> occ0Buf(0x900u, 0);
    std::vector<BYTE> occ1Buf(0x900u, 0);
    std::vector<RoadSyncPoint> ptsBuf(16u);

    const __int64 mgr = reinterpret_cast<__int64>(mgrBuf.data());
    const __int64 node = reinterpret_cast<__int64>(nodeBuf.data());
    const __int64 crossNode = reinterpret_cast<__int64>(crossNodeBuf.data());
    const __int64 shortSeg = reinterpret_cast<__int64>(shortSegBuf.data());
    const __int64 longSeg = reinterpret_cast<__int64>(longSegBuf.data());
    const __int64 crossSeg = reinterpret_cast<__int64>(crossSegBuf.data());
    const uintptr_t occ0 = reinterpret_cast<uintptr_t>(occ0Buf.data());
    const uintptr_t occ1 = reinterpret_cast<uintptr_t>(occ1Buf.data());

    // Both <7-pt (shortSeg, 6 pts) and >=7-pt (longSeg, 7 pts) pedestrian segments plus
    // [node + 0xD0..0xD8) crossing segments must mask transient occupants during lockstep demolish.
    *(__int64*)(shortSeg + SEG_POINTS_BEGIN_OFFSET) = reinterpret_cast<__int64>(ptsBuf.data());
    *(__int64*)(shortSeg + SEG_POINTS_END_OFFSET) = reinterpret_cast<__int64>(ptsBuf.data() + 6);
    *(__int64*)(longSeg + SEG_POINTS_BEGIN_OFFSET) = reinterpret_cast<__int64>(ptsBuf.data());
    *(__int64*)(longSeg + SEG_POINTS_END_OFFSET) = reinterpret_cast<__int64>(ptsBuf.data() + 7);

    uintptr_t shortOccVec[2] = { occ0, occ1 };
    uintptr_t longOccVec[1] = { occ0 };
    uintptr_t crossOccVec[1] = { occ1 };
    *(uintptr_t**)(shortSeg + SEG_OCCUPANTS_BEGIN_OFFSET) = shortOccVec;
    *(uintptr_t**)(shortSeg + SEG_OCCUPANTS_END_OFFSET) = shortOccVec + 2;
    *(uintptr_t**)(longSeg + SEG_OCCUPANTS_BEGIN_OFFSET) = longOccVec;
    *(uintptr_t**)(longSeg + SEG_OCCUPANTS_END_OFFSET) = longOccVec + 1;
    *(uintptr_t**)(crossSeg + SEG_OCCUPANTS_BEGIN_OFFSET) = crossOccVec;
    *(uintptr_t**)(crossSeg + SEG_OCCUPANTS_END_OFFSET) = crossOccVec + 1;

    uintptr_t occ0PathVec[3] = { (uintptr_t)longSeg, (uintptr_t)shortSeg, (uintptr_t)node };
    uintptr_t occ1PathVec[2] = { (uintptr_t)shortSeg, (uintptr_t)crossSeg };
    *(uintptr_t**)(occ0 + OCC_PATH_SEGS_BEGIN_OFFSET) = occ0PathVec;
    *(uintptr_t**)(occ0 + OCC_PATH_SEGS_END_OFFSET) = occ0PathVec + 3;
    *(uintptr_t**)(occ1 + OCC_PATH_SEGS_BEGIN_OFFSET) = occ1PathVec;
    *(uintptr_t**)(occ1 + OCC_PATH_SEGS_END_OFFSET) = occ1PathVec + 2;

    __int64 mgrSegs[2] = { shortSeg, longSeg };
    __int64 crossSegs[1] = { crossSeg };
    *(__int64**)(mgr + MGR_SEGMENTS_BEGIN_OFFSET) = mgrSegs;
    *(__int64**)(mgr + MGR_SEGMENTS_END_OFFSET) = mgrSegs + 2;
    *(__int64**)(node + NODE_ATTACHED_SEGS_BEGIN_OFFSET) = mgrSegs;
    *(__int64**)(node + NODE_ATTACHED_SEGS_END_OFFSET) = mgrSegs + 2;
    *(__int64*)(mgr + MGR_UPG_NODE_OFFSET) = node;

    SavedPedOccupantSlice saved[6] = {};
    if (MaskPedestrianDemolishOccupants(0, mgr, ROAD_SYNC_CATEGORY_ROAD, saved, 6) != 0) return false;

    *(__int64**)(crossNode + NODE_ATTACHED_SEGS_BEGIN_OFFSET) = crossSegs;
    *(__int64**)(crossNode + NODE_ATTACHED_SEGS_END_OFFSET) = crossSegs + 1;
    *(__int64*)(node + NODE_CROSSING_OFFSET) = crossNode;
    // Also populate an unrelated pointer at +0xD8 close to crossNode to prove it is never misread as a vector end
    *(__int64*)(node + NODE_CROSSING_OFFSET + 8u) = crossNode + 16;
    const int masked = MaskPedestrianDemolishOccupants(0, mgr, ROAD_SYNC_CATEGORY_PEDESTRIAN, saved, 6);
    if (masked != 3) return false;
    if (*(const uintptr_t*)(shortSeg + SEG_OCCUPANTS_END_OFFSET) !=
        *(const uintptr_t*)(shortSeg + SEG_OCCUPANTS_BEGIN_OFFSET)) {
        return false;
    }
    if (*(const uintptr_t*)(longSeg + SEG_OCCUPANTS_END_OFFSET) !=
        *(const uintptr_t*)(longSeg + SEG_OCCUPANTS_BEGIN_OFFSET)) {
        return false;
    }
    if (*(const uintptr_t*)(crossSeg + SEG_OCCUPANTS_END_OFFSET) !=
        *(const uintptr_t*)(crossSeg + SEG_OCCUPANTS_BEGIN_OFFSET)) {
        return false;
    }

    if (!simulateSegmentDeleted) {
        RestoreLivePedestrianDemolishOccupants(mgr, saved, masked);
        return *(const uintptr_t**)(shortSeg + SEG_OCCUPANTS_END_OFFSET) == shortOccVec + 2 &&
               *(const uintptr_t**)(longSeg + SEG_OCCUPANTS_END_OFFSET) == longOccVec + 1 &&
               *(const uintptr_t**)(crossSeg + SEG_OCCUPANTS_END_OFFSET) == crossOccVec + 1 &&
               *(const uintptr_t**)(occ0 + OCC_PATH_SEGS_END_OFFSET) == occ0PathVec + 3 &&
               *(const uintptr_t**)(occ1 + OCC_PATH_SEGS_END_OFFSET) == occ1PathVec + 2;
    }

    // Simulate commit() deleting & freeing shortSeg while keeping longSeg and foreign crossSeg alive.
    __int64 keptSegs[1] = { longSeg };
    *(__int64**)(mgr + MGR_SEGMENTS_BEGIN_OFFSET) = keptSegs;
    *(__int64**)(mgr + MGR_SEGMENTS_END_OFFSET) = keptSegs + 1;
    memset(shortSegBuf.data(), 0xDD, shortSegBuf.size());

    RestoreLivePedestrianDemolishOccupants(mgr, saved, masked);
    if (shortSegBuf[SEG_OCCUPANTS_END_OFFSET] != 0xDDu) return false;
    if (*(const uintptr_t**)(longSeg + SEG_OCCUPANTS_END_OFFSET) != longOccVec + 1) return false;
    if (*(const uintptr_t**)(crossSeg + SEG_OCCUPANTS_END_OFFSET) != crossOccVec + 1) return false;
    if (*(const uintptr_t**)(occ0 + OCC_PATH_SEGS_END_OFFSET) != occ0PathVec + 2) return false;
    if (occ0PathVec[0] != (uintptr_t)longSeg || occ0PathVec[1] != (uintptr_t)node) return false;
    return *(const uintptr_t**)(occ1 + OCC_PATH_SEGS_END_OFFSET) == occ1PathVec + 1 &&
           occ1PathVec[0] == (uintptr_t)crossSeg;
}

bool RoadSync_TestDidDemolishCommitRemove()
{
    static const unsigned char kFakePrologue[16] = {
        0x48, 0x8B, 0xC4, 0x55, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0xC3, 0, 0, 0, 0, 0
    };
    RoadCommitFn realCommit = reinterpret_cast<RoadCommitFn>(const_cast<unsigned char*>(kFakePrologue));

    std::vector<BYTE> mgrBuf(0x800u, 0);
    std::vector<BYTE> seg0Buf(0x80u, 0);
    std::vector<BYTE> seg1Buf(0x80u, 0);
    std::vector<BYTE> node0Buf(0x40u, 0);
    std::vector<BYTE> node1Buf(0x40u, 0);
    std::vector<RoadSyncPoint> ptsBuf(12u);

    const __int64 mgr = reinterpret_cast<__int64>(mgrBuf.data());
    const __int64 seg0 = reinterpret_cast<__int64>(seg0Buf.data());
    const __int64 seg1 = reinterpret_cast<__int64>(seg1Buf.data());
    *(__int64*)(seg0 + SEG_POINTS_BEGIN_OFFSET) = reinterpret_cast<__int64>(ptsBuf.data());
    *(__int64*)(seg0 + SEG_POINTS_END_OFFSET) = reinterpret_cast<__int64>(ptsBuf.data() + 10);

    __int64 segs[2] = { seg0, seg1 };
    __int64 nodes[2] = { reinterpret_cast<__int64>(node0Buf.data()),
                         reinterpret_cast<__int64>(node1Buf.data()) };
    *(__int64**)(mgr + MGR_SEGMENTS_BEGIN_OFFSET) = segs;
    *(__int64**)(mgr + MGR_SEGMENTS_END_OFFSET) = segs + 2;
    *(__int64**)(mgr + NET_NODES_OFFSET) = nodes;
    *(__int64**)(mgr + NET_NODES_OFFSET + 8) = nodes + 2;

    ManagerDemolishTopology before = {};
    ManagerDemolishTopology same = {};
    MeasureManagerDemolishTopology(mgr, &before);
    MeasureManagerDemolishTopology(mgr, &same);
    if (DidDemolishCommitRemove(mgr, realCommit, before, same)) return false;

    // 1. Shortening interior points (10 -> 7) with identical seg/node counts -> removed == true
    *(__int64*)(seg0 + SEG_POINTS_END_OFFSET) = reinterpret_cast<__int64>(ptsBuf.data() + 7);
    ManagerDemolishTopology shortened = {};
    MeasureManagerDemolishTopology(mgr, &shortened);
    if (!DidDemolishCommitRemove(mgr, realCommit, before, shortened)) return false;
    *(__int64*)(seg0 + SEG_POINTS_END_OFFSET) = reinterpret_cast<__int64>(ptsBuf.data() + 10);

    // 2. Removing a segment (2 -> 1) -> removed == true
    *(__int64**)(mgr + MGR_SEGMENTS_END_OFFSET) = segs + 1;
    ManagerDemolishTopology fewerSegs = {};
    MeasureManagerDemolishTopology(mgr, &fewerSegs);
    if (!DidDemolishCommitRemove(mgr, realCommit, before, fewerSegs)) return false;
    *(__int64**)(mgr + MGR_SEGMENTS_END_OFFSET) = segs + 2;

    // 3. Removing a node (2 -> 1) -> removed == true
    *(__int64**)(mgr + NET_NODES_OFFSET + 8) = nodes + 1;
    ManagerDemolishTopology fewerNodes = {};
    MeasureManagerDemolishTopology(mgr, &fewerNodes);
    return DidDemolishCommitRemove(mgr, realCommit, before, fewerNodes);
}

static bool ApplyDemolishInner(const RoadSyncDemolishMsg& m, bool* outRemoved)
{
    *outRemoved = false;
    int engineRs = 0, engineRe = 0, rs = 0, re = 0;
    bool adopted = false, viaNode = false, direct = false, hoverNodeDirect = false;
    unsigned char gate = 0;
    bool hasStartNode = false, hasEndNode = false;
    const RoadSyncCategoryInfo* info = RoadSync_GetCategoryInfo(m.category);
    if (!info || !info->enabled) {
        Logf("republicmp  ROAD_SYNC: refusing demolish category=%d", m.category);
        return false;
    }
    __int64 thisPtr = GetWorldThisPtr();
    if (!Determinism_IsActive() && ToolWrapperGuardBusy(thisPtr)) return false;

    unsigned char* lmbHeld = (unsigned char*)((uintptr_t)g_exe + LMB_HELD_RVA);
    unsigned char* lmbJustPressed = (unsigned char*)((uintptr_t)g_exe + LMB_JUST_PRESSED_RVA);
    Fcaf0Fn fcaf0 = (Fcaf0Fn)((uintptr_t)g_exe + FCAF0_RVA);
    RoadCommitFn commit = g_origRoadCommit ? g_origRoadCommit : (RoadCommitFn)((uintptr_t)g_exe + COMMIT_RVA);

    bool threw = false;
    InterlockedIncrement(&g_applyingSegment);
    bool foreignReplay = !Determinism_IsActive();
    if (foreignReplay) TerrainSync_BeginForeignReplay();
    DiagLog_BeginSafeSeh();
    __try {
        __int64 manager = *(__int64*)(thisPtr + info->managerOffset);
        if (manager) {
            int demType = (m.demolishType >= 100 || m.demolishType == -20) ? m.demolishType : ROAD_DEMOLISH_TYPE;
            BuildMode savedMode = BuildMode_Read();
            float* cursor = (float*)(thisPtr + CURSOR_X_OFFSET);
            float savedCursor[3] = { cursor[0], cursor[1], cursor[2] };
            SavedManagerDragState savedDrag = {};
            RoadReplayInputGuard inputGuard = {};
            __try {
                ApplyRoadReplayInputGuard((uintptr_t)g_exe, thisPtr, m.cursor, &inputGuard);
                if (*(unsigned char*)(thisPtr + TOOL_DRAG_ACTIVE_OFFSET) != 0)
                    SaveManagerDragState(thisPtr, manager, &savedDrag, info->name);
                // Always reset manager state before demolish so Host and Client start from
                // identical fresh drag nodes (never mutating a real network node via SetNodePos
                // or inheriting stale upgrade/demolish fields such as +0x394 != -1).
                ResetManagerDragState(manager);
                EmptyAllManagersShortlists(thisPtr);
                *(unsigned char*)(thisPtr + TOOL_DRAG_ACTIVE_OFFSET) = 0;
                BuildMode_Write(m.mode);
                ClearWorldToolDragScratch(thisPtr);
                ClearHoveredPort();
                HoverGlobals_Clear();
                __int64 resolvedHoverEdge = 0;
                __int64 resolvedHoverNode = g_applyHover ? ApplyHoverRefs(manager, *g_applyHover, &resolvedHoverEdge) : 0;
                *lmbHeld = 0;
                *lmbJustPressed = 0;
                cursor[0] = m.cursor[0]; cursor[1] = m.cursor[1]; cursor[2] = m.cursor[2];
                if (g_applyHover && g_applyHover->nodeKind != 0 && resolvedHoverNode == 0 && resolvedHoverEdge == 0) {
                    Logf("republicmp  ROAD_SYNC:   hover demolition aborted: carried node missing locally (refusing blind cursor cut)");
                } else {
                    EnsureDragNode(manager, MGR_START_NODE_OFFSET);
                    EnsureDragNode(manager, MGR_END_NODE_OFFSET);
                    SetNodePos(*(__int64*)(manager + MGR_START_NODE_OFFSET), m.cursor);
                    SetNodePos(*(__int64*)(manager + MGR_END_NODE_OFFSET), m.cursor);
                    ClearManagerUpgradeDemolishState(manager);
                    SafeCallManagerReset(manager);
                    float c[3] = { m.cursor[0], m.cursor[1], m.cursor[2] };
                    fcaf0(manager, c, demType, 0, 0, 0, 0, 0, 0, 0);
                    TryArmDemolishFallback(manager, m, demType, resolvedHoverNode, resolvedHoverEdge,
                                           fcaf0, &viaNode, &direct, &hoverNodeDirect);
                    gate = *(unsigned char*)(manager + MGR_UPG_GATE_OFFSET);
                    hasStartNode = (*(__int64*)(manager + MGR_START_NODE_OFFSET) != 0);
                    hasEndNode = (*(__int64*)(manager + MGR_END_NODE_OFFSET) != 0);
                    if (gate != 0) {
                        adopted = AdoptSenderRange(manager, m, &engineRs, &engineRe, &rs, &re);
                        if ((viaNode || direct) && m.hasRange) {
                            __int64 seg = *(__int64*)(manager + MGR_UPG_SEGMENT_OFFSET);
                            if (seg) {
                                const float* n0 = (const float*)(*(__int64*)(seg + SEG_NODE0_OFFSET) + NODE_POS_OFFSET);
                                const float* n1 = (const float*)(*(__int64*)(seg + SEG_NODE1_OFFSET) + NODE_POS_OFFSET);
                                const RoadSyncPoint* pb = *(const RoadSyncPoint**)(seg + SEG_POINTS_BEGIN_OFFSET);
                                const RoadSyncPoint* pe = *(const RoadSyncPoint**)(seg + SEG_POINTS_END_OFFSET);
                                Logf("republicmp  ROAD_SYNC:   fallback segment (%.2f,%.2f,%.2f)-(%.2f,%.2f,%.2f) %d point(s), cut (%d,%d); sender's piece (%.2f,%.2f,%.2f)-(%.2f,%.2f,%.2f)",
                                     n0[0], n0[1], n0[2], n1[0], n1[1], n1[2], (pb && pe > pb) ? (int)(pe - pb) : 0,
                                     *(int*)(manager + MGR_UPG_RANGE_START_OFFSET), *(int*)(manager + MGR_UPG_RANGE_END_OFFSET),
                                     m.rangeA[0], m.rangeA[1], m.rangeA[2], m.rangeB[0], m.rangeB[1], m.rangeB[2]);
                            }
                        }
                        if (ShouldCommitDemolish(m.hasRange != 0, adopted, hoverNodeDirect)) {
                            ManagerDemolishTopology topoBefore = {};
                            ManagerDemolishTopology topoAfter = {};
                            int savedPedOccCount = 0;
                            uintptr_t savedWalkersBeg = 0, savedWalkersEnd = 0;
                            bool walkersMasked = false;
                            MeasureManagerDemolishTopology(manager, &topoBefore);
                            *(int*)(manager + MGR_UPG_OLD_TYPE_OFFSET) = -1;
                            memset(g_savedPedOccScratch, 0, sizeof(g_savedPedOccScratch));
                            savedPedOccCount = MaskPedestrianDemolishOccupants(
                                thisPtr, manager, m.category, g_savedPedOccScratch, MAX_MASKED_PED_SEGS);
                            if (m.category == ROAD_SYNC_CATEGORY_PEDESTRIAN) {
                                walkersMasked = MaskActiveWalkersForPedDemolishLeaf(
                                    g_exeBase, &savedWalkersBeg, &savedWalkersEnd);
                            }
                            __try {
                                commit(manager, 0, 0, 0, 0, 0, 0);
                            } __finally {
                                if (walkersMasked) {
                                    RestoreActiveWalkersAfterPedDemolishLeaf(
                                        g_exeBase, savedWalkersBeg, savedWalkersEnd);
                                }
                                RestoreLivePedestrianDemolishOccupants(manager, g_savedPedOccScratch, savedPedOccCount);
                            }
                            MeasureManagerDemolishTopology(manager, &topoAfter);
                            const bool topoChanged = HasDemolishTopologyChanged(topoBefore, topoAfter);
                            if (m.category == ROAD_SYNC_CATEGORY_PEDESTRIAN && topoChanged) {
                                (void)ScrubDeletedPedestrianWalkersForWorld(g_exeBase, manager);
                            }
                            *outRemoved = DidDemolishCommitRemove(manager, commit, topoBefore, topoAfter);
                        }
                    }
                    ResetManagerDragState(manager);
                    if (*outRemoved) {
                        EmptyAllManagersShortlists(thisPtr);
                    }
                }
            } __finally {
                RestoreManagerDragState(thisPtr, manager, &savedDrag);
                BuildMode_Write(savedMode);
                HoverGlobals_Clear(); // the hovered node may be gone now
                RestoreRoadReplayInputGuard((uintptr_t)g_exe, thisPtr, &inputGuard);
                cursor[0] = savedCursor[0]; cursor[1] = savedCursor[1]; cursor[2] = savedCursor[2];
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        threw = true;
    }
    DiagLog_EndSafeSeh();
    if (foreignReplay) TerrainSync_EndForeignReplay();
    InterlockedDecrement(&g_applyingSegment);
    if (threw) Logf("republicmp  ROAD_SYNC: <exception applying demolish>");
    else if (*outRemoved) {
        if (hoverNodeDirect)
            Logf("republicmp  ROAD_SYNC:   hover-only node not armed by fcaf0 - armed directly on node");
        else if (direct)
            Logf("republicmp  ROAD_SYNC:   not picked at the cursor or its nodes - armed directly on the piece");
        else if (viaNode)
            Logf("republicmp  ROAD_SYNC:   nothing picked at the cursor - armed through the piece's node");
        if (!m.hasRange)
            Logf("republicmp  ROAD_SYNC:   range (%d,%d) chosen here (sender sent no range)", engineRs, engineRe);
        else if (!adopted)
            Logf("republicmp  ROAD_SYNC:   sender's range is not on the segment here - kept this engine's (%d,%d)",
                 engineRs, engineRe);
        else if (rs != engineRs || re != engineRe)
            Logf("republicmp  ROAD_SYNC:   range (%d,%d) -> sender's (%d,%d)", engineRs, engineRe, rs, re);
        else
            Logf("republicmp  ROAD_SYNC:   range (%d,%d) = sender's", rs, re);
    } else {
        Logf("republicmp  ROAD_SYNC:   demolish NOT armed/removed: cat=%s hasRange=%d gate=%u viaNode=%d direct=%d hoverNodeDirect=%d adopted=%d hasStartNode=%d hasEndNode=%d",
             info->name, (int)m.hasRange, (unsigned)gate, (int)viaNode, (int)direct,
             (int)hoverNodeDirect, (int)adopted, (int)hasStartNode, (int)hasEndNode);
    }
    return !threw;
}

static void SendAck(int seq, int category, bool success, int attempts);

// Multi-segment demolish: each whole segment found here by its nodes is
// demolished on its own - cursor on its middle, range node to node.
static bool ApplyDemolishPieces(const RoadSyncDemolishMsg& m, bool* outRemoved)
{
    *outRemoved = false;
    const RoadSyncCategoryInfo* info = RoadSync_GetCategoryInfo(m.category);
    if (!info || !info->enabled) return false;
    bool ok = true;
    for (int i = 0; i < m.pieceCount && i < ROAD_SYNC_MAX_DEMOLISH_PIECES; i++) {
        RoadSyncDemolishMsg one = {};
        one.seq = m.seq;
        one.category = m.category;
        one.demolishType = m.demolishType;
        one.mode = m.mode;
        bool found = false;
        __try {
            __int64 manager = *(__int64*)(GetWorldThisPtr() + info->managerOffset);
            bool reversed = false;
            __int64 seg = manager ? FindLocalSegment(manager, m.pieces[i], &reversed) : 0;
            if (seg) {
                const RoadSyncPoint* pts = *(const RoadSyncPoint**)(seg + SEG_POINTS_BEGIN_OFFSET);
                const RoadSyncPoint* pend = *(const RoadSyncPoint**)(seg + SEG_POINTS_END_OFFSET);
                int count = (pts && pend > pts) ? (int)(pend - pts) : 0;
                const float* n0 = (const float*)(*(__int64*)(seg + SEG_NODE0_OFFSET) + NODE_POS_OFFSET);
                const float* n1 = (const float*)(*(__int64*)(seg + SEG_NODE1_OFFSET) + NODE_POS_OFFSET);
                if (count > 0) memcpy(one.cursor, pts[count / 2].pos, 12);
                else for (int k = 0; k < 3; k++) one.cursor[k] = (n0[k] + n1[k]) * 0.5f;
                memcpy(one.rangeA, n0, 12);
                memcpy(one.rangeB, n1, 12);
                one.hasRange = 1;
                found = true;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        if (!found) {
            Logf("republicmp  ROAD_SYNC:   demolish piece %d: no local segment (start=(%.2f,%.2f,%.2f) end=(%.2f,%.2f,%.2f) points=%d)",
                 i, m.pieces[i].segStart[0], m.pieces[i].segStart[1], m.pieces[i].segStart[2],
                 m.pieces[i].segEnd[0], m.pieces[i].segEnd[1], m.pieces[i].segEnd[2], m.pieces[i].segPointCount);
            continue;
        }
        bool removed = false;
        if (!ApplyDemolish(one, &removed)) ok = false;
        if (removed) *outRemoved = true;
    }
    return ok;
}

// True if the piece the sender demolished is still in this network's
// committed edges.
// The local segment of the piece the sender demolished, or 0 if it is gone.
static __int64 FindDemolishPiece(const RoadSyncDemolishMsg& m)
{
    const RoadSyncCategoryInfo* info = RoadSync_GetCategoryInfo(m.category);
    if (!info) return 0;
    __try {
        __int64 manager = *(__int64*)(GetWorldThisPtr() + info->managerOffset);
        if (!manager) return 0;
        if (m.pieceCount > 0) {
            for (int i = 0; i < m.pieceCount && i < ROAD_SYNC_MAX_DEMOLISH_PIECES; i++) {
                bool reversed = false;
                __int64 seg = FindLocalSegment(manager, m.pieces[i], &reversed);
                if (seg) return seg;
            }
            return 0;
        }
        return m.hasRange ? FindSegmentWithRange(manager, m.rangeA, m.rangeB) : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static bool DemolishPieceStillHere(const RoadSyncDemolishMsg& m)
{
    return FindDemolishPiece(m) != 0;
}

// The building a segment belongs to (segment +0x138, e.g. the building whose
// access road it is). The demolish tool skips a segment whose owner is being
// demolished (owner +0xea8 set - fcaf0 at 0x4FE0B3): a piece next to a
// building the other PC is still pulling down cannot be picked until that
// demolition is over. Fills owner details for the log.
#define OWNER_DEMOLISHING_OFFSET 0xea8
#define OWNER_PROGRESS_OFFSET 0x604
#define OWNER_POS_OFFSET 0x350

struct PieceOwner {
    bool has;
    bool demolishing;
    float pos[3];
    float progress;
};

// One line with a segment's state words, to compare a piece the demolish
// tool will not pick with one it does.
static void LogSegmentState(const char* what, __int64 seg)
{
    __try {
        Logf("republicmp  ROAD_SYNC:   %s: type %d variant %d +128=%d +129=%d planned(+140)=%d kind(+12c)=%d owner(+138)=%p points=%d",
             what, *(int*)(seg + 0x120), *(int*)(seg + 0x124), (int)*(unsigned char*)(seg + 0x128),
             (int)*(unsigned char*)(seg + 0x129), (int)*(unsigned char*)(seg + 0x140), *(int*)(seg + 0x12c),
             *(void**)(seg + 0x138),
             (int)((*(__int64*)(seg + SEG_POINTS_END_OFFSET) - *(__int64*)(seg + SEG_POINTS_BEGIN_OFFSET)) / 0x18));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

static PieceOwner ReadPieceOwner(__int64 seg)
{
    PieceOwner o = {};
    __try {
        __int64 owner = seg ? *(__int64*)(seg + SEG_OWNER_OFFSET) : 0;
        if (!owner) return o;
        o.has = true;
        o.demolishing = *(unsigned char*)(owner + OWNER_DEMOLISHING_OFFSET) != 0;
        memcpy(o.pos, (const float*)(owner + OWNER_POS_OFFSET), 12);
        o.progress = *(float*)(owner + OWNER_PROGRESS_OFFSET);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        o.has = false;
    }
    return o;
}

// Outcome of one try at a remote demolition.
enum DemolishOutcome {
    DEMOLISH_DONE,       // removed, gone already, or failed - acked
    DEMOLISH_RETRY,      // not picked although still here - try again shortly
    DEMOLISH_WAIT_OWNER  // its building is still being demolished here - wait for that
};

// DEMOLISH_RETRY: in a batch of demolitions the neighbouring one, applied in
// the same frame, has just changed the junction, and the game settles it
// only in its next frame. DEMOLISH_WAIT_OWNER: see ReadPieceOwner.
static DemolishOutcome ApplyDemolishAndAck(const RoadSyncDemolishMsg& m, bool lastTry, bool ownerWaitOver)
{
    bool removed = false;
    bool ok = m.pieceCount > 0 ? ApplyDemolishPieces(m, &removed) : ApplyDemolish(m, &removed);
    const char* result;
    bool success;
    if (!ok) {
        result = "FAILED";
        success = false;
    } else if (removed) {
        result = "removed";
        success = true;
    } else if (!DemolishPieceStillHere(m)) {
        result = "already gone here";
        success = true;
    } else {
        PieceOwner owner = ReadPieceOwner(FindDemolishPiece(m));
        if (owner.demolishing && !ownerWaitOver) {
            if (!lastTry) // logged once, on the first try
                Logf("republicmp  ROAD_SYNC: demolish seq=%d %s at (%.2f,%.2f,%.2f) - its building at (%.1f,%.1f) is still being demolished here - waiting for it",
                     m.seq, CategoryName(m.category), m.cursor[0], m.cursor[1], m.cursor[2], owner.pos[0], owner.pos[2]);
            return DEMOLISH_WAIT_OWNER;
        }
        if (!lastTry) {
            Logf("republicmp  ROAD_SYNC: demolish seq=%d %s at (%.2f,%.2f,%.2f) - not picked, the piece is still here - trying again",
                 m.seq, CategoryName(m.category), m.cursor[0], m.cursor[1], m.cursor[2]);
            return DEMOLISH_RETRY;
        }
        LogSegmentState("the piece", FindDemolishPiece(m));
        if (owner.has)
            Logf("republicmp  ROAD_SYNC:   the piece belongs to a building at (%.1f,%.1f): %s, progress %.2f",
                 owner.pos[0], owner.pos[2], owner.demolishing ? "still being demolished" : "not being demolished",
                 owner.progress);
        result = "NOT removed - the piece is still here";
        success = false;
    }
    Logf("republicmp  ROAD_SYNC: demolish seq=%d %s at (%.2f,%.2f,%.2f) - %s", m.seq, CategoryName(m.category),
         m.cursor[0], m.cursor[1], m.cursor[2], result);
    SendAck(m.seq, m.category, success, 1);
    return DEMOLISH_DONE;
}

bool RoadSync_SegmentExists(const RoadSyncSegment& seg)
{
    return SegmentBetweenNodesExists(seg);
}

bool RoadSync_ApplySegmentForBuild(const RoadSyncSegment& seg)
{
    if (SegmentBetweenNodesExists(seg)) {
        Logf("republicmp  ROAD_SYNC: access road %s already exists here - skipped", CategoryName(seg.category));
        return true;
    }
    bool accepted = false;
    ApplySegment(seg, &accepted);
    return accepted;
}

// ---------------------------------------------------------------------------
// Connection
// ---------------------------------------------------------------------------

// One queued/received unit of work; segments and upgrades share one ordered
// stream so an upgrade never overtakes the segment it re-types.
struct RoadSyncItem {
    int tag; // ROAD_SYNC_WIRE_SEGMENT, _UPGRADE, _DEMOLISH or _DIRECTION
    RoadSyncMsg seg;
    RoadSyncUpgradeMsg up;
    RoadSyncDemolishMsg dem;
    RoadSyncDirectionMsg dir;
    RoadSyncPlanStartMsg plan;
    RoadSyncGroupToolMsg group;
    int attempts;                // demolish: tries so far
    unsigned long long notBeforeMs; // demolish: GetTickCount64() of the next try
    unsigned long long waitSinceMs; // demolish: waiting for its building's demolition since
};

#define DEMOLISH_MAX_ATTEMPTS 4
#define DEMOLISH_RETRY_MS 250
// A piece whose building is still being demolished here waits aside (the
// queue goes on), checked every DEMOLISH_OWNER_POLL_MS for up to
// DEMOLISH_OWNER_WAIT_MS - the other PC's demolition sites work at their
// own pace.
#define DEMOLISH_OWNER_POLL_MS 1000
#define DEMOLISH_OWNER_WAIT_MS 180000
static std::vector<RoadSyncItem> g_waitingDemolish;

static volatile bool g_connected = false;
static volatile bool g_connecting = false;
// Set by Reset to abandon a pending accept/connect (polled every ~200ms).
static volatile bool g_cancelConnect = false;
static volatile bool g_isHost = false;
static SOCKET g_sock = INVALID_SOCKET;
static HANDLE g_recvThread = nullptr;
static HANDLE g_workerThread = nullptr;
static char g_targetIp[64] = ROAD_SYNC_TEST_HOST_IP;
static std::vector<RoadSyncItem> g_incoming;          // receive thread -> game thread
static std::vector<RoadSyncAckMsg> g_incomingAcks;    // receive thread -> game thread
static volatile LONG g_incomingQueuedCount = 0;

static void PushIncomingItemLocked(const RoadSyncItem& item)
{
    EnterCriticalSection(&g_queueLock);
    g_incoming.push_back(item);
    InterlockedIncrement(&g_incomingQueuedCount);
    LeaveCriticalSection(&g_queueLock);
}

static void PushIncomingAckLocked(const RoadSyncAckMsg& ack)
{
    EnterCriticalSection(&g_queueLock);
    g_incomingAcks.push_back(ack);
    InterlockedIncrement(&g_incomingQueuedCount);
    LeaveCriticalSection(&g_queueLock);
}

static void CloseConnection()
{
    g_connected = false;
    NetworkCloseSocket(g_sock);
    g_sock = INVALID_SOCKET;
    NetworkJoinAndCloseThread(&g_recvThread);
}

static bool SendEnvelope(int tag, const void* payload, size_t payloadSize)
{
    if (!NetworkSendExact(g_sock, &tag, sizeof(tag))) return false;
    return NetworkSendExact(g_sock, payload, payloadSize);
}

static void LogSegmentPoints(const char* label, int seq, const RoadSyncSegment& seg)
{
#if ROAD_SYNC_VERBOSE_LOG
    for (int i = 0; i < seg.pointCount; i++) {
        Logf("republicmp  ROAD_SYNC:   %s[seq=%d][%d] x=%.9g y=%.9g z=%.9g", label, seq, i,
             seg.points[i].pos[0], seg.points[i].pos[1], seg.points[i].pos[2]);
    }
#else
    (void)label; (void)seq; (void)seg;
#endif
}

// Receives tagged payloads and hands them to the game thread.
static DWORD WINAPI ReceiveLoopThread(LPVOID)
{
    while (g_connected) {
        int tag = 0;
        if (!NetworkRecvExact(g_sock, &tag, sizeof(tag))) {
            RoadSyncStatus("[ROAD_SYNC] connection lost");
            CloseConnection();
            break;
        }

        if (tag == ROAD_SYNC_WIRE_SEGMENT || tag == ROAD_SYNC_WIRE_UPGRADE) {
            RoadSyncItem* item = new RoadSyncItem(); // ~50KB, keep it off the thread stack
            item->tag = tag;
            bool ok, badCount = false;
            if (tag == ROAD_SYNC_WIRE_SEGMENT) {
                // Header, then exactly pointCount points (see road_sync.h).
                ok = NetworkRecvExact(g_sock, &item->seg, ROAD_SYNC_MSG_HEADER_BYTES);
                if (ok && !RoadSync_PointCountValid(item->seg.seg.pointCount)) badCount = true;
                else if (ok && item->seg.seg.pointCount > 0)
                    ok = NetworkRecvExact(g_sock, item->seg.seg.points, RoadSync_PointBytes(item->seg.seg.pointCount));
            } else {
                ok = NetworkRecvExact(g_sock, &item->up, sizeof(item->up));
            }
            if (badCount) {
                // The next message starts after the points - with a bad count
                // there is no telling where, so the stream cannot go on.
                Logf("republicmp  ROAD_SYNC: received segment with bad pointCount=%d - dropping the connection",
                     item->seg.seg.pointCount);
                delete item;
                RoadSyncStatus("[ROAD_SYNC] bad segment on the wire, dropping connection");
                CloseConnection();
                break;
            }
            if (!ok) {
                delete item;
                RoadSyncStatus("[ROAD_SYNC] connection lost");
                CloseConnection();
                break;
            }

            if (tag == ROAD_SYNC_WIRE_SEGMENT) {
                const RoadSyncSegment& seg = item->seg.seg;
                Logf("republicmp  ROAD_SYNC: received seq=%d %s type=%d variant=%d points=%d",
                     item->seg.seq, CategoryName(seg.category), seg.typeId, seg.variant, seg.pointCount);
                LogSegmentPoints("recv", item->seg.seq, seg);
            } else {
                Logf("republicmp  ROAD_SYNC: received upgrade seq=%d %s type=%d variant=%d pieces=%d",
                     item->up.seq, CategoryName(item->up.category), item->up.newType, item->up.newVariant, item->up.pieceCount);
            }

            PushIncomingItemLocked(*item);
            delete item;
        } else if (tag == ROAD_SYNC_WIRE_DEMOLISH) {
            RoadSyncItem* item = new RoadSyncItem();
            item->tag = tag;
            if (!NetworkRecvExact(g_sock, &item->dem, sizeof(item->dem))) {
                delete item;
                RoadSyncStatus("[ROAD_SYNC] connection lost");
                CloseConnection();
                break;
            }
            Logf("republicmp  ROAD_SYNC: received demolish seq=%d %s at (%.2f,%.2f,%.2f)", item->dem.seq,
                 CategoryName(item->dem.category), item->dem.cursor[0], item->dem.cursor[1], item->dem.cursor[2]);
            PushIncomingItemLocked(*item);
            delete item;
        } else if (tag == ROAD_SYNC_WIRE_PLAN_START) {
            RoadSyncItem* item = new RoadSyncItem();
            item->tag = tag;
            if (!NetworkRecvExact(g_sock, &item->plan, sizeof(item->plan))) {
                delete item;
                RoadSyncStatus("[ROAD_SYNC] connection lost");
                CloseConnection();
                break;
            }
            Logf("republicmp  ROAD_SYNC: received plan start seq=%d %s", item->plan.seq, CategoryName(item->plan.category));
            PushIncomingItemLocked(*item);
            delete item;
        } else if (tag == ROAD_SYNC_WIRE_GROUP_TOOL) {
            RoadSyncItem* item = new RoadSyncItem();
            item->tag = tag;
            if (!NetworkRecvExact(g_sock, &item->group, sizeof(item->group))) {
                delete item;
                RoadSyncStatus("[ROAD_SYNC] connection lost");
                CloseConnection();
                break;
            }
            Logf("republicmp  ROAD_SYNC: received group tool seq=%d mode %d", item->group.seq, item->group.mode);
            PushIncomingItemLocked(*item);
            delete item;
        } else if (tag == ROAD_SYNC_WIRE_DIRECTION) {
            RoadSyncItem* item = new RoadSyncItem();
            item->tag = tag;
            if (!NetworkRecvExact(g_sock, &item->dir, sizeof(item->dir))) {
                delete item;
                RoadSyncStatus("[ROAD_SYNC] connection lost");
                CloseConnection();
                break;
            }
            Logf("republicmp  ROAD_SYNC: received direction seq=%d %s -> %d", item->dir.seq,
                 CategoryName(item->dir.category), item->dir.direction);
            PushIncomingItemLocked(*item);
            delete item;
        } else if (tag == ROAD_SYNC_WIRE_ACK) {
            RoadSyncAckMsg ack = {};
            if (!NetworkRecvExact(g_sock, &ack, sizeof(ack))) {
                RoadSyncStatus("[ROAD_SYNC] connection lost");
                CloseConnection();
                break;
            }
            PushIncomingAckLocked(ack);
        } else {
            // Framing is out of sync (mismatched builds) - cannot recover.
            RoadSyncStatus("[ROAD_SYNC] unknown wire tag %d, dropping connection (mismatched build?)", tag);
            CloseConnection();
            break;
        }
    }
    return 0;
}

static void StartConnection(SOCKET sock)
{
    NetworkActivateChannelSocket(&g_sock, sock, &g_connected, ReceiveLoopThread, &g_recvThread);
    RoadSyncStatus("[ROAD_SYNC] connection established");
}

static DWORD WINAPI HostAcceptWorkerThread(LPVOID)
{
    RoadSyncStatus("[ROAD_SYNC] HOST, waiting for a client on port %d...", ROAD_SYNC_PORT);
    if (!NetworkInit()) {
        RoadSyncStatus("[ROAD_SYNC] network init failed, aborting");
        g_connecting = false;
        return 0;
    }
    SOCKET sock = NetworkHostAcceptOne(ROAD_SYNC_PORT, 300000, 30000, &g_cancelConnect);
    if (sock == INVALID_SOCKET && g_cancelConnect) {
        RoadSyncStatus("[ROAD_SYNC] stopped waiting for the connection");
        g_connecting = false;
        return 0;
    }
    if (sock == INVALID_SOCKET) {
        RoadSyncStatus("[ROAD_SYNC] no client connected within 5 min, aborting - press Host##rs again to retry");
        g_connecting = false;
        return 0;
    }
    RoadSyncStatus("[ROAD_SYNC] client connected");
    StartConnection(sock);
    g_connecting = false;
    return 0;
}

static DWORD WINAPI ClientConnectWorkerThread(LPVOID)
{
    RoadSyncStatus("[ROAD_SYNC] CLIENT, connecting to host %s:%d...", g_targetIp, ROAD_SYNC_PORT);
    if (!NetworkInit()) {
        RoadSyncStatus("[ROAD_SYNC] network init failed, aborting");
        g_connecting = false;
        return 0;
    }
    SOCKET sock = NetworkConnect(g_targetIp, ROAD_SYNC_PORT, 15000, 30000, &g_cancelConnect);
    if (sock == INVALID_SOCKET && g_cancelConnect) {
        RoadSyncStatus("[ROAD_SYNC] stopped waiting for the connection");
        g_connecting = false;
        return 0;
    }
    if (sock == INVALID_SOCKET) {
        RoadSyncStatus("[ROAD_SYNC] couldn't connect - is the host listening (Host##rs)? Is the IP right? - press Connect##rs again to retry");
        g_connecting = false;
        return 0;
    }
    RoadSyncStatus("[ROAD_SYNC] connected to host");
    StartConnection(sock);
    g_connecting = false;
    return 0;
}

void RoadSync_StartHost()
{
    NetworkLaunchChannelWorker(true, nullptr, g_targetIp, sizeof(g_targetIp),
                               &g_connected, &g_connecting, &g_isHost, &g_cancelConnect,
                               HostAcceptWorkerThread, &g_workerThread);
}

void RoadSync_StartClient(const char* hostIp)
{
    NetworkLaunchChannelWorker(false, hostIp, g_targetIp, sizeof(g_targetIp),
                               &g_connected, &g_connecting, &g_isHost, &g_cancelConnect,
                               ClientConnectWorkerThread, &g_workerThread);
}

void RoadSync_Reset()
{
    if (g_connecting) g_cancelConnect = true;
    if (g_connected) {
        RoadSyncStatus("[ROAD_SYNC] connection reset by user");
        CloseConnection();
    }
    NetworkJoinAndCloseThread(&g_workerThread);
    g_plannedSegOwner.clear();
    g_placementPlannedSnap.clear();
    g_placementPlannedScopeActive = false;
}

bool RoadSync_IsConnected()  { return g_connected; }
bool RoadSync_IsConnecting() { return g_connecting; }
bool RoadSync_IsHostRole()   { return g_isHost; }
const char* RoadSync_GetTargetIp() { return g_targetIp; }

// ---------------------------------------------------------------------------
// Sending (game thread only)
// ---------------------------------------------------------------------------

// Sent items waiting for their ack - used only to flag unmatched acks.
static std::vector<int> g_pendingSends;
static int g_nextSeq = 0;
// Items captured while disconnected, sent in order once connected.
static std::vector<RoadSyncItem> g_outboundQueue;

static void SendItemNow(RoadSyncItem& item)
{
    int seq = ++g_nextSeq;
    bool sent;
    if (item.tag == ROAD_SYNC_WIRE_PLAN_START) {
        RoadSyncPlanStartMsg& plan = item.plan;
        plan.seq = seq;
        char mode[96];
        Logf("republicmp  ROAD_SYNC: sending plan start seq=%d %s%s dollars=%d rubles=%d count=%d group=%d pay=%s - %d plan(s) started here",
             seq, CategoryName(plan.category), plan.exceptGroup ? " (every group but one)" : "", plan.dollars,
             plan.rubles, plan.count, plan.group, BuildMode_Describe(plan.mode, mode, sizeof(mode)), plan.started);
        sent = SendEnvelope(ROAD_SYNC_WIRE_PLAN_START, &plan, sizeof(plan));
    } else if (item.tag == ROAD_SYNC_WIRE_GROUP_TOOL) {
        RoadSyncGroupToolMsg& g = item.group;
        g.seq = seq;
        char mode[96];
        Logf("republicmp  ROAD_SYNC: sending group tool seq=%d mode %d box (%.2f,%.2f,%.2f)-(%.2f,%.2f,%.2f) yaw %.4f pay=%s - %d planned piece(s) started here",
             seq, g.mode, g.box[0], g.box[1], g.box[2], g.box[3], g.box[4], g.box[5], g.yaw,
             BuildMode_Describe(g.buildMode, mode, sizeof(mode)), g.started);
        sent = SendEnvelope(ROAD_SYNC_WIRE_GROUP_TOOL, &g, sizeof(g));
    } else if (item.tag == ROAD_SYNC_WIRE_DIRECTION) {
        RoadSyncDirectionMsg& dir = item.dir;
        dir.seq = seq;
        Logf("republicmp  ROAD_SYNC: sending direction seq=%d %s (%.2f,%.2f,%.2f)-(%.2f,%.2f,%.2f) -> %d",
             seq, CategoryName(dir.category), dir.piece.segStart[0], dir.piece.segStart[1], dir.piece.segStart[2],
             dir.piece.segEnd[0], dir.piece.segEnd[1], dir.piece.segEnd[2], dir.direction);
        sent = SendEnvelope(ROAD_SYNC_WIRE_DIRECTION, &dir, sizeof(dir));
    } else if (item.tag == ROAD_SYNC_WIRE_DEMOLISH) {
        RoadSyncDemolishMsg& dem = item.dem;
        dem.seq = seq;
        Logf("republicmp  ROAD_SYNC: sending demolish seq=%d %s at (%.2f,%.2f,%.2f)",
             seq, CategoryName(dem.category), dem.cursor[0], dem.cursor[1], dem.cursor[2]);
        sent = SendEnvelope(ROAD_SYNC_WIRE_DEMOLISH, &dem, sizeof(dem));
    } else if (item.tag == ROAD_SYNC_WIRE_UPGRADE) {
        RoadSyncUpgradeMsg& up = item.up;
        up.seq = seq;
        char mode[96];
        Logf("republicmp  ROAD_SYNC: sending upgrade seq=%d %s type=%d variant=%d pieces=%d pay=%s",
             seq, CategoryName(up.category), up.newType, up.newVariant, up.pieceCount,
             BuildMode_Describe(up.mode, mode, sizeof(mode)));
        sent = SendEnvelope(ROAD_SYNC_WIRE_UPGRADE, &up, sizeof(up));
    } else {
        RoadSyncMsg& msg = item.seg;
        msg.seq = seq;
        char mode[96];
        Logf("republicmp  ROAD_SYNC: sending seq=%d %s type=%d variant=%d points=%d pay=%s",
             seq, CategoryName(msg.seg.category), msg.seg.typeId, msg.seg.variant, msg.seg.pointCount,
             BuildMode_Describe(msg.mode, mode, sizeof(mode)));
        LogSegmentPoints("send", seq, msg.seg);
        sent = RoadSync_PointCountValid(msg.seg.pointCount) &&
               SendEnvelope(ROAD_SYNC_WIRE_SEGMENT, &msg,
                            ROAD_SYNC_MSG_HEADER_BYTES + RoadSync_PointBytes(msg.seg.pointCount));
    }

    if (!sent) {
        RoadSyncStatus("[ROAD_SYNC] send failed, dropping connection");
        CloseConnection();
        return;
    }
    g_pendingSends.push_back(seq);
}

static void FlushOutboundQueue()
{
    while (g_connected && !g_outboundQueue.empty()) {
        SendItemNow(g_outboundQueue.front());
        if (!g_connected) break; // send failed - keep it for the next connection
        g_outboundQueue.erase(g_outboundQueue.begin());
    }
}

static int SendOrQueue(RoadSyncItem& item)
{
    if (!g_connected || !g_outboundQueue.empty()) {
        g_outboundQueue.push_back(item);
        Logf("republicmp  ROAD_SYNC: queued %s (%zu waiting for connection)",
             item.tag == ROAD_SYNC_WIRE_UPGRADE ? "upgrade" : item.tag == ROAD_SYNC_WIRE_DIRECTION ? "direction"
             : item.tag == ROAD_SYNC_WIRE_PLAN_START ? "plan start"
             : item.tag == ROAD_SYNC_WIRE_GROUP_TOOL ? "group tool" : "segment",
             g_outboundQueue.size());
        return 0;
    }
    SendItemNow(item);
    return g_connected ? g_nextSeq : -1;
}

template <typename PayloadT, typename AssignFn>
static int SendRoadWirePayload(int count, int minCount, int maxCount, const char* what, int wireTag,
                               const PayloadT& payload, AssignFn assignFn)
{
    if (count < minCount || count > maxCount) {
        Logf("republicmp  ROAD_SYNC: refusing to send %s, count=%d", what, count);
        return -1;
    }
    static RoadSyncItem s_item; // large - game thread only
    memset(&s_item, 0, sizeof(s_item));
    s_item.tag = wireTag;
    assignFn(s_item, payload);
    return SendOrQueue(s_item);
}

int RoadSync_SendSegment(const RoadSyncSegment& seg)
{
    return SendRoadWirePayload<RoadSyncSegment>(
        seg.pointCount, 0, ROAD_SYNC_MAX_POINTS, "segment", ROAD_SYNC_WIRE_SEGMENT, seg,
        [](RoadSyncItem& item, const RoadSyncSegment& s) { item.seg.seg = s; item.seg.terrainFence = TerrainSync_GetFenceSeq(); item.seg.mode = BuildMode_Read(); });
}

int RoadSync_SendDemolish(int category, const float cursor[3], const float* rangeA, const float* rangeB,
                          const RoadSyncUpgradePiece* pieces, int pieceCount)
{
    static RoadSyncItem s_item; // large - game thread only
    memset(&s_item, 0, sizeof(s_item));
    s_item.tag = ROAD_SYNC_WIRE_DEMOLISH;
    s_item.dem.category = category;
    s_item.dem.cursor[0] = cursor[0];
    s_item.dem.cursor[1] = cursor[1];
    s_item.dem.cursor[2] = cursor[2];
    s_item.dem.terrainFence = TerrainSync_GetFenceSeq();
    s_item.dem.mode = BuildMode_Read();
    if (rangeA && rangeB) {
        s_item.dem.hasRange = 1;
        memcpy(s_item.dem.rangeA, rangeA, sizeof(s_item.dem.rangeA));
        memcpy(s_item.dem.rangeB, rangeB, sizeof(s_item.dem.rangeB));
    }
    if (pieces && pieceCount > 0) {
        int n = pieceCount < ROAD_SYNC_MAX_DEMOLISH_PIECES ? pieceCount : ROAD_SYNC_MAX_DEMOLISH_PIECES;
        memcpy(s_item.dem.pieces, pieces, n * sizeof(RoadSyncUpgradePiece));
        s_item.dem.pieceCount = n;
    }
    return SendOrQueue(s_item);
}

int RoadSync_SendUpgrade(const RoadSyncUpgradeMsg& up)
{
    return SendRoadWirePayload<RoadSyncUpgradeMsg>(
        up.pieceCount, 1, ROAD_SYNC_MAX_UPGRADE_PIECES, "upgrade", ROAD_SYNC_WIRE_UPGRADE, up,
        [](RoadSyncItem& item, const RoadSyncUpgradeMsg& u) { item.up = u; item.up.terrainFence = TerrainSync_GetFenceSeq(); item.up.mode = BuildMode_Read(); });
}

// ---------------------------------------------------------------------------
// Applying received work (game thread only)
// ---------------------------------------------------------------------------

static std::vector<RoadSyncItem> g_pending;
static bool g_warnedWorldNotLoaded = false;
static ULONGLONG g_fenceWaitStartMs = 0; // when the head item started waiting for its terrain fence

// True when the item may be applied now: its terrain fence is reached, or it
// has waited ROAD_SYNC_FENCE_TIMEOUT_MS for it.
static bool TerrainFenceAllows(const RoadSyncItem& item)
{
    if (item.tag == ROAD_SYNC_WIRE_DIRECTION) return true; // no terrain involved
    int fence = item.tag == ROAD_SYNC_WIRE_UPGRADE ? item.up.terrainFence
              : item.tag == ROAD_SYNC_WIRE_DEMOLISH ? item.dem.terrainFence
              : item.tag == ROAD_SYNC_WIRE_PLAN_START ? item.plan.terrainFence
              : item.tag == ROAD_SYNC_WIRE_GROUP_TOOL ? item.group.terrainFence
              : item.seg.terrainFence;
    if (TerrainSync_FenceReached(fence)) {
        if (g_fenceWaitStartMs)
            Logf("republicmp  ROAD_SYNC: terrain fence %d reached after %llums", fence, GetTickCount64() - g_fenceWaitStartMs);
        g_fenceWaitStartMs = 0;
        return true;
    }
    ULONGLONG now = GetTickCount64();
    if (!g_fenceWaitStartMs) g_fenceWaitStartMs = now;
    if (now - g_fenceWaitStartMs < ROAD_SYNC_FENCE_TIMEOUT_MS) return false;
    Logf("republicmp  ROAD_SYNC: terrain fence %d not reached after %dms - applying anyway", fence, ROAD_SYNC_FENCE_TIMEOUT_MS);
    g_fenceWaitStartMs = 0;
    return true;
}

static void SendAck(int seq, int category, bool success, int attempts)
{
    RoadSyncAckMsg ack = {};
    ack.seq = seq;
    ack.category = category;
    ack.success = success ? 1 : 0;
    ack.attempts = attempts;
    if (g_connected && !SendEnvelope(ROAD_SYNC_WIRE_ACK, &ack, sizeof(ack))) {
        RoadSyncStatus("[ROAD_SYNC] ack send failed, dropping connection");
        CloseConnection();
    }
}

// Applies a received segment, retrying only if the replay threw, and acks
// the engine's verdict. A segment already present between the same nodes is
// acked as built without replaying it.
static void ApplySegmentAndAck(const RoadSyncMsg& msg)
{
    const RoadSyncSegment& seg = msg.seg;
    if (SegmentBetweenNodesExists(seg)) {
        Logf("republicmp  ROAD_SYNC: seq=%d %s already exists between these nodes - skipped",
             msg.seq, CategoryName(seg.category));
        SendAck(msg.seq, seg.category, true, 0);
        return;
    }

    // Built the way the sender chose (rubles / dollars / realistic); the
    // local player's own choice is put back right after.
    BuildMode mine = BuildMode_Read();
    BuildMode_Write(msg.mode);
    bool ok = false;
    bool engineAccepted = false;
    int attempt = 1;
    for (; attempt <= ROAD_SYNC_MAX_APPLY_ATTEMPTS; attempt++) {
        ok = ApplySegment(seg, &engineAccepted);
        if (ok) break;
        // A throw inside the engine is not transient, and the throw may have
        // left a half-built path behind (a start node, say): a retry on top
        // of that is what turned one failed path into a crash. A re-sync
        // brings the path over instead.
        if (g_lastApplyThrew) {
            Logf("republicmp  ROAD_SYNC: seq=%d threw inside the engine - not retried", msg.seq);
            break;
        }
    }
    BuildMode_Write(mine);
    if (!ok && attempt > ROAD_SYNC_MAX_APPLY_ATTEMPTS) attempt = ROAD_SYNC_MAX_APPLY_ATTEMPTS;

    char theirs[96], local[96];
    Logf("republicmp  ROAD_SYNC: seq=%d %s after %d attempt(s), pay=%s (mine: %s)", msg.seq,
         !ok ? "GAVE UP" : engineAccepted ? "applied" : "REJECTED by the engine", attempt,
         BuildMode_Describe(msg.mode, theirs, sizeof(theirs)), BuildMode_Describe(mine, local, sizeof(local)));
    SendAck(msg.seq, seg.category, ok && engineAccepted, attempt);
}

static void ApplyUpgradeAndAck(const RoadSyncUpgradeMsg& up)
{
    BuildMode mine = BuildMode_Read();
    BuildMode_Write(up.mode);
    int applied = ApplyUpgrade(up);
    BuildMode_Write(mine);
    char theirs[96], local[96];
    Logf("republicmp  ROAD_SYNC: upgrade seq=%d %s applied %d/%d piece(s), pay=%s (mine: %s)",
         up.seq, CategoryName(up.category), applied, up.pieceCount,
         BuildMode_Describe(up.mode, theirs, sizeof(theirs)), BuildMode_Describe(mine, local, sizeof(local)));
    SendAck(up.seq, up.category, up.pieceCount > 0 && applied == up.pieceCount, 1);
}

// ---------------------------------------------------------------------------
// Lockstep commands (see road_sync.h)
// ---------------------------------------------------------------------------

// The PC that drew the segment did not make its commit, so its tool still
// shows the finished drag; the game's own preview cleanup (542a30) clears it
// before the replay starts a drag of its own on the same manager. Skipped
// while the local player is dragging again.
static void ClearCommandPreview(int category)
{
    const RoadSyncCategoryInfo* info = RoadSync_GetCategoryInfo(category);
    if (!info) return;
    __try {
        __int64 thisPtr = GetWorldThisPtr();
        __int64 manager = *(__int64*)(thisPtr + info->managerOffset);
        if (manager && *(char*)(thisPtr + TOOL_DRAG_ACTIVE_OFFSET) == 0) {
            ResetManagerDragState(manager);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void RoadSync_ClearCategoryPreview(int category)
{
    const RoadSyncCategoryInfo* info = RoadSync_GetCategoryInfo(category);
    if (!info) return;
    __try {
        __int64 thisPtr = GetWorldThisPtr();
        if (!thisPtr) return;
        __int64 manager = 0;
        if (SafeReadPod((const void*)(thisPtr + info->managerOffset), &manager) &&
            IsPointerLikeX64((uint64_t)manager)) {
            ResetManagerDragState(manager);
        }
        ClearWorldToolDragScratch(thisPtr);
        SafeWritePod((void*)(thisPtr + TOOL_DRAG_ACTIVE_OFFSET), (unsigned char)0);
        if (category == ROAD_SYNC_CATEGORY_PEDESTRIAN) {
            *(long long*)((uintptr_t)g_exe + HOVER_ROAD_EDGE_RVA) = 0;
            *(int*)((uintptr_t)g_exe + HOVER_ROAD_POINT_RVA) = 0;
            *(long long*)((uintptr_t)g_exe + HOVER_ROAD_NODE_RVA) = 0;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void RoadSync_CancelLocalDrag()
{
    __try {
        __int64 thisPtr = GetWorldThisPtr();
        if (*(char*)(thisPtr + TOOL_DRAG_ACTIVE_OFFSET) == 0) return;
        __int64 secondRoadMgr = *(__int64*)(thisPtr + 0xF848);
        __int64* sqBegin = *(__int64**)(thisPtr + 0xF6A8);
        __int64* sqEnd = *(__int64**)(thisPtr + 0xF6B0);
        if (secondRoadMgr && sqBegin && sqEnd > sqBegin && (sqEnd - sqBegin) <= 4096) {
            typedef void (*CancelSegFn)(__int64, __int64, int, int, unsigned char);
            CancelSegFn cancelSeg = (CancelSegFn)((uintptr_t)g_exe + 0x569980);
            for (__int64* it = sqBegin; it < sqEnd; ++it) {
                if (*it) cancelSeg(secondRoadMgr, *it, 0, -1, 0);
            }
            *(__int64**)(thisPtr + 0xF6B0) = sqBegin;
        }
        for (int c = 0; c < ROAD_SYNC_CATEGORY_COUNT; c++) {
            __int64 manager = *(__int64*)(thisPtr + g_categories[c].managerOffset);
            if (manager) {
                ClearManagerUpgradeDemolishState(manager);
                ResetManagerDragState(manager);
            }
        }
        ClearWorldToolDragScratch(thisPtr);
        ClearHoveredPort();
        HoverGlobals_Clear();
        *(char*)(thisPtr + TOOL_DRAG_ACTIVE_OFFSET) = 0;
        Logf("republicmp  ROAD_SYNC: the local drag was cancelled for a lockstep command");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

static uint32_t ComputeRoadDlcRequiredMask(int typeId, const char* toolName, char* outDlcBuf, size_t outCap)
{
    uint32_t requiredDlcMask = 0;
    if (outDlcBuf && outCap > 0) outDlcBuf[0] = '\0';

    if (toolName && toolName[0]) {
        char tok[16] = {};
        if (SaveSync_ExtractDlcToken(toolName, tok, sizeof(tok))) {
            requiredDlcMask = SaveSync_GetDlcMask(tok);
            if (outDlcBuf) strncpy_s(outDlcBuf, outCap, tok, _TRUNCATE);
        } else if (strstr(toolName, "dlc2") || strstr(toolName, "biome")) {
            requiredDlcMask = (1u << 1);
            if (outDlcBuf) strncpy_s(outDlcBuf, outCap, "DLC2", _TRUNCATE);
        } else if (strstr(toolName, "dlc3") || strstr(toolName, "cobble") || strstr(toolName, "early")) {
            requiredDlcMask = (1u << 2);
            if (outDlcBuf) strncpy_s(outDlcBuf, outCap, "DLC3", _TRUNCATE);
        } else if (strstr(toolName, "dlc4") || strstr(toolName, "world_map")) {
            requiredDlcMask = (1u << 3);
            if (outDlcBuf) strncpy_s(outDlcBuf, outCap, "DLC4", _TRUNCATE);
        } else if (strstr(toolName, "dlc5") || strstr(toolName, "space_")) {
            requiredDlcMask = (1u << 4);
            if (outDlcBuf) strncpy_s(outDlcBuf, outCap, "DLC5", _TRUNCATE);
        }
    }

    struct TypeRange {
        int lo, hi;
        uint32_t bit;
        const char* label;
    };
    static const TypeRange kRanges[] = {
        { 200, 300, (1u << 1), "DLC2" },
        { 300, 400, (1u << 2), "DLC3" },
        { 400, 500, (1u << 3), "DLC4" },
        { 500, 600, (1u << 4), "DLC5" },
    };
    for (const TypeRange& r : kRanges) {
        if (typeId >= r.lo && typeId < r.hi) {
            requiredDlcMask |= r.bit;
            if (outDlcBuf && !outDlcBuf[0]) strncpy_s(outDlcBuf, outCap, r.label, _TRUNCATE);
            break;
        }
    }
    return requiredDlcMask;
}

bool SaveSync_CheckRoadDlcAllowedEx(int category, int typeId, const char* toolName,
                                    uint32_t* outCommonMask, uint32_t* outRequiredMask)
{
    if (outCommonMask) *outCommonMask = 0;
    if (outRequiredMask) *outRequiredMask = 0;

    SessionState st = SaveSync_GetState();
    if (st == SESSION_IDLE && !Determinism_SessionRunning() && !IsDualTestbed())
        return true;

    uint32_t hostMask = 0, clientMask = 0, commonMask = 0;
    SaveSync_GetDlcMasks(&hostMask, &clientMask, &commonMask);
    if (!ModSync_IsSessionDlcMaskLocked() && hostMask == 0 && clientMask == 0 && !IsDualTestbed())
        return true;

    char dlcBuf[32] = {};
    const uint32_t requiredDlcMask = ComputeRoadDlcRequiredMask(typeId, toolName, dlcBuf, sizeof(dlcBuf));
    if (outCommonMask) *outCommonMask = commonMask;
    if (outRequiredMask) *outRequiredMask = requiredDlcMask;

    if (requiredDlcMask != 0 && (commonMask & requiredDlcMask) != requiredDlcMask) {
        static ULONGLONG s_lastRoadDlcToast = 0;
        ULONGLONG now = GetTickCount64();
        if (now - s_lastRoadDlcToast >= 1500) {
            s_lastRoadDlcToast = now;
            char toast[220];
            _snprintf_s(toast, sizeof(toast), _TRUNCATE,
                        Tr("⛔ Тип дороги из %s недоступен: у партнёра нет этого DLC!",
                           "⛔ Road type from %s is blocked: partner lacks this DLC!"),
                        dlcBuf[0] ? dlcBuf : "DLC");
            TwoStates_AddToast(toast, 3);
            Logf("republicmp  ROAD_SYNC: Road category=%d typeId=%d tool=[%s] blocked by DLC filter (common=0x%02X, req=0x%02X)",
                 category, typeId, toolName ? toolName : "", commonMask, requiredDlcMask);
        }
        return false;
    }
    return true;
}

bool SaveSync_CheckRoadDlcAllowed(int category, int typeId, const char* toolName)
{
    return SaveSync_CheckRoadDlcAllowedEx(category, typeId, toolName, nullptr, nullptr);
}

bool RoadSync_ApplyCommandSegment(const RoadSyncMsg& msg)
{
    ReplayUiScope menus;
    const RoadSyncSegment& seg = msg.seg;
    ClearCommandPreview(seg.category);
    if (!SaveSync_CheckRoadDlcAllowed(seg.category, seg.typeId, nullptr)) {
        Logf("republicmp  ROAD_SYNC: command %s type=%d blocked: unshared DLC in session", CategoryName(seg.category), seg.typeId);
        return false;
    }
    if (SegmentBetweenNodesExists(seg)) {
        Logf("republicmp  ROAD_SYNC: command %s already exists between these nodes - skipped", CategoryName(seg.category));
        return false;
    }
    BuildMode mine = BuildMode_Read();
    BuildMode_Write(msg.mode);
    bool engineAccepted = false;
    bool ok = ApplySegment(seg, &engineAccepted);
    BuildMode_Write(mine);
    return ok && engineAccepted;
}

bool RoadSync_ApplyCommandUpgrade(const RoadSyncUpgradeMsg& msg)
{
    ReplayUiScope menus;
    ClearCommandPreview(msg.category);
    if (!SaveSync_CheckRoadDlcAllowed(msg.category, msg.newType, nullptr)) {
        Logf("republicmp  ROAD_SYNC: command upgrade %s type=%d blocked: unshared DLC in session", CategoryName(msg.category), msg.newType);
        return false;
    }
    BuildMode mine = BuildMode_Read();
    BuildMode_Write(msg.mode);
    int applied = ApplyUpgrade(msg);
    BuildMode_Write(mine);
    Logf("republicmp  ROAD_SYNC: command upgrade %s applied %d/%d piece(s)", CategoryName(msg.category), applied, msg.pieceCount);
    return msg.pieceCount > 0 && applied == msg.pieceCount;
}

bool RoadSync_ApplyCommandDemolish(const RoadSyncDemolishMsg& msg)
{
    ReplayUiScope menus;
    bool removed = false;
    bool ok = msg.pieceCount > 0 ? ApplyDemolishPieces(msg, &removed) : ApplyDemolish(msg, &removed);
    return ok && removed;
}

// ---------------------------------------------------------------------------
// Factory connection direction (game thread only, see RoadSyncDirectionMsg)
// ---------------------------------------------------------------------------

#ifndef SEG_DIRECTION_OFFSET
#define SEG_DIRECTION_OFFSET 0x1bc       // int: 0 both ways, 1 / 2 one way (node 0 / node 1 relative)
#endif
#define NODE_BUILDINGS_BEGIN_OFFSET 0x70 // node: buildings attached to it
#define NODE_BUILDINGS_END_OFFSET 0x78
#define REFRESH_BUILDING_RVA 0x1AA600    // FUN_140191950(thisPtr, building)
#define DIR_SCAN_INTERVAL_MS 250
#define DIR_SCAN_MAX 65536

typedef void (*RefreshBuildingFn)(__int64 thisPtr, __int64 building);

// Last direction seen per local connection segment.
static std::unordered_map<__int64, int> g_knownDirections;
static ULONGLONG g_lastDirScanMs = 0;

struct DirSnapshot {
    __int64 seg;
    int direction;
    RoadSyncUpgradePiece piece;
};
static DirSnapshot g_dirSnapshot[DIR_SCAN_MAX];

// Copies every factory connection's direction and identity; -1 on a fault.
static int ReadFactoryDirections()
{
    int n = 0;
    __try {
        __int64 manager = *(__int64*)(GetWorldThisPtr() + g_categories[ROAD_SYNC_CATEGORY_FACTORYCONN].managerOffset);
        if (!manager) return 0;
        __int64* it = *(__int64**)(manager + MGR_SEGMENTS_BEGIN_OFFSET);
        __int64* end = *(__int64**)(manager + MGR_SEGMENTS_END_OFFSET);
        for (; it && it < end && n < DIR_SCAN_MAX; ++it) {
            __int64 seg = *it;
            if (!seg) continue;
            __int64 n0 = *(__int64*)(seg + SEG_NODE0_OFFSET);
            __int64 n1 = *(__int64*)(seg + SEG_NODE1_OFFSET);
            if (!n0 || !n1) continue;
            DirSnapshot& s = g_dirSnapshot[n++];
            memset(&s, 0, sizeof(s));
            s.seg = seg;
            s.direction = *(int*)(seg + SEG_DIRECTION_OFFSET);
            memcpy(s.piece.segStart, (const float*)(n0 + NODE_POS_OFFSET), sizeof(s.piece.segStart));
            memcpy(s.piece.segEnd, (const float*)(n1 + NODE_POS_OFFSET), sizeof(s.piece.segEnd));
            s.piece.segPointCount =
                (int)((*(__int64*)(seg + SEG_POINTS_END_OFFSET) - *(__int64*)(seg + SEG_POINTS_BEGIN_OFFSET)) / 0x18);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
    return n;
}

// Sends every connection whose direction changed since the last scan. New
// connections are only recorded - they start out the same on both sides.
static void ScanFactoryDirections()
{
    int n = ReadFactoryDirections();
    if (n < 0) return;
    std::unordered_map<__int64, int> seen;
    seen.reserve(n);
    for (int i = 0; i < n; i++) {
        const DirSnapshot& s = g_dirSnapshot[i];
        seen[s.seg] = s.direction;
        auto known = g_knownDirections.find(s.seg);
        if (known == g_knownDirections.end() || known->second == s.direction) continue;
        static RoadSyncItem s_item; // large - game thread only
        memset(&s_item, 0, sizeof(s_item));
        s_item.tag = ROAD_SYNC_WIRE_DIRECTION;
        s_item.dir.category = ROAD_SYNC_CATEGORY_FACTORYCONN;
        s_item.dir.piece = s.piece;
        s_item.dir.direction = s.direction;
        SendOrQueue(s_item);
    }
    g_knownDirections.swap(seen);
}

// Writes the direction into the local segment and refreshes its buildings.
// Returns the segment (0 = not found or faulted).
static __int64 ApplyDirection(const RoadSyncDirectionMsg& m, int* outLocalDirection)
{
    const RoadSyncCategoryInfo* info = RoadSync_GetCategoryInfo(m.category);
    if (!info || m.direction < 0 || m.direction > 2) return 0;
    __int64 thisPtr = GetWorldThisPtr();
    RefreshBuildingFn refresh = (RefreshBuildingFn)((uintptr_t)g_exe + REFRESH_BUILDING_RVA);
    __try {
        __int64 manager = *(__int64*)(thisPtr + info->managerOffset);
        bool reversed = false;
        __int64 seg = manager ? FindLocalSegment(manager, m.piece, &reversed) : 0;
        if (!seg) return 0;
        int dir = (reversed && m.direction) ? 3 - m.direction : m.direction;
        *(int*)(seg + SEG_DIRECTION_OFFSET) = dir;
        __int64 nodes[2] = { *(__int64*)(seg + SEG_NODE0_OFFSET), *(__int64*)(seg + SEG_NODE1_OFFSET) };
        for (__int64 node : nodes) {
            if (!node) continue;
            __int64* first = *(__int64**)(node + NODE_BUILDINGS_BEGIN_OFFSET);
            __int64* last = *(__int64**)(node + NODE_BUILDINGS_END_OFFSET);
            if (first && first < last && *first) refresh(thisPtr, *first);
        }
        *outLocalDirection = dir;
        return seg;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static void ApplyDirectionAndAck(const RoadSyncDirectionMsg& m)
{
    int localDirection = 0;
    __int64 seg = ApplyDirection(m, &localDirection);
    // Recorded as seen, so the next scan does not send it back.
    if (seg) g_knownDirections[seg] = localDirection;
    Logf("republicmp  ROAD_SYNC: direction seq=%d %s -> %d %s", m.seq, CategoryName(m.category), m.direction,
         seg ? "applied" : "NOT APPLIED - connection not found");
    SendAck(m.seq, m.category, seg != 0, 1);
}

// ---------------------------------------------------------------------------
// Starting planned construction (see RoadSyncPlanStartMsg)
// ---------------------------------------------------------------------------

#define PLAN_START_RVA 0x54BF10        // FUN_1405258e0(network, dollars, rubles, count, group)
#define PLAN_START_EXCEPT_RVA 0x54C260 // FUN_140525c30(network, dollars, rubles, -, group)
#define PLAN_COLLECT_UI_RVA 0x9E7E0    // FUN_140086a40(world, &groupVec, &netVec, &hasGroupFlag)
#define LEFT_MENU_PLAN_UI_RVA 0x9ECE0  // FUN_140086f40(world, x, y, flag)
#define BOTTOM_BAR_PLAN_UI_RVA 0x3B4CE0 // FUN_140395c90(world)
#define EDGE_GROUP_OFFSET 0x124
#define PLAN_CAPTURE_MAX 16
#define WORLD_NETWORK_COUNT_OFFSET 0x140EC // int: entries below
#define WORLD_NETWORK_ENTRIES_OFFSET 0x140F0 // entries of 0x50, the network at +0
#define WORLD_NETWORK_ENTRY_SIZE 0x50

struct MaskedPlannedSeg {
    __int64 seg;
    unsigned char orig140;
    unsigned char orig141;
};

static void MaskPlannedNetwork(__int64 network, int activeOwner, std::vector<MaskedPlannedSeg>& outMasked)
{
    if (!network || (activeOwner != 1 && activeOwner != 2)) return;
    __int64* begin = nullptr;
    __int64* end = nullptr;
    if (!SafeReadPod((const void*)(network + MGR_SEGMENTS_BEGIN_OFFSET), &begin) ||
        !SafeReadPod((const void*)(network + MGR_SEGMENTS_END_OFFSET), &end))
        return;
    if (!begin || end <= begin || (end - begin) > 65536) return;
    for (__int64* it = begin; it < end; ++it) {
        __int64 seg = 0;
        if (!SafeReadPod((const void*)it, &seg) || !seg) continue;
        unsigned char planned = 0;
        if (!SafeReadPod((const void*)(seg + EDGE_PLANNED_OFFSET), &planned) || planned != 1) continue;
        int segOwner = RoadSync_GetPlannedSegmentOwner(seg);
        if (segOwner != 0 && segOwner != activeOwner) {
            unsigned char built = 0;
            SafeReadPod((const void*)(seg + EDGE_BUILT_OFFSET), &built);
            outMasked.push_back({ seg, planned, built });
            SafeWritePod((void*)(seg + EDGE_PLANNED_OFFSET), (unsigned char)0);
            SafeWritePod((void*)(seg + EDGE_BUILT_OFFSET), (unsigned char)1);
        }
    }
}

class ScopedPlannedSegMask {
public:
    ScopedPlannedSegMask(__int64 targetPtr, int activeOwner, bool isWorld)
    {
        if (!TwoStates_IsActive() || (activeOwner != 1 && activeOwner != 2) || !targetPtr)
            return;
        if (!isWorld) {
            MaskPlannedNetwork(targetPtr, activeOwner, m_masked);
            return;
        }
        int networks = 0;
        if (SafeReadPod((const void*)(targetPtr + WORLD_NETWORK_COUNT_OFFSET), &networks)) {
            for (int k = 0; k < networks && k < 256; k++) {
                __int64 net = 0;
                if (SafeReadPod((const void*)(targetPtr + WORLD_NETWORK_ENTRIES_OFFSET + (__int64)k * WORLD_NETWORK_ENTRY_SIZE), &net) && net)
                    MaskPlannedNetwork(net, activeOwner, m_masked);
            }
        }
        for (int c = 0; c < ROAD_SYNC_CATEGORY_COUNT; c++) {
            __int64 net = 0;
            if (SafeReadPod((const void*)(targetPtr + g_categories[c].managerOffset), &net) && net)
                MaskPlannedNetwork(net, activeOwner, m_masked);
        }
    }
    ~ScopedPlannedSegMask()
    {
        for (const MaskedPlannedSeg& e : m_masked) {
            SafeWritePod((void*)(e.seg + EDGE_PLANNED_OFFSET), e.orig140);
            SafeWritePod((void*)(e.seg + EDGE_BUILT_OFFSET), e.orig141);
        }
    }
private:
    std::vector<MaskedPlannedSeg> m_masked;
};

static void UntagPlannedSegment(__int64 seg)
{
    if (seg) g_plannedSegOwner.erase(seg);
}

// mov rax,rsp / mov [rax+10h],dl / push rbp,rsi,rdi,r12,r13,r14 - 15 bytes
static const unsigned char kPlanStartExpect[15] = { 0x48, 0x8B, 0xC4, 0x88, 0x50, 0x10, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56 };
// mov rax,rsp / mov [rax+18h],r8b / mov [rax+10h],dl / push rbp,rsi,rdi,r12 - 15 bytes
static const unsigned char kPlanStartExceptExpect[15] = { 0x48, 0x8B, 0xC4, 0x44, 0x88, 0x40, 0x18, 0x88, 0x50, 0x10, 0x55, 0x56, 0x57, 0x41, 0x54 };

// The interface's calls (return addresses = CALL + 5): the construction
// menu (FUN_140086f40), the construction window and the network tool panel
// (FUN_140395c90). The others - a building's placement, the area paste -
// start their own plans as part of an action that is synced itself.
static const unsigned int kPlanStartUiReturns[] = {
    0x96AF0, 0x96D20, 0x96F20, 0x9FF51, 0xA07B1, 0xA0A61, 0x3BE120, 0x3BE758, 0x3BE938
};
static const unsigned int kPlanStartExceptUiReturns[] = { 0x96ACA, 0x96CFA, 0x96EFA, 0x9FF2D, 0xA078D, 0xA0A3D };

typedef __int64 (*PlanStartFn)(__int64 network, unsigned char dollars, unsigned char rubles, __int64 count, __int64 group);
static PlanStartFn g_origPlanStart = nullptr;
static PlanStartFn g_origPlanStartExcept = nullptr;

// Captured in the hook (interface thread), sent from RoadSync_Tick.
static RoadSyncPlanStartMsg g_planCaptures[PLAN_CAPTURE_MAX];
static volatile LONG g_planCaptureCount = 0;

static bool IsUiCall(void* ret, const unsigned int* rvas, size_t n)
{
    unsigned long long rva = (unsigned long long)((BYTE*)ret - (BYTE*)g_exe);
    for (size_t i = 0; i < n; i++)
        if (rva == rvas[i]) return true;
    return false;
}

// Plans the call would start: planned edges among the last `count` (all if
// count <= 0), in `group` (or every group but it, or all when group < 0).
static int CountStartablePlans(__int64 network, bool exceptGroup, int count, int group)
{
    int n = 0;
    __try {
        __int64* begin = *(__int64**)(network + MGR_SEGMENTS_BEGIN_OFFSET);
        __int64* end = *(__int64**)(network + MGR_SEGMENTS_END_OFFSET);
        if (!begin || end < begin) return 0;
        long long size = end - begin;
        long long from = (!exceptGroup && count > 0 && count < size) ? size - count : 0;
        for (long long i = from; i < size; i++) {
            __int64 e = begin[i];
            if (!e || *(unsigned char*)(e + EDGE_PLANNED_OFFSET) != 1) continue;
            int g = *(int*)(e + EDGE_GROUP_OFFSET);
            if (group >= 0 && (exceptGroup ? g == group : g != group)) continue;
            n++;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return n;
}

static __int64 PlanStartCommon(bool exceptGroup, void* ret, __int64 network, unsigned char dollars,
                               unsigned char rubles, __int64 count, __int64 group)
{
    PlanStartFn orig = exceptGroup ? g_origPlanStartExcept : g_origPlanStart;
    if (SaveSync_GetState() == SESSION_IDLE && !Determinism_SessionRunning() && !IsDualTestbed())
        return orig(network, dollars, rubles, count, group);

    if (InterlockedCompareExchange(&g_applyingSegment, 0, 0) == 0 &&
        (SaveSync_IsWaitingLobbyActive() || (NativeMenu_IsHostOnNextLoad() && SaveSync_GetState() != SESSION_IDLE && SaveSync_IsWorldLoaded()))) {
        SaveSync_NotifyWaitingLobbyActionBlocked();
        return 0;
    }
    bool isUi = (exceptGroup ? IsUiCall(ret, kPlanStartExceptUiReturns, sizeof(kPlanStartExceptUiReturns) / sizeof(kPlanStartExceptUiReturns[0]))
                             : IsUiCall(ret, kPlanStartUiReturns, sizeof(kPlanStartUiReturns) / sizeof(kPlanStartUiReturns[0])));
    bool isLocalUi = isUi && InterlockedCompareExchange(&g_applyingSegment, 0, 0) == 0;
    // Lockstep: the button press becomes a command, made on every PC.
    if (Commands_TakeLocal() && isLocalUi) {
        int lsCategory = RoadSync_CategoryForManager(GetWorldThisPtr(), network);
        if (lsCategory >= 0) {
            RoadSyncPlanStartMsg m = {};
            m.category = lsCategory;
            m.exceptGroup = exceptGroup ? 1 : 0;
            m.dollars = dollars ? 1 : 0;
            m.rubles = rubles ? 1 : 0;
            m.count = (int)count;
            m.group = (int)group;
            m.mode = BuildMode_Read();
            Commands_Submit(LS_CMD_PLAN_START, &m, sizeof(m));
            return 0;
        }
    }
    ScopedPlannedSegMask mask(network, isLocalUi ? TwoStates_LocalState() : 0, false);
    bool capture = g_connected && isLocalUi;
    int category = capture ? RoadSync_CategoryForManager(GetWorldThisPtr(), network) : -1;
    int before = category >= 0 ? CountStartablePlans(network, exceptGroup, (int)count, (int)group) : 0;
    __int64 result = orig(network, dollars, rubles, count, group);
    if (category < 0 || before == 0) return result;
    int started = before - CountStartablePlans(network, exceptGroup, (int)count, (int)group);
    EnterCriticalSection(&g_queueLock);
    const LONG idx = InterlockedCompareExchange(&g_planCaptureCount, 0, 0);
    if (idx >= 0 && idx < PLAN_CAPTURE_MAX) {
        RoadSyncPlanStartMsg& m = g_planCaptures[idx];
        memset(&m, 0, sizeof(m));
        m.category = category;
        m.exceptGroup = exceptGroup ? 1 : 0;
        m.dollars = dollars ? 1 : 0;
        m.rubles = rubles ? 1 : 0;
        m.count = (int)count;
        m.group = (int)group;
        m.started = started;
        m.mode = BuildMode_Read();
        InterlockedIncrement(&g_planCaptureCount);
    }
    LeaveCriticalSection(&g_queueLock);
    return result;
}

static __int64 HookedPlanStart(__int64 network, unsigned char dollars, unsigned char rubles, __int64 count, __int64 group)
{
    return PlanStartCommon(false, _ReturnAddress(), network, dollars, rubles, count, group);
}

static __int64 HookedPlanStartExcept(__int64 network, unsigned char dollars, unsigned char rubles, __int64 count, __int64 group)
{
    return PlanStartCommon(true, _ReturnAddress(), network, dollars, rubles, count, group);
}

typedef __int64 (*CancelSegFn)(__int64 network, __int64 seg, unsigned char p3, int p4, unsigned char p5);
#define CANCEL_SEG_RVA 0x569980
#define BOTTOM_BAR_CANCEL_CALL_RVA 0x3BE4F7
#define LEFT_MENU_CANCEL_CALL_RVA 0xA0463

static const unsigned char kPlanCollectUiExpect[16] = { 0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x6C, 0x24, 0x20, 0x56, 0x57, 0x41, 0x55, 0x41, 0x56 };
static const unsigned char kLeftMenuPlanUiExpect[14] = { 0x48, 0x8B, 0xC4, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57 };
static const unsigned char kBottomBarPlanUiExpect[15] = { 0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x10, 0x48, 0x89, 0x70, 0x18, 0x48, 0x89, 0x78, 0x20 };

typedef unsigned char (*PlanCollectUiFn)(__int64 world, void* a2, void* a3, void* a4);
typedef void (*LeftMenuPlanUiFn)(__int64 world, float a2, float a3, unsigned char a4);
typedef void (*BottomBarPlanUiFn)(__int64 world);

static PlanCollectUiFn g_origPlanCollectUi = nullptr;
static LeftMenuPlanUiFn g_origLeftMenuPlanUi = nullptr;
static BottomBarPlanUiFn g_origBottomBarPlanUi = nullptr;

static unsigned char HookedPlanCollectUi(__int64 world, void* a2, void* a3, void* a4)
{
    ScopedPlannedSegMask mask(world, TwoStates_IsActive() ? TwoStates_LocalState() : 0, true);
    return g_origPlanCollectUi(world, a2, a3, a4);
}

static void HookedLeftMenuPlanUi(__int64 world, float a2, float a3, unsigned char a4)
{
    ScopedPlannedSegMask mask(world, TwoStates_IsActive() ? TwoStates_LocalState() : 0, true);
    g_origLeftMenuPlanUi(world, a2, a3, a4);
}

static void HookedBottomBarPlanUi(__int64 world)
{
    ScopedPlannedSegMask mask(world, TwoStates_IsActive() ? TwoStates_LocalState() : 0, true);
    g_origBottomBarPlanUi(world);
}

static ULONGLONG g_lastBottomBarCancelMs = 0;
static __int64 g_lastBottomBarCancelNet = 0;

static __int64 HookedBottomBarCancelSeg(__int64 network, __int64 seg, unsigned char p3, int p4, unsigned char p5)
{
    if (SaveSync_GetState() == SESSION_IDLE && !Determinism_SessionRunning() && !IsDualTestbed()) {
        typedef __int64 (*CancelSegFn)(__int64, __int64, unsigned char, int, unsigned char);
        return ((CancelSegFn)(g_exeBase + CANCEL_SEG_RVA))(network, seg, p3, p4, p5);
    }
    if (InterlockedCompareExchange(&g_applyingSegment, 0, 0) == 0 &&
        (SaveSync_IsWaitingLobbyActive() || (NativeMenu_IsHostOnNextLoad() && SaveSync_GetState() != SESSION_IDLE && SaveSync_IsWorldLoaded()))) {
        SaveSync_NotifyWaitingLobbyActionBlocked();
        return 0;
    }
    if (Commands_TakeLocal() && InterlockedCompareExchange(&g_applyingSegment, 0, 0) == 0) {
        ULONGLONG now = GetTickCount64();
        if (g_lastBottomBarCancelNet != network || now - g_lastBottomBarCancelMs > 50) {
            g_lastBottomBarCancelNet = network;
            g_lastBottomBarCancelMs = now;
            int lsCategory = RoadSync_CategoryForManager(GetWorldThisPtr(), network);
            if (lsCategory >= 0) {
                RoadSyncPlanStartMsg m = {};
                m.category = lsCategory;
                m.exceptGroup = 2;
                m.mode = BuildMode_Read();
                Commands_Submit(LS_CMD_PLAN_START, &m, sizeof(m));
            }
        }
        return 0;
    }
    UntagPlannedSegment(seg);
    return ((CancelSegFn)(g_exeBase + CANCEL_SEG_RVA))(network, seg, p3, p4, p5);
}

static void PatchCallToCancelSeg(unsigned int callRva)
{
    BYTE* callAt = g_exeBase + callRva;
    int rel = 0;
    memcpy(&rel, callAt + 1, 4);
    if (callAt[0] != 0xE8 || callRva + 5 + rel != CANCEL_SEG_RVA)
        return;
    BYTE* relay = AllocNear(callAt, 64);
    if (!relay) return;
    void* target = (void*)&HookedBottomBarCancelSeg;
    DWORD old = 0;
    VirtualProtect(relay, 16, PAGE_EXECUTE_READWRITE, &old);
    relay[0] = 0xFF; relay[1] = 0x25; relay[2] = relay[3] = relay[4] = relay[5] = 0;
    memcpy(relay + 6, &target, 8);
    VirtualProtect(relay, 16, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), relay, 16);
    int relToRelay = (int)((long long)relay - (long long)(callAt + 5));
    unsigned char patch[5] = { 0xE8, 0, 0, 0, 0 };
    memcpy(patch + 1, &relToRelay, 4);
    VirtualProtect(callAt, 5, PAGE_EXECUTE_READWRITE, &old);
    memcpy(callAt, patch, 5);
    VirtualProtect(callAt, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), callAt, 5);
}

// ---------------------------------------------------------------------------
// Rail block lifetime safety hooks (fixes SOVIET64+0x238E80 dangling VEH+0x710)
// ---------------------------------------------------------------------------

typedef void (*RailBlockUnregisterAllFn)(__int64 blk);
typedef void (*RailBlockUnregisterVehFn)(__int64 blk, __int64 veh);
typedef void (*RailBlockDtorFn)(__int64 blk);

static RailBlockUnregisterAllFn g_origRailBlockUnregisterAll = nullptr;
static RailBlockUnregisterVehFn g_origRailBlockUnregisterVeh = nullptr;
static RailBlockDtorFn g_origRailBlockDtor = nullptr;

// Exact entry prologues verified against SOVIET64.exe v1.2.0.9 (.text):
static const unsigned char kRailBlockUnregisterAllExpect[18] = {
    0x48, 0x89, 0x6C, 0x24, 0x20, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0xE9
};
static const unsigned char kRailBlockUnregisterVehExpect[14] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x89, 0x6C, 0x24, 0x40, 0x48, 0x8B, 0xD9
};
static const unsigned char kRailBlockDtorExpect[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x33, 0xFF
};

static volatile LONG g_rbUnregisterAllCalls = 0;
static volatile LONG g_rbDtorScrubs = 0;
static volatile LONG g_rbInvalidBlockSkips = 0;
static volatile LONG g_rbScrubbedVehRefs = 0;
static ULONGLONG g_rbLastInvalidLogMs = 0;

static bool IsValidPtrVectorBounds(uintptr_t beg, uintptr_t end, size_t elemBytes, size_t maxElems, size_t* outCount)
{
    if (beg == 0 && end == 0) {
        if (outCount) *outCount = 0;
        return true;
    }
    if (!IsPointerLikeX64((uint64_t)beg) || !IsPointerLikeX64((uint64_t)end) || end < beg) return false;
    const size_t diff = (size_t)(end - beg);
    if (elemBytes == 0 || (diff % elemBytes) != 0) return false;
    const size_t count = diff / elemBytes;
    if (count > maxElems) return false;
    if (outCount) *outCount = count;
    return true;
}

static bool RailBlockValidateSubblocks(__int64 blk, uintptr_t* outSubBeg, size_t* outSubCount)
{
    if (!IsPointerLikeX64((uint64_t)blk)) return false;
    uintptr_t subBeg = 0, subEnd = 0;
    if (!SafeReadPod((const void*)((uintptr_t)blk + RAIL_BLOCK_SUBBLOCKS_BEGIN_OFF), &subBeg) ||
        !SafeReadPod((const void*)((uintptr_t)blk + RAIL_BLOCK_SUBBLOCKS_END_OFF), &subEnd)) {
        return false;
    }
    size_t subCount = 0;
    if (!IsValidPtrVectorBounds(subBeg, subEnd, RAIL_SUBBLOCK_STRIDE, MAX_RAIL_BLOCK_SUBBLOCKS, &subCount)) return false;
    for (size_t i = 0; i < subCount; ++i) {
        const uintptr_t sub = subBeg + i * RAIL_SUBBLOCK_STRIDE;
        uintptr_t vehBeg = 0, vehEnd = 0;
        if (!SafeReadPod((const void*)(sub + RAIL_SUBBLOCK_VEH_REFS_BEGIN_OFF), &vehBeg) ||
            !SafeReadPod((const void*)(sub + RAIL_SUBBLOCK_VEH_REFS_END_OFF), &vehEnd)) {
            return false;
        }
        if (!IsValidPtrVectorBounds(vehBeg, vehEnd, 16u, 8192u, nullptr)) return false;
    }
    if (outSubBeg) *outSubBeg = subBeg;
    if (outSubCount) *outSubCount = subCount;
    return true;
}

static void ScrubVehicleRailBlockRefs(__int64 veh, __int64 blk)
{
    if (!IsPointerLikeX64((uint64_t)veh) || !blk) return;
    const uintptr_t v = (uintptr_t)veh;
    __int64 prevBlk = 0, curBlk = 0;
    bool cleared = false;
    if (SafeReadPod((const void*)(v + VEH_RAIL_BLOCK_PREV_OFFSET), &prevBlk) && prevBlk == blk) {
        if (SafeWritePod((void*)(v + VEH_RAIL_BLOCK_PREV_OFFSET), (__int64)0)) cleared = true;
    }
    if (SafeReadPod((const void*)(v + VEH_RAIL_BLOCK_CUR_OFFSET), &curBlk) && curBlk == blk) {
        if (SafeWritePod((void*)(v + VEH_RAIL_BLOCK_CUR_OFFSET), (__int64)0)) cleared = true;
    }
    if (cleared) {
        (void)SafeWritePod((void*)(v + VEH_RAIL_BLOCK_FLOAT_OFFSET), -1.0f);
        InterlockedIncrement(&g_rbScrubbedVehRefs);
    }
}

static void ScrubRailBlockFromVehicleSlice(__int64 blk, const __int64* vehs, size_t count)
{
    if (!blk || !vehs || count == 0 || !IsPointerLikeX64((uint64_t)(uintptr_t)vehs)) return;
    size_t i = 0;
    while (i < count) {
        bool faulted = false;
        volatile size_t cur = i;
        DiagLog_BeginSafeSeh();
        __try {
            for (size_t k = i; k < count; ++k) {
                cur = k;
                const __int64 veh = vehs[k];
                if (!IsPointerLikeX64((uint64_t)veh)) continue;
                const uintptr_t v = (uintptr_t)veh;
                bool cleared = false;
                if (*(__int64*)(v + VEH_RAIL_BLOCK_PREV_OFFSET) == blk) {
                    *(__int64*)(v + VEH_RAIL_BLOCK_PREV_OFFSET) = 0;
                    cleared = true;
                }
                if (*(__int64*)(v + VEH_RAIL_BLOCK_CUR_OFFSET) == blk) {
                    *(__int64*)(v + VEH_RAIL_BLOCK_CUR_OFFSET) = 0;
                    cleared = true;
                }
                if (cleared) {
                    *(float*)(v + VEH_RAIL_BLOCK_FLOAT_OFFSET) = -1.0f;
                    InterlockedIncrement(&g_rbScrubbedVehRefs);
                }
            }
            cur = count;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            SafeMem_InvalidatePointerCache();
            faulted = true;
        }
        DiagLog_EndSafeSeh();
        i = cur;
        if (faulted) {
            __int64 probe = 0;
            if (!SafeReadPod(vehs + i, &probe)) break;
            ++i;
        }
    }
}

static void ScrubRailBlockFromWorld(__int64 blk)
{
    if (!blk || !g_exeBase) return;
    uintptr_t vehBeg = 0, vehEnd = 0;
    if (!SafeReadPod(g_exeBase + VEC_VEHICLES_BEGIN_RVA, &vehBeg) ||
        !SafeReadPod(g_exeBase + VEC_VEHICLES_END_RVA, &vehEnd)) {
        return;
    }
    size_t count = 0;
    if (!IsValidPtrVectorBounds(vehBeg, vehEnd, sizeof(__int64), 200000u, &count) || count == 0) return;
    ScrubRailBlockFromVehicleSlice(blk, (const __int64*)vehBeg, count);
}

static bool EraseSubblockSlotZero(uintptr_t sub, uintptr_t vehBeg, uintptr_t vehEnd)
{
    if (vehEnd < vehBeg + 16u) return false;
    const size_t tailBytes = (size_t)(vehEnd - (vehBeg + 16u));
    if (tailBytes > 0) {
        bool moved = false;
        DiagLog_BeginSafeSeh();
        __try {
            memmove((void*)vehBeg, (const void*)(vehBeg + 16u), tailBytes);
            moved = true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            SafeMem_InvalidatePointerCache();
            moved = false;
        }
        DiagLog_EndSafeSeh();
        if (!moved) return false;
    }
    return SafeWritePod((void*)(sub + RAIL_SUBBLOCK_VEH_REFS_END_OFF), vehEnd - 16u);
}

static void UnlinkSlotFromOtherBlocks(__int64 /*blk*/, __int64 veh, RailBlockUnregisterVehFn unregFn)
{
    if (!IsPointerLikeX64((uint64_t)veh) || !unregFn) return;
    __int64 curBlk = 0, prevBlk = 0;
    (void)SafeReadPod((const void*)((uintptr_t)veh + VEH_RAIL_BLOCK_CUR_OFFSET), &curBlk);
    (void)SafeReadPod((const void*)((uintptr_t)veh + VEH_RAIL_BLOCK_PREV_OFFSET), &prevBlk);
    if (IsPointerLikeX64((uint64_t)curBlk)) unregFn(curBlk, veh);
    if (IsPointerLikeX64((uint64_t)prevBlk) && prevBlk != curBlk) unregFn(prevBlk, veh);
}

static void DrainSingleSubblock(__int64 blk, uintptr_t sub, RailBlockUnregisterVehFn unregFn)
{
    uintptr_t vehBeg = 0, vehEnd = 0;
    size_t initCount = 0;
    if (!SafeReadPod((const void*)(sub + RAIL_SUBBLOCK_VEH_REFS_BEGIN_OFF), &vehBeg) ||
        !SafeReadPod((const void*)(sub + RAIL_SUBBLOCK_VEH_REFS_END_OFF), &vehEnd) ||
        !IsValidPtrVectorBounds(vehBeg, vehEnd, 16u, 8192u, &initCount)) {
        return;
    }
    size_t budget = initCount + 8u;
    while (budget-- > 0) {
        if (!SafeReadPod((const void*)(sub + RAIL_SUBBLOCK_VEH_REFS_BEGIN_OFF), &vehBeg) ||
            !SafeReadPod((const void*)(sub + RAIL_SUBBLOCK_VEH_REFS_END_OFF), &vehEnd)) {
            break;
        }
        size_t countBefore = 0;
        if (!IsValidPtrVectorBounds(vehBeg, vehEnd, 16u, 8192u, &countBefore) || countBefore == 0) break;
        __int64 veh = 0;
        (void)SafeReadPod((const void*)vehBeg, &veh);
        UnlinkSlotFromOtherBlocks(blk, veh, unregFn);
        ScrubVehicleRailBlockRefs(veh, blk);

        uintptr_t afterBeg = 0, afterEnd = 0;
        size_t countAfter = countBefore;
        if (SafeReadPod((const void*)(sub + RAIL_SUBBLOCK_VEH_REFS_BEGIN_OFF), &afterBeg) &&
            SafeReadPod((const void*)(sub + RAIL_SUBBLOCK_VEH_REFS_END_OFF), &afterEnd) &&
            IsValidPtrVectorBounds(afterBeg, afterEnd, 16u, 8192u, &countAfter) &&
            countAfter >= countBefore) {
            if (unregFn && IsPointerLikeX64((uint64_t)veh)) unregFn(blk, veh);
            if (!SafeReadPod((const void*)(sub + RAIL_SUBBLOCK_VEH_REFS_BEGIN_OFF), &afterBeg) ||
                !SafeReadPod((const void*)(sub + RAIL_SUBBLOCK_VEH_REFS_END_OFF), &afterEnd) ||
                !IsValidPtrVectorBounds(afterBeg, afterEnd, 16u, 8192u, &countAfter) ||
                countAfter >= countBefore) {
                if (!EraseSubblockSlotZero(sub, vehBeg, vehEnd)) break;
            }
        }
    }
}

static void DrainRailBlockSubblocks(__int64 blk, RailBlockUnregisterVehFn unregFn)
{
    uintptr_t subBeg = 0;
    size_t subCount = 0;
    if (!RailBlockValidateSubblocks(blk, &subBeg, &subCount)) return;
    for (size_t i = 0; i < subCount; ++i) {
        DrainSingleSubblock(blk, subBeg + i * RAIL_SUBBLOCK_STRIDE, unregFn);
    }
}

static void HookedRailBlockUnregisterVeh(__int64 blk, __int64 veh)
{
    if (!RailBlockValidateSubblocks(blk, nullptr, nullptr)) {
        InterlockedIncrement(&g_rbInvalidBlockSkips);
        ScrubVehicleRailBlockRefs(veh, blk);
        const ULONGLONG now = GetTickCount64();
        if (g_rbLastInvalidLogMs == 0 || (now - g_rbLastInvalidLogMs) >= 10000ULL) {
            g_rbLastInvalidLogMs = now;
            Logf("republicmp  [RAIL_BLK] skipped invalid unregister blk=0x%llX veh=0x%llX skips=%ld",
                 (unsigned long long)blk, (unsigned long long)veh,
                 (long)InterlockedCompareExchange(&g_rbInvalidBlockSkips, 0, 0));
        }
        return;
    }
    if (g_origRailBlockUnregisterVeh) g_origRailBlockUnregisterVeh(blk, veh);
}

static void HookedRailBlockUnregisterAll(__int64 blk)
{
    if (SaveSync_IsWorldLoadInProgress() || SaveSync_IsShuttingDown()) {
        if (g_origRailBlockUnregisterAll) g_origRailBlockUnregisterAll(blk);
        return;
    }
    InterlockedIncrement(&g_rbUnregisterAllCalls);
    if (!RailBlockValidateSubblocks(blk, nullptr, nullptr)) {
        InterlockedIncrement(&g_rbInvalidBlockSkips);
        ScrubRailBlockFromWorld(blk);
        return;
    }
    DrainRailBlockSubblocks(blk, HookedRailBlockUnregisterVeh);
    ScrubRailBlockFromWorld(blk);
    if (g_origRailBlockUnregisterAll) g_origRailBlockUnregisterAll(blk);
}

static void HookedRailBlockDtor(__int64 blk)
{
    if (SaveSync_IsWorldLoadInProgress() || SaveSync_IsShuttingDown()) {
        if (g_origRailBlockDtor) g_origRailBlockDtor(blk);
        return;
    }
    InterlockedIncrement(&g_rbDtorScrubs);
    if (RailBlockValidateSubblocks(blk, nullptr, nullptr)) {
        DrainRailBlockSubblocks(blk, HookedRailBlockUnregisterVeh);
    }
    ScrubRailBlockFromWorld(blk);
    if (g_origRailBlockDtor) g_origRailBlockDtor(blk);
}

static void InstallRailBlockLifetimeHooks()
{
    (void)InstallInlineHook(g_exeBase + RVA_RAIL_BLOCK_UNREGISTER_ALL, (void*)HookedRailBlockUnregisterAll,
                            (void**)&g_origRailBlockUnregisterAll, kRailBlockUnregisterAllExpect,
                            sizeof(kRailBlockUnregisterAllExpect), "republicmp rail block unregister all");
    (void)InstallInlineHook(g_exeBase + RVA_RAIL_BLOCK_UNREGISTER_VEH, (void*)HookedRailBlockUnregisterVeh,
                            (void**)&g_origRailBlockUnregisterVeh, kRailBlockUnregisterVehExpect,
                            sizeof(kRailBlockUnregisterVehExpect), "republicmp rail block unregister veh");
    (void)InstallInlineHook(g_exeBase + RVA_RAIL_BLOCK_DTOR, (void*)HookedRailBlockDtor,
                            (void**)&g_origRailBlockDtor, kRailBlockDtorExpect,
                            sizeof(kRailBlockDtorExpect), "republicmp rail block dtor");
}

bool RoadSync_InstallPlanStartHooks()
{
    InstallRailBlockLifetimeHooks();
    bool a = InstallInlineHook(g_exeBase + PLAN_START_RVA, (void*)HookedPlanStart, (void**)&g_origPlanStart,
                               kPlanStartExpect, sizeof(kPlanStartExpect), "republicmp plan start");
    bool b = InstallInlineHook(g_exeBase + PLAN_START_EXCEPT_RVA, (void*)HookedPlanStartExcept,
                               (void**)&g_origPlanStartExcept, kPlanStartExceptExpect, sizeof(kPlanStartExceptExpect),
                               "republicmp plan start except");
    InstallInlineHook(g_exeBase + PLAN_COLLECT_UI_RVA, (void*)HookedPlanCollectUi, (void**)&g_origPlanCollectUi,
                      kPlanCollectUiExpect, sizeof(kPlanCollectUiExpect), "republicmp plan collect ui");
    InstallInlineHook(g_exeBase + LEFT_MENU_PLAN_UI_RVA, (void*)HookedLeftMenuPlanUi, (void**)&g_origLeftMenuPlanUi,
                      kLeftMenuPlanUiExpect, sizeof(kLeftMenuPlanUiExpect), "republicmp left menu plan ui");
    InstallInlineHook(g_exeBase + BOTTOM_BAR_PLAN_UI_RVA, (void*)HookedBottomBarPlanUi, (void**)&g_origBottomBarPlanUi,
                      kBottomBarPlanUiExpect, sizeof(kBottomBarPlanUiExpect), "republicmp bottom bar plan ui");
    PatchCallToCancelSeg(BOTTOM_BAR_CANCEL_CALL_RVA);
    PatchCallToCancelSeg(LEFT_MENU_CANCEL_CALL_RVA);
    // Patch SECOND_ROAD wrapper (0x3CF6F0) empty-segments guard at RVA 0x3CFA48:
    // When HookedRoadCommit intercepts a commit in Lockstep without pushing a segment,
    // segments_begin == segments_end (0 == 0). The original `je +0x11` (74 11) jumped to
    // 0x3CFA5B (`mov rbp, [rcx-8]`) and read `[0 - 8]` -> AV crash when building from an
    // existing road node. Redirecting to +0x0B lands on `je 0x1403D00C8` (0F 84 6B 06 00 00).
    BYTE* secRoadJe = g_exeBase + 0x3EEAA8;
    if (secRoadJe[0] == 0x74 && secRoadJe[1] == 0x11 &&
        secRoadJe[2 + 0x0B] == 0x0F && secRoadJe[2 + 0x0B + 1] == 0x84) {
        DWORD oldProt = 0;
        VirtualProtect(secRoadJe, 2, PAGE_EXECUTE_READWRITE, &oldProt);
        secRoadJe[1] = 0x0B;
        VirtualProtect(secRoadJe, 2, oldProt, &oldProt);
        FlushInstructionCache(GetCurrentProcess(), secRoadJe, 2);
    }
    return a && b;
}

template <typename MsgT, size_t CapN, typename PackFn>
static void FlushCapturedRoadQueue(MsgT (&queue)[CapN], volatile LONG& count, int wireTag, PackFn packFn)
{
    if (InterlockedCompareExchange(&count, 0, 0) <= 0) return;
    MsgT captured[CapN];
    EnterCriticalSection(&g_queueLock);
    int n = (int)InterlockedExchange(&count, 0);
    if (n > (int)CapN) n = (int)CapN;
    if (n > 0) memcpy(captured, queue, sizeof(MsgT) * (size_t)n);
    LeaveCriticalSection(&g_queueLock);
    for (int i = 0; i < n; i++) {
        static RoadSyncItem s_item; // large - game thread only
        memset(&s_item, 0, sizeof(s_item));
        s_item.tag = wireTag;
        packFn(s_item, captured[i]);
        SendOrQueue(s_item);
    }
}

static void SendPlanCaptures()
{
    FlushCapturedRoadQueue(g_planCaptures, g_planCaptureCount, ROAD_SYNC_WIRE_PLAN_START,
                           [](RoadSyncItem& item, const RoadSyncPlanStartMsg& m) { item.plan = m; item.plan.terrainFence = TerrainSync_GetFenceSeq(); });
}

static bool CallPlanStart(PlanStartFn fn, __int64 network, const RoadSyncPlanStartMsg& m)
{
    __try {
        fn(network, m.dollars ? 1 : 0, m.rubles ? 1 : 0, m.count, m.group);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool CallCancelAllPlanned(__int64 network, int category, int* outRemoved)
{
    *outRemoved = 0;
    __try {
        __int64* begin = *(__int64**)(network + MGR_SEGMENTS_BEGIN_OFFSET);
        __int64* end = *(__int64**)(network + MGR_SEGMENTS_END_OFFSET);
        if (begin && end > begin) {
            for (long long i = (end - begin) - 1; i >= 0; --i) {
                __int64 seg = begin[i];
                if (!seg || *(unsigned char*)(seg + EDGE_PLANNED_OFFSET) == 0) continue;
                UntagPlannedSegment(seg);
                ((CancelSegFn)(g_exeBase + CANCEL_SEG_RVA))(network, seg, 0, -1, 0);
                (*outRemoved)++;
                begin = *(__int64**)(network + MGR_SEGMENTS_BEGIN_OFFSET);
                end = *(__int64**)(network + MGR_SEGMENTS_END_OFFSET);
                if (!begin || end <= begin) break;
                if (i > end - begin) i = end - begin;
            }
        }
        ((void(*)(__int64))(g_exeBase + 0x521440))(network);
        if (category == ROAD_SYNC_CATEGORY_RAIL) {
            ((void(*)(__int64))(g_exeBase + 0x5B8F50))(GetWorldThisPtr() + 0xF9A8);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static size_t GetConstructionsVectorCount()
{
    if (!g_exeBase) return 0;
    const long long n = SafeCountStdVector(g_exeBase + VEC_CONSTRUCTIONS_BEGIN_RVA, sizeof(void*));
    return n > 0 ? (size_t)n : 0u;
}

static void RegisterNewConstructionsForOwner(size_t countBefore, int owner)
{
    if (!TwoStates_IsActive() || (owner != 1 && owner != 2) || !g_exeBase) return;
    uintptr_t ptrs[2] = { 0, 0 };
    if (!SafeMemcpyPod(ptrs, g_exeBase + VEC_CONSTRUCTIONS_BEGIN_RVA, sizeof(ptrs))) return;
    if (!IsPointerLikeX64(ptrs[0]) || ptrs[1] <= ptrs[0] || ((ptrs[1] - ptrs[0]) & 7u) != 0) return;
    const size_t countAfter = (size_t)((ptrs[1] - ptrs[0]) / sizeof(void*));
    if (countAfter <= countBefore || countAfter > 2000000u) return;
    const uintptr_t* arr = (const uintptr_t*)ptrs[0];
    for (size_t i = countBefore; i < countAfter; ++i) {
        uintptr_t bldPtr = 0;
        if (!SafeReadPod(&arr[i], &bldPtr) || !IsPointerLikeX64(bldPtr)) continue;
        float x = 0.0f, z = 0.0f;
        if (SafeReadPod((const BYTE*)bldPtr + OBJ_POS_OFFSET, &x) &&
            SafeReadPod((const BYTE*)bldPtr + OBJ_POS_OFFSET + 8, &z)) {
            TwoStates_RegisterBuildingOwner(TwoStates_BuildingPosKey(x, z), owner);
        }
    }
}

void RoadSync_FormatStartedSummary(const char* noun, bool ok, int started, int senderStarted,
                                   bool fromLockstep, char* outBuf, size_t outCap)
{
    if (!outBuf || outCap == 0) return;
    const char* label = (noun && noun[0]) ? noun : "item(s)";
    if (fromLockstep) {
        _snprintf_s(outBuf, outCap, _TRUNCATE, "%d %s started (lockstep)", started, label);
    } else {
        _snprintf_s(outBuf, outCap, _TRUNCATE, "%d %s started here, %d on the sender%s",
                    started, label, senderStarted,
                    (ok && started != senderStarted) ? " (DIFFERENT)" : "");
    }
}

static void ApplyPlanStartAndAck(const RoadSyncPlanStartMsg& m, bool fromLockstep = false)
{
    const RoadSyncCategoryInfo* info = RoadSync_GetCategoryInfo(m.category);
    __int64 network = 0;
    if (info)
        SafeReadPod((const void*)(GetWorldThisPtr() + info->managerOffset), &network);
    int cmdOwner = TwoStates_GetCommandOwner();
    if (cmdOwner == 0) cmdOwner = TwoStates_LocalState();
    ScopedPlannedSegMask mask(network, cmdOwner, false);
    if (m.exceptGroup == 2) {
        if (!network) {
            SendAck(m.seq, m.category, false, 1);
            return;
        }
        int removed = 0;
        InterlockedIncrement(&g_applyingSegment);
        TerrainSync_BeginForeignReplay();
        bool ok = CallCancelAllPlanned(network, m.category, &removed);
        TerrainSync_EndForeignReplay();
        InterlockedDecrement(&g_applyingSegment);
        Logf("republicmp  ROAD_SYNC: cancel all planned %s - %s: %d plan(s) removed",
             CategoryName(m.category), ok ? "applied" : "THREW", removed);
        SendAck(m.seq, m.category, ok, 1);
        return;
    }
    PlanStartFn fn = m.exceptGroup
        ? (g_origPlanStartExcept ? g_origPlanStartExcept : (PlanStartFn)(g_exeBase + PLAN_START_EXCEPT_RVA))
        : (g_origPlanStart ? g_origPlanStart : (PlanStartFn)(g_exeBase + PLAN_START_RVA));
    if (!network || !fn) {
        Logf("republicmp  ROAD_SYNC: plan start seq=%d %s - no network here, skipped", m.seq, CategoryName(m.category));
        SendAck(m.seq, m.category, false, 1);
        return;
    }
    bool except = m.exceptGroup != 0;
    int before = CountStartablePlans(network, except, m.count, m.group);
    const size_t conBefore = GetConstructionsVectorCount();
    // The new sites take the sender's build mode, not this PC's: with
    // "rubles" here a realistic plan from the other PC finished at once.
    BuildMode mine = BuildMode_Read();
    BuildMode_Write(m.mode);
    InterlockedIncrement(&g_applyingSegment);
    TerrainSync_BeginForeignReplay();
    bool ok = CallPlanStart(fn, network, m);
    TerrainSync_EndForeignReplay();
    InterlockedDecrement(&g_applyingSegment);
    BuildMode_Write(mine);
    if (ok) RegisterNewConstructionsForOwner(conBefore, cmdOwner);
    if (ok && fromLockstep && Determinism_IsActive()) BuildSync_DrainPendingLevellingQueue(GetWorldThisPtr());
    int started = before - CountStartablePlans(network, except, m.count, m.group);
    char theirs[96];
    char summary[128];
    RoadSync_FormatStartedSummary("plan(s)", ok, started, m.started, fromLockstep, summary, sizeof(summary));
    Logf("republicmp  ROAD_SYNC: plan start seq=%d %s dollars=%d rubles=%d pay=%s - %s: %s",
         m.seq, CategoryName(m.category), m.dollars, m.rubles, BuildMode_Describe(m.mode, theirs, sizeof(theirs)),
         ok ? "applied" : "THREW", summary);
    SendAck(m.seq, m.category, ok && started > 0, 1);
}

// ---------------------------------------------------------------------------
// Group construction tools (see RoadSyncGroupToolMsg)
// ---------------------------------------------------------------------------

#define GROUP_TOOL_RVA 0x237170
#define CTRL_RECT_DEMOLISH_RVA 0x22E8C0
#define CTRL_RECT_UPGRADE_RVA 0x22F580
#define SHIFT_CANCEL_PLAN_RVA 0x22F270
#define GROUP_TOOL_YAW_RVA 0xA33DE0   // float: camera yaw that turns the box
#define GROUP_TOOL_DOWN_RVA 0xA9EF50  // byte: mouse button held
#define GROUP_TOOL_PRESS_RVA 0xA9EF51 // byte: mouse button pressed this frame
#define WORLD_GROUP_BOX_OFFSET 0x14014
#define WORLD_GROUP_DRAG_OFFSET 0x140eb
#define WORLD_CURSOR_OFFSET 0xf9c
#define GROUP_CAPTURE_MAX 8

// mov rax,rsp / push rbp,rsi,rdi,r12,r13,r14,r15 / lea rbp,[rsp-70h] - 19 bytes
static const unsigned char kGroupToolExpect[19] = { 0x48, 0x8B, 0xC4, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x6C, 0x24, 0x90 };

typedef __int64 (*GroupToolFn)(__int64 world, int mode);
static GroupToolFn g_origGroupTool = nullptr;

static RoadSyncGroupToolMsg g_groupCaptures[GROUP_CAPTURE_MAX];
static volatile LONG g_groupCaptureCount = 0;

// What the commit reads besides the menus (replay_menus.h closes those).
struct GroupToolState {
    float box[6];
    float cursor[3];
    float yaw;
    unsigned char drag, down, press;
};

static void ReadGroupToolState(__int64 world, GroupToolState& s)
{
    BYTE* exe = g_exeBase;
    memcpy(s.box, (void*)(world + WORLD_GROUP_BOX_OFFSET), sizeof(s.box));
    memcpy(s.cursor, (void*)(world + WORLD_CURSOR_OFFSET), sizeof(s.cursor));
    s.yaw = *(float*)(exe + GROUP_TOOL_YAW_RVA);
    s.drag = *(unsigned char*)(world + WORLD_GROUP_DRAG_OFFSET);
    s.down = exe[GROUP_TOOL_DOWN_RVA];
    s.press = exe[GROUP_TOOL_PRESS_RVA];
}

static void WriteGroupToolState(__int64 world, const GroupToolState& s)
{
    BYTE* exe = g_exeBase;
    memcpy((void*)(world + WORLD_GROUP_BOX_OFFSET), s.box, sizeof(s.box));
    memcpy((void*)(world + WORLD_CURSOR_OFFSET), s.cursor, sizeof(s.cursor));
    *(float*)(exe + GROUP_TOOL_YAW_RVA) = s.yaw;
    *(unsigned char*)(world + WORLD_GROUP_DRAG_OFFSET) = s.drag;
    exe[GROUP_TOOL_DOWN_RVA] = s.down;
    exe[GROUP_TOOL_PRESS_RVA] = s.press;
}

// Planned pieces (edge +0x140 = 1) over every network the tool walks.
static int CountPlannedPieces(__int64 world)
{
    int n = 0;
    __try {
        int networks = *(int*)(world + WORLD_NETWORK_COUNT_OFFSET);
        for (int k = 0; k < networks && k < 256; k++) {
            __int64 network = *(__int64*)(world + WORLD_NETWORK_ENTRIES_OFFSET + (__int64)k * WORLD_NETWORK_ENTRY_SIZE);
            if (!network) continue;
            __int64* begin = *(__int64**)(network + MGR_SEGMENTS_BEGIN_OFFSET);
            __int64* end = *(__int64**)(network + MGR_SEGMENTS_END_OFFSET);
            if (!begin || end < begin) continue;
            for (__int64* p = begin; p < end; p++)
                if (*p && *(unsigned char*)(*p + EDGE_PLANNED_OFFSET) == 1) n++;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return n;
}

static bool IsModalUiBlocked(__int64 world)
{
    if (!IsPointerLikeX64((uint64_t)world)) return false;
    int32_t modalI32 = 0;
    unsigned char modalU8 = 0;
    if (SafeReadPod((const void*)(world + WORLD_MODAL_BLOCK_I32_OFFSET), &modalI32) && modalI32 != 0)
        return true;
    if (SafeReadPod((const void*)(world + WORLD_MODAL_BLOCK_U8_OFFSET), &modalU8) && modalU8 != 0)
        return true;
    return false;
}

static const unsigned char kFreeLandscapeBoundsExpect[8] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x60, 0x80, 0x3D
};

static bool IsFreeLandscapeCursorOutOfBounds(__int64 world, const float cursor[3])
{
    if (!g_exeBase || !cursor) return false;
    const BYTE* fn = g_exeBase + FREE_LANDSCAPE_BOUNDS_CHECK_RVA;
    bool callable = SafeOriginalBytesMatch(fn, kFreeLandscapeBoundsExpect, sizeof(kFreeLandscapeBoundsExpect));
    if (!callable) {
        BYTE stub[12] = {};
        callable = SafeMemcpyPod(stub, fn, sizeof(stub)) &&
                   (stub[0] == 0xC3u || stub[0] == 0xE9u ||
                    (stub[0] == 0x48u && stub[1] == 0xB8u && stub[10] == 0xFFu && stub[11] == 0xE0u));
    }
    if (!callable) return false;
    typedef unsigned char (*FreeLandscapeBoundsCheckFn)(__int64, const float*);
    float posCopy[3] = { cursor[0], cursor[1], cursor[2] };
    return reinterpret_cast<FreeLandscapeBoundsCheckFn>(const_cast<BYTE*>(fn))(world, posCopy) != 0;
}

static bool CheckGroupToolCommit(__int64 world, int mode, GroupToolState& outState)
{
    __try {
        BYTE* w = (BYTE*)world;
        ReadGroupToolState(world, outState);
        if (w[0xfec] || w[0xfee] || w[0xff3]) return false;
        if (mode >= 0 && mode <= 3) {
            if (mode < 2 && w[WORLD_REALISTIC_MODE_OFFSET] != 0) return false;
            if (w[WORLD_FREE_LANDSCAPE_OFFSET] != 0 &&
                IsFreeLandscapeCursorOutOfBounds(world, outState.cursor)) {
                return false;
            }
        }
        if (IsModalUiBlocked(world)) return false;
        return !outState.down && outState.drag;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static __int64 HookedGroupTool(__int64 world, int mode)
{
    if (SaveSync_GetState() == SESSION_IDLE && !Determinism_SessionRunning() && !IsDualTestbed())
        return g_origGroupTool(world, mode);

    if (InterlockedCompareExchange(&g_applyingSegment, 0, 0) == 0 &&
        (SaveSync_IsWaitingLobbyActive() || (NativeMenu_IsHostOnNextLoad() && SaveSync_GetState() != SESSION_IDLE && SaveSync_IsWorldLoaded()))) {
        SafeWritePod((void*)(world + WORLD_GROUP_DRAG_OFFSET), (unsigned char)0);
        return 0;
    }
    // Lockstep: the commit frame becomes a command; this PC drops its drag
    // mark instead of committing, so the next frame does not commit again.
    if (Commands_TakeLocal() && InterlockedCompareExchange(&g_applyingSegment, 0, 0) == 0) {
        GroupToolState s = {};
        if (!CheckGroupToolCommit(world, mode, s)) {
            ScopedPlannedSegMask mask(world, TwoStates_IsActive() ? TwoStates_LocalState() : 0, true);
            return g_origGroupTool(world, mode);
        }
        const char* grpBuildDesc = Tr("групповое строительство", "group construction");
        if (!TwoStates_CheckBuildAllowed(s.box[0], s.box[2], grpBuildDesc) ||
            !TwoStates_CheckBuildAllowed(s.box[3], s.box[5], grpBuildDesc)) {
            SafeWritePod((void*)(world + WORLD_GROUP_DRAG_OFFSET), (unsigned char)0);
            return 0;
        }
        RoadSyncGroupToolMsg m = {};
        m.category = ROAD_SYNC_GROUP_TOOL_CATEGORY;
        m.mode = mode;
        memcpy(m.box, s.box, sizeof(m.box));
        memcpy(m.cursor, s.cursor, sizeof(m.cursor));
        m.yaw = s.yaw;
        m.buildMode = BuildMode_Read();
        Commands_Submit(LS_CMD_GROUP_TOOL, &m, sizeof(m));
        SafeWritePod((void*)(world + WORLD_GROUP_DRAG_OFFSET), (unsigned char)0);
        return 0;
    }
    if (!g_connected || InterlockedCompareExchange(&g_applyingSegment, 0, 0) != 0) {
        int owner = (InterlockedCompareExchange(&g_applyingSegment, 0, 0) == 0 && TwoStates_IsActive()) ? TwoStates_LocalState() : 0;
        ScopedPlannedSegMask mask(world, owner, true);
        return g_origGroupTool(world, mode);
    }

    // The commit frame as the game decides it (menus closed, button up, a
    // drag marked); every other frame only tracks the drag.
    GroupToolState s = {};
    if (!CheckGroupToolCommit(world, mode, s)) {
        ScopedPlannedSegMask mask(world, TwoStates_IsActive() ? TwoStates_LocalState() : 0, true);
        return g_origGroupTool(world, mode);
    }

    ScopedPlannedSegMask mask(world, TwoStates_IsActive() ? TwoStates_LocalState() : 0, true);
    int before = CountPlannedPieces(world);
    __int64 result = g_origGroupTool(world, mode);
    int started = before - CountPlannedPieces(world);
    EnterCriticalSection(&g_queueLock);
    const LONG idx = InterlockedCompareExchange(&g_groupCaptureCount, 0, 0);
    if (idx >= 0 && idx < GROUP_CAPTURE_MAX) {
        RoadSyncGroupToolMsg& m = g_groupCaptures[idx];
        memset(&m, 0, sizeof(m));
        m.category = ROAD_SYNC_GROUP_TOOL_CATEGORY;
        m.mode = mode;
        memcpy(m.box, s.box, sizeof(m.box));
        memcpy(m.cursor, s.cursor, sizeof(m.cursor));
        m.yaw = s.yaw;
        m.buildMode = BuildMode_Read();
        m.started = started;
        InterlockedIncrement(&g_groupCaptureCount);
    }
    LeaveCriticalSection(&g_queueLock);
    return result;
}

static void HandleCtrlRectTool(__int64 world, int mode, unsigned int rva)
{
    typedef void (*RectToolFn)(__int64);
    RectToolFn orig = (RectToolFn)(g_exeBase + rva);
    if (SaveSync_GetState() == SESSION_IDLE && !Determinism_SessionRunning() && !IsDualTestbed()) {
        orig(world);
        return;
    }
    if (InterlockedCompareExchange(&g_applyingSegment, 0, 0) == 0 &&
        (SaveSync_IsWaitingLobbyActive() || (NativeMenu_IsHostOnNextLoad() && SaveSync_GetState() != SESSION_IDLE && SaveSync_IsWorldLoaded()))) {
        __try { *(unsigned char*)(world + WORLD_GROUP_DRAG_OFFSET) = 0; } __except (EXCEPTION_EXECUTE_HANDLER) {}
        return;
    }
    if (Commands_TakeLocal() && InterlockedCompareExchange(&g_applyingSegment, 0, 0) == 0) {
        GroupToolState s = {};
        if (!CheckGroupToolCommit(world, mode, s)) {
            orig(world);
            return;
        }
        const char* grpDemDesc = Tr("групповой снос", "group demolition");
        const char* grpUpgDesc = Tr("групповая модернизация", "group upgrade");
        bool allowed = mode == 10
            ? (TwoStates_CheckDemolishAllowed(s.box[0], s.box[2], grpDemDesc) &&
               TwoStates_CheckDemolishAllowed(s.box[3], s.box[5], grpDemDesc))
            : (TwoStates_CheckBuildAllowed(s.box[0], s.box[2], grpUpgDesc) &&
               TwoStates_CheckBuildAllowed(s.box[3], s.box[5], grpUpgDesc));
        if (!allowed) {
            *(unsigned char*)(world + WORLD_GROUP_DRAG_OFFSET) = 0;
            return;
        }
        RoadSyncGroupToolMsg m = {};
        m.category = ROAD_SYNC_GROUP_TOOL_CATEGORY;
        m.mode = mode;
        memcpy(m.box, s.box, sizeof(m.box));
        memcpy(m.cursor, s.cursor, sizeof(m.cursor));
        m.yaw = s.yaw;
        m.buildMode = BuildMode_Read();
        __try {
            const char* tool = *(const char**)(world + 0xD4C8);
            if (tool) strncpy_s(m.toolName, sizeof(m.toolName), tool, _TRUNCATE);
            for (int c = 0; c < ROAD_SYNC_CATEGORY_COUNT; c++) {
                __int64 mgr = *(__int64*)(world + g_categories[c].managerOffset);
                if (mgr) {
                    m.managerTypes[c] = *(int*)(mgr + MGR_TYPE_OFFSET);
                    m.managerVariants[c] = *(int*)(mgr + MGR_VARIANT_OFFSET);
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        Commands_Submit(LS_CMD_GROUP_TOOL, &m, sizeof(m));
        *(unsigned char*)(world + WORLD_GROUP_DRAG_OFFSET) = 0;
        return;
    }
    orig(world);
}

void RoadSync_CtrlRectDemolishTool(__int64 world)
{
    HandleCtrlRectTool(world, 10, CTRL_RECT_DEMOLISH_RVA);
}

void RoadSync_CtrlRectUpgradeTool(__int64 world)
{
    HandleCtrlRectTool(world, 11, CTRL_RECT_UPGRADE_RVA);
}

static bool CheckShiftCancelClicked(__int64 world, const BYTE* press, float* outCx, float* outCz)
{
    __try {
        const BYTE* w = (const BYTE*)world;
        if (w[TOOL_GUARD1_OFFSET] || w[TOOL_GUARD2_OFFSET] || w[TOOL_GUARD3_OFFSET] ||
            IsModalUiBlocked(world) || *press == 0)
            return false;
        *outCx = *(const float*)(world + WORLD_CURSOR_OFFSET);
        *outCz = *(const float*)(world + WORLD_CURSOR_OFFSET + 8);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void FillShiftCancelMsg(__int64 world, RoadSyncGroupToolMsg& m)
{
    __try {
        memcpy(m.box, (const void*)(world + 0xF90), 12);
        memcpy(m.box + 3, (const void*)(g_exeBase + 0xA33DD0), 12);
        memcpy(m.cursor, (const void*)(world + WORLD_CURSOR_OFFSET), 12);
        m.buildMode = BuildMode_Read();
        const char* tool = *(const char**)(world + 0xD4C8);
        if (tool) strncpy_s(m.toolName, sizeof(m.toolName), tool, _TRUNCATE);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void RoadSync_ShiftCancelTool(__int64 world)
{
    typedef void (*ShiftCancelFn)(__int64);
    ShiftCancelFn orig = (ShiftCancelFn)(g_exeBase + SHIFT_CANCEL_PLAN_RVA);
    if (SaveSync_GetState() == SESSION_IDLE && !Determinism_SessionRunning() && !IsDualTestbed()) {
        orig(world);
        return;
    }
    if (InterlockedCompareExchange(&g_applyingSegment, 0, 0) == 0 &&
        (SaveSync_IsWaitingLobbyActive() || (NativeMenu_IsHostOnNextLoad() && SaveSync_GetState() != SESSION_IDLE && SaveSync_IsWorldLoaded()))) {
        return;
    }
    if (Commands_TakeLocal() && InterlockedCompareExchange(&g_applyingSegment, 0, 0) == 0) {
        BYTE* press = g_exeBase + GROUP_TOOL_PRESS_RVA;
        float cx = 0.0f, cz = 0.0f;
        if (CheckShiftCancelClicked(world, press, &cx, &cz)) {
            if (TwoStates_CheckDemolishAllowed(cx, cz, Tr("отмена планируемого участка", "cancelling planned segment"))) {
                RoadSyncGroupToolMsg m = {};
                m.category = ROAD_SYNC_GROUP_TOOL_CATEGORY;
                m.mode = 12;
                FillShiftCancelMsg(world, m);
                Commands_Submit(LS_CMD_GROUP_TOOL, &m, sizeof(m));
            }
            BYTE savedPress = *press;
            *press = 0;
            {
                ScopedPlannedSegMask mask(world, TwoStates_IsActive() ? TwoStates_LocalState() : 0, true);
                orig(world);
            }
            *press = savedPress;
            return;
        }
    }
    int owner = (InterlockedCompareExchange(&g_applyingSegment, 0, 0) == 0 && TwoStates_IsActive()) ? TwoStates_LocalState() : 0;
    ScopedPlannedSegMask mask(world, owner, true);
    orig(world);
}

bool RoadSync_InstallGroupToolHook()
{
    return InstallInlineHook(g_exeBase + GROUP_TOOL_RVA, (void*)HookedGroupTool, (void**)&g_origGroupTool,
                             kGroupToolExpect, sizeof(kGroupToolExpect), "republicmp group tool");
}

static void SendGroupToolCaptures()
{
    FlushCapturedRoadQueue(g_groupCaptures, g_groupCaptureCount, ROAD_SYNC_WIRE_GROUP_TOOL,
                           [](RoadSyncItem& item, const RoadSyncGroupToolMsg& m) { item.group = m; item.group.terrainFence = TerrainSync_GetFenceSeq(); });
}

static bool CallGroupTool(__int64 world, const RoadSyncGroupToolMsg& m)
{
    __try {
        if (m.mode >= 0 && m.mode <= 3) {
            BYTE* w = (BYTE*)world;
            int32_t savedModalI32 = *(int32_t*)(world + WORLD_MODAL_BLOCK_I32_OFFSET);
            unsigned char savedModalU8 = *(unsigned char*)(world + WORLD_MODAL_BLOCK_U8_OFFSET);
            unsigned char savedRealistic = w[WORLD_REALISTIC_MODE_OFFSET];
            unsigned char savedFreeLandscape = w[WORLD_FREE_LANDSCAPE_OFFSET];
            __try {
                *(int32_t*)(world + WORLD_MODAL_BLOCK_I32_OFFSET) = 0;
                *(unsigned char*)(world + WORLD_MODAL_BLOCK_U8_OFFSET) = 0;
                w[WORLD_REALISTIC_MODE_OFFSET] = 0;
                w[WORLD_FREE_LANDSCAPE_OFFSET] = 0;
                g_origGroupTool(world, m.mode);
            } __finally {
                w[WORLD_FREE_LANDSCAPE_OFFSET] = savedFreeLandscape;
                w[WORLD_REALISTIC_MODE_OFFSET] = savedRealistic;
                *(unsigned char*)(world + WORLD_MODAL_BLOCK_U8_OFFSET) = savedModalU8;
                *(int32_t*)(world + WORLD_MODAL_BLOCK_I32_OFFSET) = savedModalI32;
            }
            return true;
        }
        static char s_fakeToolRecord[0x400];
        memset(s_fakeToolRecord, 0, sizeof(s_fakeToolRecord));
        strncpy_s(s_fakeToolRecord, sizeof(s_fakeToolRecord), m.toolName, _TRUNCATE);
        void* savedTool = *(void**)(world + 0xD4C8);
        int32_t savedModalI32 = *(int32_t*)(world + WORLD_MODAL_BLOCK_I32_OFFSET);
        unsigned char savedModalU8 = *(unsigned char*)(world + WORLD_MODAL_BLOCK_U8_OFFSET);
        __try {
            *(void**)(world + 0xD4C8) = s_fakeToolRecord;
            *(int32_t*)(world + WORLD_MODAL_BLOCK_I32_OFFSET) = 0;
            *(unsigned char*)(world + WORLD_MODAL_BLOCK_U8_OFFSET) = 0;
            if (m.mode == 10) {
                ((void(*)(__int64))(g_exeBase + CTRL_RECT_DEMOLISH_RVA))(world);
            } else if (m.mode == 11) {
                int savedTypes[ROAD_SYNC_CATEGORY_COUNT] = {};
                int savedVars[ROAD_SYNC_CATEGORY_COUNT] = {};
                for (int c = 0; c < ROAD_SYNC_CATEGORY_COUNT; c++) {
                    __int64 mgr = *(__int64*)(world + g_categories[c].managerOffset);
                    if (mgr) {
                        savedTypes[c] = *(int*)(mgr + MGR_TYPE_OFFSET);
                        savedVars[c] = *(int*)(mgr + MGR_VARIANT_OFFSET);
                        *(int*)(mgr + MGR_TYPE_OFFSET) = m.managerTypes[c];
                        *(int*)(mgr + MGR_VARIANT_OFFSET) = m.managerVariants[c];
                    }
                }
                __try {
                    ((void(*)(__int64))(g_exeBase + CTRL_RECT_UPGRADE_RVA))(world);
                } __finally {
                    for (int c = 0; c < ROAD_SYNC_CATEGORY_COUNT; c++) {
                        __int64 mgr = *(__int64*)(world + g_categories[c].managerOffset);
                        if (mgr) {
                            *(int*)(mgr + MGR_TYPE_OFFSET) = savedTypes[c];
                            *(int*)(mgr + MGR_VARIANT_OFFSET) = savedVars[c];
                        }
                    }
                }
            } else if (m.mode == 12) {
                RoadReplayInputGuard inputGuard = {};
                ApplyRoadReplayInputGuard((uintptr_t)g_exeBase, world, m.cursor, &inputGuard);
                __try {
                    memcpy((void*)(world + WORLD_MOUSE_RAY_OFFSET), m.box, 12);
                    memcpy((void*)(g_exeBase + CAMERA_EYE_RVA), m.box + 3, 12);
                    g_exeBase[GROUP_TOOL_PRESS_RVA] = 1;
                    ((void(*)(__int64))(g_exeBase + SHIFT_CANCEL_PLAN_RVA))(world);
                } __finally {
                    RestoreRoadReplayInputGuard((uintptr_t)g_exeBase, world, &inputGuard);
                }
            }
        } __finally {
            *(int32_t*)(world + WORLD_MODAL_BLOCK_I32_OFFSET) = savedModalI32;
            *(unsigned char*)(world + WORLD_MODAL_BLOCK_U8_OFFSET) = savedModalU8;
            *(void**)(world + 0xD4C8) = savedTool;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static ScopeBox BuildGroupToolScopeBox(const RoadSyncGroupToolMsg& m, float* outMargin)
{
    ScopeBox box = {};
    if (m.mode == 12) {
        BoxAdd(box, m.cursor);
        if (outMargin) *outMargin = SCOPE_ROAD_MARGIN * 3.0f;
    } else {
        BoxAdd(box, m.box);
        BoxAdd(box, m.box + 3);
        BoxAdd(box, m.cursor);
        if (outMargin) *outMargin = SCOPE_ROAD_MARGIN * 2.0f;
    }
    return box;
}

    // The menus are already closed by the caller's ReplayUiScope.
static void ApplyGroupToolAndAck(const RoadSyncGroupToolMsg& m, bool fromLockstep = false)
{
    __int64 world = GetWorldThisPtr();
    bool validMode = (m.mode >= 0 && m.mode <= 3) || (m.mode >= 10 && m.mode <= 12);
    bool canRun = validMode && ((m.mode <= 3) ? (g_origGroupTool != nullptr) : (g_exeBase != nullptr));
    if (!canRun) {
        Logf("republicmp  ROAD_SYNC: group tool seq=%d mode %d - not applied", m.seq, m.mode);
        SendAck(m.seq, m.category, false, 1);
        return;
    }
    int cmdOwner = TwoStates_GetCommandOwner();
    if (cmdOwner == 0) cmdOwner = TwoStates_LocalState();
    ScopedPlannedSegMask mask(world, (m.mode <= 3 || m.mode == 12) ? cmdOwner : 0, true);
    // All of it lives in the exe image (the world object is a global).
    GroupToolState own, replay;
    int before = CountPlannedPieces(world);
    const size_t conBefore = (m.mode <= 3) ? GetConstructionsVectorCount() : 0u;
    BuildMode mine = BuildMode_Read();
    ReadGroupToolState(world, own);
    memcpy(replay.box, m.box, sizeof(replay.box));
    memcpy(replay.cursor, m.cursor, sizeof(replay.cursor));
    replay.yaw = m.yaw;
    replay.drag = 1;
    replay.down = 0;
    replay.press = 0;
    WriteGroupToolState(world, replay);
    BuildMode_Write(m.buildMode);
    float scopeMargin = SCOPE_ROAD_MARGIN * 2.0f;
    ScopeBox scopeBox = BuildGroupToolScopeBox(m, &scopeMargin);
    bool scoped = BeginScope(scopeBox, scopeMargin);
    InterlockedIncrement(&g_applyingSegment);
    TerrainSync_BeginForeignReplay();
    bool ok = CallGroupTool(world, m);
    TerrainSync_EndForeignReplay();
    InterlockedDecrement(&g_applyingSegment);
    if (scoped) ViewListScope_End();
    WriteGroupToolState(world, own); // this PC's own drag, cursor, camera and input
    BuildMode_Write(mine);
    if (ok && m.mode <= 3) RegisterNewConstructionsForOwner(conBefore, cmdOwner);
    if (ok && fromLockstep && m.mode <= 3 && Determinism_IsActive()) BuildSync_DrainPendingLevellingQueue(world);
    int started = before - CountPlannedPieces(world);
    char theirs[96];
    char summary[128];
    RoadSync_FormatStartedSummary("planned piece(s)", ok, started, m.started, fromLockstep, summary, sizeof(summary));
    Logf("republicmp  ROAD_SYNC: group tool seq=%d mode %d pay=%s - %s: %s",
         m.seq, m.mode, BuildMode_Describe(m.buildMode, theirs, sizeof(theirs)), ok ? "applied" : "THREW",
         summary);
    SendAck(m.seq, m.category, ok, 1);
}

bool RoadSync_ApplyCommandPlanStart(const RoadSyncPlanStartMsg& msg)
{
    ApplyPlanStartAndAck(msg, true); // the ack goes nowhere without the replay channel
    return true;
}

bool RoadSync_ApplyCommandGroupTool(const RoadSyncGroupToolMsg& msg)
{
    ReplayUiScope menus;
    ApplyGroupToolAndAck(msg, true);
    return true;
}

struct LsDirEntry {
    __int64 seg;
    int direction;
};
static std::vector<LsDirEntry> g_lsDirections;

void RoadSync_LockstepDirectionsBaseline()
{
    g_lsDirections.clear();
    const int n = ReadFactoryDirections();
    if (n <= 0) return;
    g_lsDirections.resize((size_t)n);
    for (int i = 0; i < n; i++) {
        g_lsDirections[(size_t)i] = { g_dirSnapshot[i].seg, g_dirSnapshot[i].direction };
    }
    std::sort(g_lsDirections.begin(), g_lsDirections.end(),
              [](const LsDirEntry& a, const LsDirEntry& b) { return a.seg < b.seg; });
}

void RoadSync_LockstepDirectionsDetect()
{
    const int n = ReadFactoryDirections();
    if (n <= 0 || g_lsDirections.empty()) return;
    for (int i = 0; i < n; i++) {
        const DirSnapshot& s = g_dirSnapshot[i];
        auto it = std::lower_bound(g_lsDirections.begin(), g_lsDirections.end(), s.seg,
                                   [](const LsDirEntry& a, __int64 seg) { return a.seg < seg; });
        if (it == g_lsDirections.end() || it->seg != s.seg || it->direction == s.direction) continue;
        const char* dirDesc = Tr("изменение направления чужого соединения", "changing foreign connection direction");
        RoadSyncDirectionMsg m = {};
        m.category = ROAD_SYNC_CATEGORY_FACTORYCONN;
        m.piece = s.piece;
        m.direction = s.direction;
        if (!TwoStates_CheckBuildAllowed(s.piece.segStart[0], s.piece.segStart[2], dirDesc) ||
            !TwoStates_CheckBuildAllowed(s.piece.segEnd[0], s.piece.segEnd[2], dirDesc)) {
            RoadSyncDirectionMsg back = m;
            back.direction = it->direction;
            int local = 0;
            ApplyDirection(back, &local);
            continue;
        }
        Commands_Submit(LS_CMD_DIRECTION, &m, sizeof(m));
        RoadSyncDirectionMsg back = m; // this PC's own segment, as it was
        back.direction = it->direction;
        int local = 0;
        ApplyDirection(back, &local);
    }
}

bool RoadSync_IsCommandDirectionAllowedForOwner(const RoadSyncDirectionMsg& msg, int cmdOwner)
{
    if (!TwoStates_IsActive()) return true;
    if (cmdOwner != 1 && cmdOwner != 2) return true;
    return TwoStates_CanBuildAt(msg.piece.segStart[0], msg.piece.segStart[2], cmdOwner) &&
           TwoStates_CanBuildAt(msg.piece.segEnd[0], msg.piece.segEnd[2], cmdOwner);
}

bool RoadSync_ApplyCommandDirection(const RoadSyncDirectionMsg& msg)
{
    if (!RoadSync_IsCommandDirectionAllowedForOwner(msg, TwoStates_GetCommandOwner())) {
        Logf("republicmp  ROAD_SYNC: command direction %d refused (foreign territory owner=%d)",
             msg.direction, TwoStates_GetCommandOwner());
        return false;
    }
    int local = 0;
    bool ok = ApplyDirection(msg, &local) != 0;
    Logf("republicmp  ROAD_SYNC: command direction %d %s", msg.direction, ok ? "applied" : "NOT applied - connection not found");
    return ok;
}

void RoadSync_Tick()
{
    FlushOutboundQueue();
    SendPlanCaptures();
    SendGroupToolCaptures();

    // Factory connection directions: only while connected and in the world
    // (the join screen and a fresh load would otherwise look like changes).
    if (g_connected && !SyncBlock_IsActive() && IsWorldLoaded()) {
        ULONGLONG nowMs = GetTickCount64();
        if (nowMs - g_lastDirScanMs >= DIR_SCAN_INTERVAL_MS) {
            g_lastDirScanMs = nowMs;
            ScanFactoryDirections();
        }
    } else {
        g_knownDirections.clear();
    }

    std::vector<RoadSyncAckMsg> acks;
    if (InterlockedCompareExchange(&g_incomingQueuedCount, 0, 0) > 0) {
        EnterCriticalSection(&g_queueLock);
        acks.swap(g_incomingAcks);
        if (!g_incoming.empty()) {
            g_pending.insert(g_pending.end(), g_incoming.begin(), g_incoming.end());
            g_incoming.clear();
        }
        InterlockedExchange(&g_incomingQueuedCount, 0);
        LeaveCriticalSection(&g_queueLock);
    }

    for (const RoadSyncAckMsg& ack : acks) {
        bool found = false;
        for (size_t i = 0; i < g_pendingSends.size(); i++) {
            if (g_pendingSends[i] == ack.seq) {
                g_pendingSends.erase(g_pendingSends.begin() + i);
                found = true;
                break;
            }
        }
        Logf("republicmp  ROAD_SYNC: ack seq=%d %s %s%s", ack.seq, CategoryName(ack.category),
             ack.success ? "CONFIRMED built" : "FAILED on the other side",
             found ? "" : " (no matching pending send)");
    }

    if (g_pending.empty() && g_waitingDemolish.empty()) return;

    if (!IsWorldLoaded()) {
        if (!g_warnedWorldNotLoaded) {
            Logf("republicmp  ROAD_SYNC: %zu remote item(s) held until the world is loaded", g_pending.size());
            g_warnedWorldNotLoaded = true;
        }
        return;
    }
    g_warnedWorldNotLoaded = false;

    // Never replay into a manager while the local player is dragging, or
    // while the tool wrappers are blocked by UI - items stay queued.
    __int64 thisPtr = GetWorldThisPtr();
    ULONGLONG nowMs = GetTickCount64();
    // A window or menu open on this PC no longer holds the other player's
    // roads (replay_menus.h); the join screen still does.
    if (SyncBlock_IsActive()) return;
    ReplayUiScope replayUi;
    Commands_BeginRemoteReplayScope();
    for (size_t i = 0; i < g_waitingDemolish.size();) {
        RoadSyncItem& item = g_waitingDemolish[i];
        if (nowMs < item.notBeforeMs || LocalBuilds_IsToolDragActive() || ToolWrapperGuardBusy(thisPtr)) {
            ++i;
            continue;
        }
        bool over = nowMs - item.waitSinceMs >= DEMOLISH_OWNER_WAIT_MS;
        if (ApplyDemolishAndAck(item.dem, true, over) == DEMOLISH_WAIT_OWNER) {
            item.notBeforeMs = nowMs + DEMOLISH_OWNER_POLL_MS;
            ++i;
        } else {
            g_waitingDemolish.erase(g_waitingDemolish.begin() + i);
        }
    }

    std::vector<RoadSyncItem> toApply;
    toApply.swap(g_pending);
    for (size_t i = 0; i < toApply.size(); i++) {
        if (LocalBuilds_IsToolDragActive() || ToolWrapperGuardBusy(thisPtr) || !TerrainFenceAllows(toApply[i]) ||
            nowMs < toApply[i].notBeforeMs) {
            g_pending.insert(g_pending.begin(), toApply.begin() + i, toApply.end());
            break;
        }
        if (toApply[i].tag == ROAD_SYNC_WIRE_PLAN_START)
            ApplyPlanStartAndAck(toApply[i].plan);
        else if (toApply[i].tag == ROAD_SYNC_WIRE_GROUP_TOOL)
            ApplyGroupToolAndAck(toApply[i].group);
        else if (toApply[i].tag == ROAD_SYNC_WIRE_DIRECTION)
            ApplyDirectionAndAck(toApply[i].dir);
        else if (toApply[i].tag == ROAD_SYNC_WIRE_UPGRADE)
            ApplyUpgradeAndAck(toApply[i].up);
        else if (toApply[i].tag == ROAD_SYNC_WIRE_DEMOLISH) {
            RoadSyncItem& item = toApply[i];
            DemolishOutcome r = ApplyDemolishAndAck(item.dem, item.attempts + 1 >= DEMOLISH_MAX_ATTEMPTS, false);
            if (r == DEMOLISH_WAIT_OWNER) {
                item.waitSinceMs = nowMs;
                item.notBeforeMs = nowMs + DEMOLISH_OWNER_POLL_MS;
                g_waitingDemolish.push_back(item);
            } else if (r == DEMOLISH_RETRY) {
                // Again after the game's next frames; later items wait behind it.
                item.attempts++;
                item.notBeforeMs = nowMs + DEMOLISH_RETRY_MS;
                g_pending.insert(g_pending.begin(), toApply.begin() + i, toApply.end());
                break;
            }
        } else
            ApplySegmentAndAck(toApply[i].seg);
    }
    Commands_EndRemoteReplayScope();
}

__int64 RoadSync_FindNetworkLinkEdgeForTest(__int64 network, const RoadSyncRoadLink& l, const float* joinPos,
                                            bool requireInteriorPoint, int* outPointIndex, int* outMatchMode)
{
    __int64 edge = 0;
    DiagLog_BeginSafeSeh();
    __try {
        edge = FindNetworkLinkEdgeEx(network, l, joinPos, requireInteriorPoint, outPointIndex, outMatchMode);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        edge = 0;
        if (outMatchMode) *outMatchMode = ROAD_LINK_MATCH_NONE;
    }
    DiagLog_EndSafeSeh();
    return edge;
}

bool RoadSync_SetRoadHoverForTest(const RoadSyncRoadLink& l, const float* joinPos)
{
    return SetRoadHover(l, "test", joinPos);
}

static bool ReadSmokeSegmentRecord(__int64 seg, int minPoints, int stateOwner, bool inBorderZone,
                                   const float* nearPos, float maxDistXZ, bool twoStatesActive,
                                   float borderHalf, RoadSyncRoadLink* outLink, float outMidPos[3],
                                   float outPerpDir[3], int* outTypeId, int* outVariant)
{
    if (!IsPointerLikeX64((uint64_t)seg)) return false;
    const __int64 n0 = *(__int64*)(seg + SEG_NODE0_OFFSET);
    const __int64 n1 = *(__int64*)(seg + SEG_NODE1_OFFSET);
    if (!IsPointerLikeX64((uint64_t)n0) || !IsPointerLikeX64((uint64_t)n1)) return false;
    const int ptsCount = ReadEdgePointCount(seg);
    if (ptsCount < minPoints || ptsCount > ROAD_SYNC_MAX_POINTS) return false;
    const float* p0 = (const float*)(n0 + NODE_POS_OFFSET);
    const float* p1 = (const float*)(n1 + NODE_POS_OFFSET);
    float midLocal[3] = {
        (p0[0] + p1[0]) * 0.5f,
        (p0[1] + p1[1]) * 0.5f,
        (p0[2] + p1[2]) * 0.5f,
    };
    const int midIdx = ptsCount / 2;
    if (ptsCount > 0) {
        const RoadSyncPoint* pts = *(const RoadSyncPoint**)(seg + SEG_POINTS_BEGIN_OFFSET);
        if (!IsPointerLikeX64((uint64_t)(uintptr_t)pts)) return false;
        memcpy(midLocal, pts[midIdx].pos, sizeof(midLocal));
    }
    const float* mid = midLocal;
    if (!isfinite(mid[0]) || !isfinite(mid[1]) || !isfinite(mid[2])) return false;

    if (nearPos) {
        const float dx = mid[0] - nearPos[0];
        const float dz = mid[2] - nearPos[2];
        if ((dx * dx + dz * dz) > (maxDistXZ * maxDistXZ)) return false;
    } else if (twoStatesActive) {
        const float signedDist = TwoStates_BorderSignedDistance(mid[0], mid[2]);
        if (inBorderZone) {
            if (fabsf(signedDist) >= (borderHalf > 60.0f ? borderHalf - 30.0f : 40.0f)) return false;
        } else if (stateOwner == 1) {
            if (signedDist >= -(borderHalf + 80.0f)) return false;
        } else if (stateOwner == 2) {
            if (signedDist <= (borderHalf + 80.0f)) return false;
        }
    }

    if (outLink) {
        memset(outLink, 0, sizeof(*outLink));
        outLink->hasEdge = 1;
        outLink->pointIndex = midIdx;
        memcpy(outLink->edgeA, p0, 12);
        memcpy(outLink->edgeB, p1, 12);
        outLink->edgePoints = ptsCount;
    }
    if (outMidPos) {
        memcpy(outMidPos, mid, 12);
    }
    if (outPerpDir) {
        const float ex = p1[0] - p0[0];
        const float ez = p1[2] - p0[2];
        const float len = sqrtf(ex * ex + ez * ez);
        if (len > 0.01f) {
            outPerpDir[0] = -ez / len;
            outPerpDir[1] = 0.0f;
            outPerpDir[2] = ex / len;
        } else {
            outPerpDir[0] = 1.0f;
            outPerpDir[1] = 0.0f;
            outPerpDir[2] = 0.0f;
        }
    }
    if (outTypeId) *outTypeId = *(const int*)(seg + SEG_TYPE_OFFSET);
    if (outVariant) *outVariant = *(const int*)(seg + SEG_VARIANT_OFFSET);
    return true;
}

static bool FindSmokeSegmentImpl(int category, int stateOwner, bool inBorderZone,
                                 const float* nearPos, float maxDistXZ, int minPoints,
                                 bool preferNewest, RoadSyncRoadLink* outLink,
                                 float outMidPos[3], float outPerpDir[3],
                                 int* outTypeId, int* outVariant)
{
    if (!g_exeBase || category < 0 || category >= ROAD_SYNC_CATEGORY_COUNT) return false;
    const __int64 thisPtr = GetWorldThisPtr();
    if (!thisPtr) return false;
    const bool twoStatesActive = TwoStates_IsActive();
    const float borderHalf = TwoStates_GetBorderHalfWidth();
    bool found = false;
    DiagLog_BeginSafeSeh();
    __try {
        const __int64 mgr = *(__int64*)(thisPtr + g_categories[category].managerOffset);
        if (IsPointerLikeX64((uint64_t)mgr)) {
            const __int64* beg = *(__int64**)(mgr + MGR_SEGMENTS_BEGIN_OFFSET);
            const __int64* end = *(__int64**)(mgr + MGR_SEGMENTS_END_OFFSET);
            if (IsPointerLikeX64((uint64_t)(uintptr_t)beg) && end > beg) {
                const size_t n = (size_t)(end - beg);
                const size_t limit = (n > 32768u) ? 32768u : n;
                for (size_t step = 0; step < limit; ++step) {
                    const size_t idx = preferNewest ? (limit - 1u - step) : step;
                    if (ReadSmokeSegmentRecord(beg[idx], minPoints, stateOwner, inBorderZone, nearPos, maxDistXZ,
                                               twoStatesActive, borderHalf, outLink, outMidPos, outPerpDir,
                                               outTypeId, outVariant)) {
                        found = true;
                        break;
                    }
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        found = false;
    }
    DiagLog_EndSafeSeh();
    return found;
}

bool RoadSync_FindSmokeSampleSegment(int category, int stateOwner, bool inBorderZone,
                                     RoadSyncRoadLink* outLink, float outMidPos[3],
                                     float outPerpDir[3], int* outTypeId, int* outVariant)
{
    if (FindSmokeSegmentImpl(category, stateOwner, inBorderZone, nullptr, 0.0f, 3, false,
                             outLink, outMidPos, outPerpDir, outTypeId, outVariant)) {
        return true;
    }
    return FindSmokeSegmentImpl(category, stateOwner, inBorderZone, nullptr, 0.0f, 0, false,
                                outLink, outMidPos, outPerpDir, outTypeId, outVariant);
}

bool RoadSync_FindSmokeSegmentNearPos(int category, const float nearPos[3], float maxDistXZ,
                                      RoadSyncRoadLink* outLink, int* outTypeId, int* outVariant)
{
    if (!nearPos) return false;
    return FindSmokeSegmentImpl(category, 0, false, nearPos, maxDistXZ, 0, true,
                                outLink, nullptr, nullptr, outTypeId, outVariant);
}

bool RoadSync_InPointerListForTest(__int64 list, __int64 p)
{
    return InPointerList(list, p);
}

void RoadSync_FreeSmokePedDragSnapshot(SmokePedDragSnapshot* snap)
{
    if (!snap) return;
    if (snap->committedNodes) {
        free(snap->committedNodes);
        snap->committedNodes = nullptr;
    }
    snap->committedNodeCount = 0;
    snap->valid = false;
}

static bool SnapshotPedCommittedNodes(__int64 pedMgr, SmokePedDragSnapshot* out)
{
    if (!out || !IsPointerLikeX64((uint64_t)pedMgr)) return false;
    __int64* it = nullptr;
    __int64* end = nullptr;
    if (!SafeReadPod((const void*)(pedMgr + NET_NODES_OFFSET), &it) ||
        !SafeReadPod((const void*)(pedMgr + NET_NODES_OFFSET + 8), &end)) {
        return false;
    }
    if (!it || !end || end == it) {
        out->committedNodes = nullptr;
        out->committedNodeCount = 0;
        return true;
    }
    if (end < it || !IsPointerLikeX64((uint64_t)(uintptr_t)it)) return false;
    const size_t bytes = (size_t)((uintptr_t)end - (uintptr_t)it);
    if ((bytes % sizeof(__int64)) != 0) return false;
    const size_t count = bytes / sizeof(__int64);
    if (count > 262144u) return false;
    if (!IsPointerLikeX64((uint64_t)(uintptr_t)(end - 1))) return false;

    SmokePedCommittedNodeSnap* buf =
        (SmokePedCommittedNodeSnap*)malloc(count * sizeof(SmokePedCommittedNodeSnap));
    if (!buf) return false;

    int written = 0;
    bool ok = true;
    DiagLog_BeginSafeSeh();
    __try {
        for (size_t i = 0; i < count; ++i) {
            const __int64 node = it[i];
            if (!IsPointerLikeX64((uint64_t)node)) continue;
            const float* p = (const float*)(node + NODE_POS_OFFSET);
            buf[written].nodePtr = node;
            buf[written].pos[0] = p[0];
            buf[written].pos[1] = p[1];
            buf[written].pos[2] = p[2];
            ++written;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();

    if (!ok) {
        free(buf);
        return false;
    }
    out->committedNodes = buf;
    out->committedNodeCount = written;
    return true;
}

static bool MeasurePedCommittedNodeDelta(const SmokePedDragSnapshot* snap, float* outMaxDelta)
{
    if (outMaxDelta) *outMaxDelta = 0.0f;
    if (!snap || snap->committedNodeCount <= 0 || !snap->committedNodes) return true;
    float maxDelta = 0.0f;
    bool ok = true;
    DiagLog_BeginSafeSeh();
    __try {
        for (int i = 0; i < snap->committedNodeCount; ++i) {
            const __int64 node = snap->committedNodes[i].nodePtr;
            if (!IsPointerLikeX64((uint64_t)node)) {
                ok = false;
                break;
            }
            const float* p = (const float*)(node + NODE_POS_OFFSET);
            const float dx = p[0] - snap->committedNodes[i].pos[0];
            const float dy = p[1] - snap->committedNodes[i].pos[1];
            const float dz = p[2] - snap->committedNodes[i].pos[2];
            const float d = sqrtf(dx * dx + dy * dy + dz * dz);
            if (d > maxDelta) maxDelta = d;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    if (outMaxDelta) *outMaxDelta = maxDelta;
    return ok;
}

bool RoadSync_SetupSmokePedestrianDrag(const float startPos[3], const float endPos[3], SmokePedDragSnapshot* out)
{
    if (!startPos || !endPos || !out || !g_exeBase) return false;
    RoadSync_FreeSmokePedDragSnapshot(out);
    memset(out, 0, sizeof(*out));

    const __int64 thisPtr = GetWorldThisPtr();
    if (!IsPointerLikeX64((uint64_t)thisPtr)) return false;
    __int64 pedMgr = 0;
    if (!SafeReadPod((const void*)(thisPtr + g_categories[ROAD_SYNC_CATEGORY_PEDESTRIAN].managerOffset), &pedMgr) ||
        !IsPointerLikeX64((uint64_t)pedMgr)) {
        return false;
    }

    RoadSync_ClearCategoryPreview(ROAD_SYNC_CATEGORY_PEDESTRIAN);
    for (int c = 0; c < ROAD_SYNC_CATEGORY_COUNT; ++c) {
        if (c == ROAD_SYNC_CATEGORY_PEDESTRIAN) continue;
        __int64 mgr = 0;
        if (SafeReadPod((const void*)(thisPtr + g_categories[c].managerOffset), &mgr) &&
            IsPointerLikeX64((uint64_t)mgr)) {
            ResetManagerDragState(mgr);
        }
    }

    const __int64 startNode = AllocFreshDragNode();
    const __int64 endNode = AllocFreshDragNode();
    if (!startNode || !endNode) {
        return false;
    }

    SetNodePos(startNode, startPos);
    SetNodePos(endNode, endPos);

    SafeWritePod((void*)(pedMgr + MGR_START_NODE_OFFSET), startNode);
    SafeWritePod((void*)(pedMgr + MGR_END_NODE_OFFSET), endNode);
    SafeWritePod((void*)(pedMgr + MGR_START_ATTACHED_OFFSET), (unsigned char)0);
    SafeWritePod((void*)(pedMgr + MGR_END_ATTACHED_OFFSET), (unsigned char)0);

    RoadSyncPoint routePts[2] = {};
    memcpy(routePts[0].pos, startPos, 12);
    memcpy(routePts[1].pos, endPos, 12);
    RestoreManagerRoute(pedMgr, routePts, 2);

    SafeWritePod((void*)(thisPtr + TOOL_DRAG_ACTIVE_OFFSET), (unsigned char)1);
    SafeWritePod((void*)(thisPtr + WORLD_SELECTED_TOOL_PTR_OFF), (__int64)0);

    if (!SnapshotPedCommittedNodes(pedMgr, out)) {
        RoadSync_CancelLocalDrag();
        RoadSync_FreeSmokePedDragSnapshot(out);
        return false;
    }
    out->startNode = startNode;
    out->endNode = endNode;
    out->valid = true;
    return true;
}

bool RoadSync_VerifyAndCancelSmokePedestrianDrag(SmokePedDragSnapshot* snap, SmokePedDragCheck* out)
{
    if (out) memset(out, 0, sizeof(*out));
    if (!snap || !snap->valid || !out || !g_exeBase) {
        RoadSync_FreeSmokePedDragSnapshot(snap);
        return false;
    }

    const __int64 thisPtr = GetWorldThisPtr();
    __int64 pedMgr = 0;
    if (!IsPointerLikeX64((uint64_t)thisPtr) ||
        !SafeReadPod((const void*)(thisPtr + g_categories[ROAD_SYNC_CATEGORY_PEDESTRIAN].managerOffset), &pedMgr) ||
        !IsPointerLikeX64((uint64_t)pedMgr)) {
        RoadSync_FreeSmokePedDragSnapshot(snap);
        return false;
    }

    __int64 curStartNode = 0;
    __int64 curEndNode = 0;
    unsigned char dragActiveBefore = 0;
    SafeReadPod((const void*)(pedMgr + MGR_START_NODE_OFFSET), &curStartNode);
    SafeReadPod((const void*)(pedMgr + MGR_END_NODE_OFFSET), &curEndNode);
    SafeReadPod((const void*)(thisPtr + TOOL_DRAG_ACTIVE_OFFSET), &dragActiveBefore);

    const bool endInNet = (curEndNode != 0 && InPointerList(pedMgr + NET_NODES_OFFSET, curEndNode));
    const int committedAfter = (int)SafeCountStdVector((const void*)(pedMgr + NET_NODES_OFFSET), sizeof(__int64));
    float maxDelta = 0.0f;
    const bool deltaOk = MeasurePedCommittedNodeDelta(snap, &maxDelta);

    RoadSync_CancelLocalDrag();

    unsigned char dragActiveAfter = 0;
    SafeReadPod((const void*)(thisPtr + TOOL_DRAG_ACTIVE_OFFSET), &dragActiveAfter);

    out->startNode = curStartNode;
    out->endNode = curEndNode;
    out->endNodeInNetNodes = endInNet;
    out->nodesPreserved = (curStartNode == snap->startNode && curEndNode == snap->endNode);
    out->dragActiveBeforeCancel = dragActiveBefore;
    out->dragActiveAfterCancel = dragActiveAfter;
    out->committedCountBefore = snap->committedNodeCount;
    out->committedCountAfter = committedAfter;
    out->maxCommittedNodeDelta = maxDelta;
    out->valid = deltaOk;

    RoadSync_FreeSmokePedDragSnapshot(snap);
    return out->valid;
}

void RoadSync_SetDragNodeAllocatorForTest(__int64 (*allocFn)())
{
    g_dragNodeAllocForTest = allocFn;
}

bool RoadSync_ResetManagerDragStateForTest(__int64 manager)
{
    if (!IsPointerLikeX64((uint64_t)manager)) return false;
    ResetManagerDragState(manager);
    return true;
}

bool RoadSync_ManagerHasLiveDragFieldsForTest(__int64 manager)
{
    return ManagerHasLiveDragFields(manager);
}

bool RoadSync_ResolveUpgradeTargetForTest(int pieceOldType, int pieceOldVariant,
                                          int msgNewType, int msgNewVariant,
                                          int segType, int segVariant, int dirFlag,
                                          int* outType394, int* outVar398)
{
    if (!outType394 || !outVar398) return false;
    ResolveUpgradeTarget(pieceOldType, pieceOldVariant, msgNewType, msgNewVariant,
                         segType, segVariant, dirFlag, outType394, outVar398);
    return *outType394 >= 0;
}

bool RoadSync_ValidateRailBlockForTest(__int64 blk)
{
    return RailBlockValidateSubblocks(blk, nullptr, nullptr);
}

bool RoadSync_UnregisterAllRailBlockSafeForTest(__int64 blk, const __int64* worldVehs, size_t worldVehCount,
                                               void (*unregisterVehCb)(__int64, __int64))
{
    InterlockedIncrement(&g_rbUnregisterAllCalls);
    if (!RailBlockValidateSubblocks(blk, nullptr, nullptr)) {
        InterlockedIncrement(&g_rbInvalidBlockSkips);
        ScrubRailBlockFromVehicleSlice(blk, worldVehs, worldVehCount);
        return false;
    }
    DrainRailBlockSubblocks(blk, unregisterVehCb);
    ScrubRailBlockFromVehicleSlice(blk, worldVehs, worldVehCount);
    return true;
}

bool RoadSync_ScrubRailBlockFromVehiclesForTest(__int64 blk, const __int64* worldVehs, size_t worldVehCount)
{
    if (!blk) return false;
    InterlockedIncrement(&g_rbDtorScrubs);
    DrainRailBlockSubblocks(blk, nullptr);
    ScrubRailBlockFromVehicleSlice(blk, worldVehs, worldVehCount);
    return true;
}

RoadSyncRailBlockStats RoadSync_GetRailBlockStatsForTest()
{
    RoadSyncRailBlockStats stats = {};
    stats.unregisterAllCalls = (long)InterlockedCompareExchange(&g_rbUnregisterAllCalls, 0, 0);
    stats.dtorScrubs = (long)InterlockedCompareExchange(&g_rbDtorScrubs, 0, 0);
    stats.invalidBlockSkips = (long)InterlockedCompareExchange(&g_rbInvalidBlockSkips, 0, 0);
    stats.scrubbedVehRefs = (long)InterlockedCompareExchange(&g_rbScrubbedVehRefs, 0, 0);
    return stats;
}

void RoadSync_ResetRailBlockStatsForTest()
{
    InterlockedExchange(&g_rbUnregisterAllCalls, 0);
    InterlockedExchange(&g_rbDtorScrubs, 0);
    InterlockedExchange(&g_rbInvalidBlockSkips, 0);
    InterlockedExchange(&g_rbScrubbedVehRefs, 0);
}

int RoadSync_IndexOnSegmentForTest(__int64 seg, const float pos[3])
{
    if (!IsPointerLikeX64((uint64_t)seg) || !pos) return -2;
    return IndexOnSegment(seg, pos, nullptr);
}

__int64 RoadSync_FindSegmentWithRangeForTest(__int64 manager, const float a[3], const float b[3])
{
    if (!IsPointerLikeX64((uint64_t)manager) || !a || !b) return 0;
    return FindSegmentWithRange(manager, a, b);
}

bool RoadSync_ShouldCommitDemolishForTest(bool hasRange, bool adopted, bool hoverNodeDirect)
{
    return ShouldCommitDemolish(hasRange, adopted, hoverNodeDirect);
}

bool RoadSync_AdoptSenderRangeForTest(__int64 manager, const RoadSyncDemolishMsg& m,
                                      int* outEngineRs, int* outEngineRe, int* outRs, int* outRe)
{
    if (!IsPointerLikeX64((uint64_t)manager) || !outEngineRs || !outEngineRe || !outRs || !outRe) return false;
    return AdoptSenderRange(manager, m, outEngineRs, outEngineRe, outRs, outRe);
}

bool RoadSync_ShouldForceHoverNodeDemolishForTest(bool hasRange, int hoverNodeKind, int hoverEdgeKind, __int64 resolvedNode)
{
    return ShouldForceHoverNodeDemolish(hasRange, hoverNodeKind, hoverEdgeKind, resolvedNode);
}

static void FillDirectionPieceFromLink(const RoadSyncRoadLink& link, RoadSyncUpgradePiece* outPiece)
{
    memset(outPiece, 0, sizeof(*outPiece));
    memcpy(outPiece->segStart, link.edgeA, sizeof(outPiece->segStart));
    memcpy(outPiece->segEnd, link.edgeB, sizeof(outPiece->segEnd));
    outPiece->segPointCount = link.edgePoints;
}

bool RoadSync_ReadSmokeSegmentDirection(int category, const RoadSyncRoadLink& link, int* outDir)
{
    if (outDir) *outDir = -1;
    const RoadSyncCategoryInfo* info = RoadSync_GetCategoryInfo(category);
    if (!info || !g_exe) return false;
    RoadSyncUpgradePiece piece = {};
    FillDirectionPieceFromLink(link, &piece);
    bool ok = false;
    int dir = -1;
    DiagLog_BeginSafeSeh();
    __try {
        __int64 manager = *(__int64*)(GetWorldThisPtr() + info->managerOffset);
        bool reversed = false;
        __int64 seg = manager ? FindLocalSegment(manager, piece, &reversed) : 0;
        if (seg) {
            int raw = *(int*)(seg + SEG_DIRECTION_OFFSET);
            dir = (reversed && raw) ? (3 - raw) : raw;
            ok = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    if (ok && outDir) *outDir = dir;
    return ok;
}

bool RoadSync_SubmitSmokeFactoryDirection(const RoadSyncRoadLink& link, int newDir)
{
    if (!g_exe || !Commands_Capturing() || newDir < 0 || newDir > 2) return false;
    RoadSyncDirectionMsg m = {};
    m.category = ROAD_SYNC_CATEGORY_FACTORYCONN;
    FillDirectionPieceFromLink(link, &m.piece);
    m.direction = newDir;
    Commands_Submit(LS_CMD_DIRECTION, &m, sizeof(m));
    return true;
}

bool RoadSync_SubmitSmokeGroupTool(const float minPt[3], const float maxPt[3], int mode, const BuildMode& buildMode)
{
    if (!g_exe || !minPt || !maxPt || !Commands_Capturing()) return false;
    RoadSyncGroupToolMsg m = {};
    m.category = ROAD_SYNC_GROUP_TOOL_CATEGORY;
    m.mode = mode;
    m.box[0] = minPt[0];
    m.box[1] = minPt[1];
    m.box[2] = minPt[2];
    m.box[3] = maxPt[0];
    m.box[4] = maxPt[1];
    m.box[5] = maxPt[2];
    m.cursor[0] = (minPt[0] + maxPt[0]) * 0.5f;
    m.cursor[1] = (minPt[1] + maxPt[1]) * 0.5f;
    m.cursor[2] = (minPt[2] + maxPt[2]) * 0.5f;
    m.yaw = 0.0f;
    m.buildMode = buildMode;
    Commands_Submit(LS_CMD_GROUP_TOOL, &m, sizeof(m));
    return true;
}

bool RoadSync_TestNormalizeFootpathManagerForAutoConn(__int64 manager,
                                                      float* outDuringAccum324,
                                                      unsigned char* outDuringValid530)
{
    bool hasState = false;
    float savedAccum = 0.0f;
    unsigned char savedValid = 0u;
    NormalizeFootpathManagerForAutoConn(manager, &hasState, &savedAccum, &savedValid);
    if (!hasState) return false;
    if (outDuringAccum324) {
        (void)SafeReadPod((const void*)(manager + NET_MGR_PREVIEW_ACCUM_OFFSET), outDuringAccum324);
    }
    if (outDuringValid530) {
        (void)SafeReadPod((const void*)(manager + NET_MGR_PREVIEW_VALID_OFFSET), outDuringValid530);
    }
    RestoreFootpathManagerAfterAutoConn(manager, hasState, savedAccum, savedValid);
    return true;
}

void RoadSync_TestFinalizeReplayEndNodeAfterFcaf0(__int64 manager,
                                                  const RoadSyncSegment& seg,
                                                  __int64 endHoverNode)
{
    if (!IsPointerLikeX64((uint64_t)manager)) return;
    DiagLog_BeginSafeSeh();
    __try {
        FinalizeReplayEndNodeAfterFcaf0(manager, seg, endHoverNode);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}
