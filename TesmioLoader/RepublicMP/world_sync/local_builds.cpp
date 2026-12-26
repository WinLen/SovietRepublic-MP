// SPDX-License-Identifier: GPL-3.0-only
// See local_builds.h.
#include "local_builds.h"
#include "../game/input_block.h"
#include "../game/present_hook.h"
#include "../session/game_speed.h"
#include "buildings/build_sync.h"
#include "buildings/placement_collision.h"
#include "networks/road_sync.h"
#include "terrain/terrain_hook.h"
#include "terrain/terrain_sync.h"
#include "view_list_scope.h"
#include "buildings/demolish_hook.h" // DemolishHook_InDemolish
#include "../ui/sync_block.h"
#include "../ui/native_menu.h"
#include "../ui/lang.h"
#include "../lockstep/commands.h"
#include "../determinism/determinism.h"
#include "../session/two_states.h"
#include "../session/save_sync.h"
#include "../session/mod_sync.h"
#include "../core/engine_rva.h"
#include "../core/safe_mem.h"
#include <stdio.h>
#include <string.h>
#include <math.h>

bool SaveSync_CheckRoadDlcAllowedEx(int category, int typeId, const char* toolName,
                                    uint32_t* outCommonMask, uint32_t* outRequiredMask);

#pragma comment(lib, "User32.lib")

void LocalBuilds_Bind(const TsmHost* host)
{
    TsmBind(host);
}

// ---------------------------------------------------------------------------
// Hook targets
// ---------------------------------------------------------------------------

const unsigned char kUniversalExpect[21] = {
    0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55,
    0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24, 0x88,
    0x53, 0xFF, 0xFF
};

// Ends right after `lea rbp,[rax-0x4e8]`, so the trampoline never splits an
// instruction.
const unsigned char kRoadCommitExpect[19] = {
    0x48, 0x8B, 0xC4, 0x55, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56,
    0x41, 0x57, 0x48, 0x8D, 0xA8, 0x18, 0xFB, 0xFF, 0xFF
};

UniversalFn g_origUniversal = nullptr;
RoadCommitFn g_origRoadCommit = nullptr;

// ---------------------------------------------------------------------------
// Engine addresses and offsets
// ---------------------------------------------------------------------------

#define HOVER_NODE_RVA 0xA2E610          // network node under the cursor (power lines join on it)
#define HOVER_EDGE_RVA 0xA2E608          // network edge under the cursor

// thisPtr fields.
#define CURSOR_YAW_OFFSET 0xfc4          // placement yaw (radians)
#define PLACEMENT_RESULT_OFFSET 0x11ab0  // validation code after a placement call
#define MIRROR_EFFECTIVE_OFFSET 0x11e69  // byte: mirror state the last placement call used
#define ACTIVE_TOOL_OFFSET 0xD4C8        // char*: name of the active tool

// Building object fields.
#define OBJ_ROT_SIN_OFFSET 0x340
#define OBJ_ROT_COS_OFFSET 0x348

// Tool manager fields (see world_sync/networks/road_sync.cpp for the full list).
#define MGR_CURVE_OFFSET 0x48
#define MGR_VALID_OFFSET 0x315
#define MGR_UPG_SEGMENT_OFFSET 0x380
#define MGR_UPG_RANGE_START_OFFSET 0x388
#define MGR_UPG_RANGE_END_OFFSET 0x38c
#define MGR_UPG_GATE_OFFSET 0x390
#define MGR_UPG_OLD_TYPE_OFFSET 0x394
#define MGR_UPG_OLD_VARIANT_OFFSET 0x398
#define MGR_UPG_DIR_OFFSET 0x39c
#define MGR_UPG_MULTI_OFFSET 0x3d0
#define MGR_UPG_PATH_INDEX_OFFSET 0x3d8
#define MGR_UPG_PATHS_BEGIN_OFFSET 0x3f0
#define MGR_UPG_PATHS_END_OFFSET 0x3f8
#define MGR_ROUTE_BEGIN_OFFSET 0x410
#define MGR_ROUTE_END_OFFSET 0x418
#define MGR_START_NODE_OFFSET 0x428
#define MGR_END_NODE_OFFSET 0x430
#define MGR_START_PORT_BUILDING_OFFSET 0x350
#define MGR_START_PORT_INDEX_OFFSET 0x358
#define MGR_TYPE_OFFSET 0x528
#define MGR_VARIANT_OFFSET 0x52c
#define MGR_FLAG_5C4_OFFSET 0x5c4
#define MGR_END_SNAPPED_NODE_OFFSET 0x740
#define MGR_END_ATTACHED_OFFSET 0x749
#define ROUTE_RECORD_SIZE 0x18

// Segment object fields.
#define SEG_POINTS_BEGIN_OFFSET 0x08
#define SEG_POINTS_END_OFFSET 0x10
#define SEG_NODE0_OFFSET 0x20
#define SEG_NODE1_OFFSET 0x28
#ifndef SEG_TYPE_OFFSET
#define SEG_TYPE_OFFSET 0x120
#endif
#define SEG_VARIANT_OFFSET 0x124
#define SEG_SKIP_FLAG_OFFSET 0x129       // commit skips segments with this set
#define SEG_KIND_OFFSET 300              // commit skips kinds 2 and 3

#define NODE_POS_OFFSET 4

#define PLACE_LMB_HELD_RVA 0xA9EF50         // byte: left mouse button held
#define PLACE_LMB_JUST_PRESSED_RVA 0xA9EF51 // byte: pressed this frame
#ifndef MGR_SEGMENTS_BEGIN_OFFSET
#define MGR_SEGMENTS_BEGIN_OFFSET 0x2b0  // the network's committed edges (+0xaa0 is only the camera's)
#endif
#ifndef MGR_SEGMENTS_END_OFFSET
#define MGR_SEGMENTS_END_OFFSET 0x2b8
#endif

// Demolish/cancel tools use type ids in [100..199] (e.g. road_destroy=100) or -20; 200..599 are DLC build types.
#define TOOL_TYPE_DEMOLISH_MIN 100
#define TOOL_TYPE_DEMOLISH_MAX 199

static bool IsDemolishTypeId(int typeId)
{
    return (typeId >= TOOL_TYPE_DEMOLISH_MIN && typeId <= TOOL_TYPE_DEMOLISH_MAX) || typeId == -20;
}

static __int64 GetPlacementManagerThisPtr()
{
    return (__int64)((uintptr_t)g_exe + UNIVERSAL_THIS_RVA);
}

static bool IsWorldLoaded()
{
    return SafeIsWorldLoaded(g_exeBase);
}

// Number of elements in the buildings vector, -1 if unreadable.
static long long BuildingCount(void* begin, void* end)
{
    return (begin && end) ? (long long)(((uintptr_t)end - (uintptr_t)begin) / sizeof(void*)) : -1;
}

// ---------------------------------------------------------------------------
// Building type name helpers
// ---------------------------------------------------------------------------

// Copies the ASCII building-type name passed to the placement function.
static void SafeReadCStringDirect(const char* ptr, char* outBuf, size_t outBufSize)
{
    outBuf[0] = 0;
    __try {
        if (!ptr) {
            strncpy(outBuf, "<null>", outBufSize - 1);
            return;
        }
        size_t len = 0;
        while (len < outBufSize - 1) {
            char c = ptr[len];
            if (c == 0) break;
            if (c < 0x20 || c >= 0x7F) {
                strncpy(outBuf, "<non-ascii>", outBufSize - 1);
                return;
            }
            len++;
        }
        strncpy(outBuf, ptr, len);
        outBuf[len] = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        strncpy(outBuf, "<unreadable>", outBufSize - 1);
    }
}

static bool LooksLikeValidType(const char* s)
{
    return s[0] != '<' && strlen(s) >= 2;
}

// ---------------------------------------------------------------------------
// Infrastructure commit capture
// ---------------------------------------------------------------------------

// >0 while a building placement call is running.
static volatile LONG g_buildingPlacementDepth = 0;
void LocalBuilds_BeginBuildingPlacement() { InterlockedIncrement(&g_buildingPlacementDepth); }
void LocalBuilds_EndBuildingPlacement()   { InterlockedDecrement(&g_buildingPlacementDepth); }
bool LocalBuilds_InBuildingPlacement()    { return InterlockedCompareExchange(&g_buildingPlacementDepth, 0, 0) != 0; }

// Captured inside the commit hook, sent from LocalBuilds_Tick. The hook runs
// inside the game's commit and must not allocate, log or do network I/O.
static RoadSyncSegment g_segmentCapture;
static volatile LONG g_segmentPending = 0;
// Power lines, for the log: what the end was on at the commit (see
// ApplySegmentImplInner) - 1 = a hovered node, 2 = a hovered edge, 0 = neither.
static int g_segmentCaptureEndHover = 0;
static RoadSyncUpgradeMsg g_upgradeCapture;
static volatile LONG g_upgradePending = 0;

// Reason the last tool commit was not captured, logged from the game thread.
static volatile LONG g_commitSkipPending = 0;
static struct { int category; const char* reason; int count; int valid; int type; int error; unsigned subcode; int attached[2]; } g_commitSkip;

static void NoteCommitSkip(int category, const char* reason, int count, int valid, int type)
{
    if (InterlockedCompareExchange(&g_commitSkipPending, 0, 0) != 0) return;
    g_commitSkip.category = category;
    g_commitSkip.reason = reason;
    g_commitSkip.count = count;
    g_commitSkip.valid = valid;
    g_commitSkip.type = type;
    g_commitSkip.error = -1;
    g_commitSkip.subcode = 0;
    g_commitSkip.attached[0] = g_commitSkip.attached[1] = -1;
    InterlockedExchange(&g_commitSkipPending, 1);
}

static void ReadNodePos(__int64 node, float out[3])
{
    for (int k = 0; k < 3; k++) out[k] = *(float*)(node + NODE_POS_OFFSET + k * 4);
}

// Segment end nodes: start = manager+0x428; end = the existing node the end
// snapped to (manager+0x740 when +0x749 == 1), else the temp end node +0x430.
// Caller wraps in __try.
static bool ReadSegmentEndNodes(__int64 manager, float outStart[3], float outEnd[3])
{
    __int64 startNode = *(__int64*)(manager + MGR_START_NODE_OFFSET);
    __int64 endNode = 0;
    if (*(unsigned char*)(manager + MGR_END_ATTACHED_OFFSET) == 1)
        endNode = *(__int64*)(manager + MGR_END_SNAPPED_NODE_OFFSET);
    if (!endNode) endNode = *(__int64*)(manager + MGR_END_NODE_OFFSET);
    if (!startNode || !endNode) return false;
    ReadNodePos(startNode, outStart);
    ReadNodePos(endNode, outEnd);
    return true;
}

// Building connection port at one segment end. Caller wraps in __try.
static void ReadBuildingPort(__int64 building, int portIndex, RoadSyncBuildingPort* out)
{
    out->valid = building ? 1 : 0;
    if (!building) return;
    out->portIndex = portIndex;
    for (int k = 0; k < 3; k++) out->bldPos[k] = *(float*)(building + OBJ_POS_OFFSET + k * 4);
}

// Identifies an existing segment by its nodes. Caller wraps in __try.
static bool FillUpgradePiece(__int64 seg, RoadSyncUpgradePiece* p)
{
    if (!seg) return false;
    __int64 n0 = *(__int64*)(seg + SEG_NODE0_OFFSET);
    __int64 n1 = *(__int64*)(seg + SEG_NODE1_OFFSET);
    if (!n0 || !n1) return false;
    ReadNodePos(n0, p->segStart);
    ReadNodePos(n1, p->segEnd);
    p->segPointCount = (int)((*(__int64*)(seg + SEG_POINTS_END_OFFSET) -
                              *(__int64*)(seg + SEG_POINTS_BEGIN_OFFSET)) / ROUTE_RECORD_SIZE);
    return true;
}

#define UPGRADE_MAX_PATH_PIECES 64

// One-way direction per segment: the commit derives it from a path bitset;
// approximated here from how each segment chains to its neighbour (forward -> 1, reversed -> 2).
static void ComputeMultiPieceDirections(const __int64* segs, RoadSyncUpgradePiece* pieces, int count, int dirFlag)
{
    for (int i = 0; i < count; i++) {
        if (dirFlag != 1) {
            pieces[i].flag39c = dirFlag;
            continue;
        }
        __int64 a0 = *(__int64*)(segs[i] + SEG_NODE0_OFFSET);
        __int64 a1 = *(__int64*)(segs[i] + SEG_NODE1_OFFSET);
        bool forward = true;
        if (i + 1 < count) {
            __int64 b0 = *(__int64*)(segs[i + 1] + SEG_NODE0_OFFSET);
            __int64 b1 = *(__int64*)(segs[i + 1] + SEG_NODE1_OFFSET);
            forward = (a1 == b0 || a1 == b1);
        } else if (i > 0) {
            __int64 b0 = *(__int64*)(segs[i - 1] + SEG_NODE0_OFFSET);
            __int64 b1 = *(__int64*)(segs[i - 1] + SEG_NODE1_OFFSET);
            forward = (a0 == b0 || a0 == b1);
        }
        pieces[i].flag39c = forward ? 1 : 2;
    }
}

static int ReadMultiUpgradePieces(__int64 manager, int dirFlag, int fallbackType, int fallbackVariant,
                                  RoadSyncUpgradePiece* outPieces, int maxPieces)
{
    int idx = *(int*)(manager + MGR_UPG_PATH_INDEX_OFFSET);
    char* listBegin = *(char**)(manager + MGR_UPG_PATHS_BEGIN_OFFSET);
    char* listEnd = *(char**)(manager + MGR_UPG_PATHS_END_OFFSET);
    if (idx < 0 || !listBegin || idx >= (int)((listEnd - listBegin) / 0x18)) return 0;

    __int64* segIt = *(__int64**)(listBegin + idx * 0x18);
    __int64* segEnd = *(__int64**)(listBegin + idx * 0x18 + 8);
    __int64 segs[UPGRADE_MAX_PATH_PIECES];
    const bool keepSegSurface = (dirFlag == 0 || dirFlag == 1);
    const int mgrType394 = *(int*)(manager + MGR_UPG_OLD_TYPE_OFFSET);
    const int mgrVar398 = *(int*)(manager + MGR_UPG_OLD_VARIANT_OFFSET);
    const int targetType = (mgrType394 >= 0) ? mgrType394 : fallbackType;
    const int targetVar = (mgrType394 >= 0) ? mgrVar398 : fallbackVariant;

    int n = 0;
    for (; segIt && segIt < segEnd && n < maxPieces; ++segIt) {
        __int64 seg = *segIt;
        if (!seg || *(char*)(seg + SEG_SKIP_FLAG_OFFSET) != 0 ||
            (unsigned)(*(int*)(seg + SEG_KIND_OFFSET) - 2) <= 1)
            continue;
        if (!FillUpgradePiece(seg, &outPieces[n])) continue;
        outPieces[n].rangeStart = -1;
        outPieces[n].rangeEnd = outPieces[n].segPointCount;
        outPieces[n].oldType = keepSegSurface ? *(int*)(seg + SEG_TYPE_OFFSET) : targetType;
        outPieces[n].oldVariant = keepSegSurface ? *(int*)(seg + SEG_VARIANT_OFFSET) : targetVar;
        segs[n++] = seg;
    }
    ComputeMultiPieceDirections(segs, outPieces, n, dirFlag);
    return n;
}

// Captures an upgrade commit (manager+0x390 != 0): either one segment over a
// point range (+0x3d0 == 0), or every segment of the pathfound list the
// commit walks (+0x3f0[+0x3d8], same filter as FUN_140518a80 lines 349-414).
// In FUN_140518a80 (0x140518F34..0x140518FC1) and 0x1405205A0, manager+0x394
// and manager+0x398 are the target surface type/variant passed to 0x14051F9C0
// (and +0x394 < 0 triggers segment deletion 0x1405434C0). Only when dirFlag is
// 0 (Two-Way 0x33) or 1 (One-Way 0x32) does FUN_140518a80 overwrite +0x394/+0x398
// with seg+0x120 / seg+0x124; for normal surface upgrades (dirFlag == -1),
// +0x394/+0x398 remain equal to the target upgrade type/variant.
// Caller wraps in __try.
bool LocalBuilds_FillUpgrade(__int64 manager, int category, RoadSyncUpgradeMsg& m, int startPiece, int* outTotalPieces)
{
    if (outTotalPieces) *outTotalPieces = 0;
    if (startPiece < 0) return false;
    m.category = category;
    m.newType = *(int*)(manager + MGR_TYPE_OFFSET);
    m.newVariant = *(int*)(manager + MGR_VARIANT_OFFSET);
    m.flag5c4 = *(int*)(manager + MGR_FLAG_5C4_OFFSET);
    if (IsDemolishTypeId(m.newType)) return false;
    int dirFlag = *(int*)(manager + MGR_UPG_DIR_OFFSET);

    if (*(unsigned char*)(manager + MGR_UPG_MULTI_OFFSET) == 0) {
        if (startPiece > 0) return false;
        __int64 seg = *(__int64*)(manager + MGR_UPG_SEGMENT_OFFSET);
        RoadSyncUpgradePiece& p = m.pieces[0];
        if (!FillUpgradePiece(seg, &p)) return false;
        p.rangeStart = *(int*)(manager + MGR_UPG_RANGE_START_OFFSET);
        p.rangeEnd = *(int*)(manager + MGR_UPG_RANGE_END_OFFSET);
        const int mgrType394 = *(int*)(manager + MGR_UPG_OLD_TYPE_OFFSET);
        const int mgrVar398 = *(int*)(manager + MGR_UPG_OLD_VARIANT_OFFSET);
        if (mgrType394 >= 0) {
            p.oldType = mgrType394;
            p.oldVariant = mgrVar398;
        } else if (dirFlag == 0 || dirFlag == 1) {
            p.oldType = *(int*)(seg + SEG_TYPE_OFFSET);
            p.oldVariant = *(int*)(seg + SEG_VARIANT_OFFSET);
        } else {
            p.oldType = m.newType;
            p.oldVariant = m.newVariant;
        }
        p.flag39c = dirFlag;
        m.pieceCount = 1;
        if (outTotalPieces) *outTotalPieces = 1;
    } else {
        static RoadSyncUpgradePiece s_allPieces[UPGRADE_MAX_PATH_PIECES];
        int total = ReadMultiUpgradePieces(manager, dirFlag, m.newType, m.newVariant,
                                           s_allPieces, UPGRADE_MAX_PATH_PIECES);
        if (outTotalPieces) *outTotalPieces = total;
        if (startPiece >= total) return false;
        int chunkCount = total - startPiece;
        if (chunkCount > ROAD_SYNC_MAX_UPGRADE_PIECES) chunkCount = ROAD_SYNC_MAX_UPGRADE_PIECES;
        memset(m.pieces, 0, sizeof(m.pieces));
        memcpy(m.pieces, s_allPieces + startPiece, sizeof(m.pieces[0]) * chunkCount);
        m.pieceCount = chunkCount;
    }
    return m.pieceCount >= 1;
}

static void CaptureUpgrade(__int64 manager, int category)
{
    if (InterlockedCompareExchange(&g_upgradePending, 0, 0) != 0) return;
    RoadSyncUpgradeMsg m = {};
    if (!LocalBuilds_FillUpgrade(manager, category, m)) return;
    g_upgradeCapture = m;
    MemoryBarrier();
    InterlockedExchange(&g_upgradePending, 1);
}

// Captures a finished segment: interior route records, both node positions
// and building ports. Caller wraps in __try.
// Reads the committed route out of the manager into seg. Runs inside the
// game's commit: no allocation, logging or I/O.
static bool FillSegment(__int64 manager, int category, RoadSyncSegment& seg)
{
    char* begin = *(char**)(manager + MGR_ROUTE_BEGIN_OFFSET);
    char* end = *(char**)(manager + MGR_ROUTE_END_OFFSET);
    // A never-allocated route is (null, null) = 0 records - valid for a short
    // power-line span.
    if (!begin != !end || end < begin) {
        NoteCommitSkip(category, "route buffer pointers inconsistent", -1, -1, -1);
        return false;
    }
    size_t bytes = (size_t)(end - begin);
    int count = (int)(bytes / ROUTE_RECORD_SIZE);
    int type = *(int*)(manager + MGR_TYPE_OFFSET);
    unsigned char valid = *(unsigned char*)(manager + MGR_VALID_OFFSET);

    if (bytes % ROUTE_RECORD_SIZE != 0 || count > ROAD_SYNC_MAX_POINTS ||
        (count == 0 && *(int*)(manager + 0x258) <= 1)) {
        NoteCommitSkip(category, "route buffer size invalid or too long", count, valid, type);
        return false;
    }
    if (valid != 1) {
        NoteCommitSkip(category, "engine marked the route invalid", count, valid, type);
        // The game's own reason: its error category and subcode, and which ends are attached.
        g_commitSkip.error = *(int*)(manager + 0x318);
        g_commitSkip.subcode = *(unsigned*)(manager + 0x31c);
        g_commitSkip.attached[0] = *(unsigned char*)(manager + 0x748);
        g_commitSkip.attached[1] = *(unsigned char*)(manager + 0x749);
        return false;
    }
    if (IsDemolishTypeId(type)) {
        NoteCommitSkip(category, "demolish tool (not synced)", count, valid, type);
        return false;
    }
    if (!ReadSegmentEndNodes(manager, seg.startNode, seg.endNode)) {
        NoteCommitSkip(category, "end nodes unreadable", count, valid, type);
        return false;
    }
    if (count == 0) {
        float dx = seg.endNode[0] - seg.startNode[0];
        float dy = seg.endNode[1] - seg.startNode[1];
        float dz = seg.endNode[2] - seg.startNode[2];
        if (dx * dx + dy * dy + dz * dz < 0.01f) {
            NoteCommitSkip(category, "zero-length tap without drag tick", count, valid, type);
            return false;
        }
    }
    seg.category = category;
    seg.typeId = type;
    seg.variant = *(int*)(manager + MGR_VARIANT_OFFSET);
    seg.curveValue = *(float*)(manager + MGR_CURVE_OFFSET);
    seg.pointCount = count;
    if (bytes > 0 && begin) {
        memcpy(seg.points, begin, bytes);
    }
    ReadBuildingPort(*(__int64*)(manager + MGR_START_PORT_BUILDING_OFFSET),
                     *(int*)(manager + MGR_START_PORT_INDEX_OFFSET), &seg.startPort);
    ReadBuildingPort(*(__int64*)((uintptr_t)g_exe + HOVER_PORT_BUILDING_RVA),
                     *(int*)((uintptr_t)g_exe + HOVER_PORT_INDEX_RVA), &seg.endPort);
    RoadSync_ReadFootpathLinks(manager, category, seg); // where a footpath joins roads (crossings)

    return true;
}

static void CaptureSegment(__int64 manager, int category)
{
    if (InterlockedCompareExchange(&g_segmentPending, 0, 0) != 0) {
        NoteCommitSkip(category, "previous capture not sent yet", -1, -1, -1);
        return;
    }
    if (!FillSegment(manager, category, g_segmentCapture)) return;
    g_segmentCaptureEndHover = *(__int64*)((uintptr_t)g_exe + HOVER_NODE_RVA) ? 1
                             : *(__int64*)((uintptr_t)g_exe + HOVER_EDGE_RVA) ? 2 : 0;
    MemoryBarrier();
    InterlockedExchange(&g_segmentPending, 1);
}

// Access roads a local building placement lays itself. The remote replay of
// the building (param_4 = 1) skips the code that lays them (FUN_1402bade0,
// the loop over the type's connection points at type+0x2f8), so they are
// sent on the build_sync connection right after the building.
#define MAX_ACCESS_ROADS 16
static RoadSyncSegment g_accessRoads[MAX_ACCESS_ROADS];
static int g_accessCount = 0;

static void CaptureAccessRoad(__int64 manager, int category)
{
    if (*(unsigned char*)(manager + MGR_UPG_GATE_OFFSET) != 0) {
        NoteCommitSkip(category, "building re-typed an existing path - not sent", -1, -1, -1);
        return;
    }
    if (g_accessCount >= MAX_ACCESS_ROADS) {
        NoteCommitSkip(category, "too many access roads in one placement - not sent", -1, -1, -1);
        return;
    }
    if (FillSegment(manager, category, g_accessRoads[g_accessCount])) g_accessCount++;
}

bool LocalBuilds_IsDemolishToolName(const char* toolName)
{
    if (!toolName || !toolName[0]) return false;
    // "road_oneway_cancel" (0x33) is the Two-Way road toggle tool, NOT a demolish/cancel tool.
    if (strcmp(toolName, "road_oneway_cancel") == 0) return false;
    return strcmp(toolName, "terrain_demolish") == 0 || strstr(toolName, "_cancel") != nullptr ||
           strstr(toolName, "_destroy") != nullptr || strncmp(toolName, "erase_", 6) == 0;
}

static bool ReadActiveToolName(__int64 thisPtr, char* outBuf, size_t outCap)
{
    if (!outBuf || outCap == 0) return false;
    outBuf[0] = '\0';
    void* ptr = nullptr;
    if (!thisPtr || !SafeReadPod((const void*)(thisPtr + ACTIVE_TOOL_OFFSET), &ptr) || !ptr)
        return false;
    return SafeReadStr(ptr, outBuf, outCap);
}

static int CategoryFromToolName(const char* tool)
{
    if (!tool || !tool[0]) return -1;
    static const struct {
        const char* prefix;
        int category;
    } kPrefixes[] = {
        { "second_road_", ROAD_SYNC_CATEGORY_SECOND_ROAD },
        { "road_", ROAD_SYNC_CATEGORY_ROAD },
        { "bridge_", ROAD_SYNC_CATEGORY_ROAD },
        { "tunnel_", ROAD_SYNC_CATEGORY_ROAD },
        { "pipe_", ROAD_SYNC_CATEGORY_PIPE },
        { "waterpipe_", ROAD_SYNC_CATEGORY_WATERPIPE },
        { "sewage", ROAD_SYNC_CATEGORY_WATERPIPE },
        { "heating_pipe", ROAD_SYNC_CATEGORY_HEATPIPE },
        { "rail_", ROAD_SYNC_CATEGORY_RAIL },
        { "pedestrian", ROAD_SYNC_CATEGORY_PEDESTRIAN },
        { "fence_", ROAD_SYNC_CATEGORY_FENCE },
        { "eletric_high", ROAD_SYNC_CATEGORY_POWER_HIGH },
        { "eletric_uhigh", ROAD_SYNC_CATEGORY_POWER_HIGH },
        { "eletric_low", ROAD_SYNC_CATEGORY_POWER_LOW },
        { "eletric_ulow", ROAD_SYNC_CATEGORY_POWER_LOW },
        { "conveyor", ROAD_SYNC_CATEGORY_CONVEYOR },
        { "create_cableway", ROAD_SYNC_CATEGORY_CABLEWAY },
        { "create_airroad", ROAD_SYNC_CATEGORY_AIRROAD },
        { "factoryconnection", ROAD_SYNC_CATEGORY_FACTORYCONN },
    };
    for (const auto& entry : kPrefixes) {
        if (strncmp(tool, entry.prefix, strlen(entry.prefix)) == 0)
            return entry.category;
    }
    return -1;
}

// terrain_demolish and category *_cancel tools work through the path managers'
// upgrade/demolish branch (manager+0x528 >= 100 or == -20); they are recognised
// by the manager type or active tool and sent as RoadSyncDemolishMsg.
static bool IsDemolishToolActive(__int64 manager = 0)
{
    __try {
        if (manager) {
            int mtype = *(int*)(manager + MGR_TYPE_OFFSET);
            if (IsDemolishTypeId(mtype)) return true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    char tool[64];
    if (!ReadActiveToolName(GetPlacementManagerThisPtr(), tool, sizeof(tool)))
        return false;
    return LocalBuilds_IsDemolishToolName(tool);
}

static bool CheckAndLogRoadDlcBlocked(int category, int typeId, const char* toolName)
{
    uint32_t commonMask = 0, reqMask = 0;
    if (SaveSync_CheckRoadDlcAllowedEx(category, typeId, toolName, &commonMask, &reqMask)) {
        return false;
    }
    static ULONGLONG s_lastDlcLogMs = 0;
    static int s_lastDlcLogCat = -1;
    static int s_lastDlcLogType = 0;
    const ULONGLONG now = GetTickCount64();
    if (s_lastDlcLogMs == 0 || s_lastDlcLogCat != category || s_lastDlcLogType != typeId ||
        (now - s_lastDlcLogMs) >= 1000ULL) {
        s_lastDlcLogMs = now;
        s_lastDlcLogCat = category;
        s_lastDlcLogType = typeId;
        Logf("republicmp  [LOCAL_BUILDS] dlc_block cat=%d typeId=%d tool=%s common=0x%02X req=0x%02X rolledBack=1",
             category, typeId, (toolName && toolName[0]) ? toolName : "-", commonMask, reqMask);
    }
    return true;
}

static bool ShouldBlockRoadCommitByDlc(__int64 manager, int category)
{
    if (category < 0 || !manager || IsDemolishToolActive(manager)) return false;
    int typeId = 0;
    if (!SafeReadPod((const void*)(manager + MGR_TYPE_OFFSET), &typeId)) return false;
    char tool[128];
    ReadActiveToolName(GetPlacementManagerThisPtr(), tool, sizeof(tool));
    return CheckAndLogRoadDlcBlocked(category, typeId, tool[0] ? tool : nullptr);
}

static int g_demolishCategory = -1;
static float g_demolishCursor[3];
static bool g_demolishHasRange = false;
static float g_demolishRangeA[3], g_demolishRangeB[3];
static RoadSyncUpgradePiece g_demolishPieces[ROAD_SYNC_MAX_DEMOLISH_PIECES];
static int g_demolishPieceCount = 0;

// Multi-segment demolish: the whole segments of path +0x3d8 in the list at
// +0x3f0 (the same list the upgrade capture reads).
static int ReadDemolishPieces(__int64 manager, RoadSyncUpgradePiece* out, int max)
{
    if (*(unsigned char*)(manager + MGR_UPG_MULTI_OFFSET) == 0) return 0;
    int idx = *(int*)(manager + MGR_UPG_PATH_INDEX_OFFSET);
    char* listBegin = *(char**)(manager + MGR_UPG_PATHS_BEGIN_OFFSET);
    char* listEnd = *(char**)(manager + MGR_UPG_PATHS_END_OFFSET);
    if (idx < 0 || !listBegin || idx >= (int)((listEnd - listBegin) / 0x18)) return 0;
    __int64* segIt = *(__int64**)(listBegin + idx * 0x18);
    __int64* segEnd = *(__int64**)(listBegin + idx * 0x18 + 8);
    int n = 0;
    for (; segIt && segIt < segEnd && n < max; ++segIt) {
        __int64 seg = *segIt;
        if (!seg || *(char*)(seg + SEG_SKIP_FLAG_OFFSET) != 0 || (unsigned)(*(int*)(seg + SEG_KIND_OFFSET) - 2) <= 1)
            continue;
        if (!FillUpgradePiece(seg, &out[n])) continue;
        out[n].rangeStart = -1;
        out[n].rangeEnd = out[n].segPointCount;
        n++;
    }
    return n;
}
static volatile LONG g_demolishPending = 0;

// The piece the commit is about to cut: ends of range (+0x388, +0x38c) on
// segment +0x380 - an interior point, or the segment's node for -1 / count.
static bool ReadDemolishRange(__int64 manager, float a[3], float b[3])
{
    if (*(unsigned char*)(manager + MGR_UPG_MULTI_OFFSET) != 0) return false;
    __int64 seg = *(__int64*)(manager + MGR_UPG_SEGMENT_OFFSET);
    if (!seg) return false;
    const float* pts = *(const float**)(seg + SEG_POINTS_BEGIN_OFFSET);
    const float* end = *(const float**)(seg + SEG_POINTS_END_OFFSET);
    int count = (pts && end > pts) ? (int)((end - pts) / 6) : 0; // 24-byte records
    int rs = *(int*)(manager + MGR_UPG_RANGE_START_OFFSET);
    int re = *(int*)(manager + MGR_UPG_RANGE_END_OFFSET);
    if (rs < -1 || re > count || rs >= re) return false;
    __int64 n0 = *(__int64*)(seg + SEG_NODE0_OFFSET);
    __int64 n1 = *(__int64*)(seg + SEG_NODE1_OFFSET);
    const float* pa = (rs < 0) ? (n0 ? (const float*)(n0 + NODE_POS_OFFSET) : nullptr) : pts + rs * 6;
    const float* pb = (re >= count) ? (n1 ? (const float*)(n1 + NODE_POS_OFFSET) : nullptr) : pts + re * 6;
    if (!pa || !pb) return false;
    memcpy(a, pa, 12);
    memcpy(b, pb, 12);
    return true;
}

// Fills the capture; the caller sets g_demolishPending once the commit has
// run (see HookedRoadCommit). False if the previous one is still unsent.
static bool CaptureDemolish(__int64 manager, int category)
{
    if (InterlockedCompareExchange(&g_demolishPending, 0, 0) != 0) {
        NoteCommitSkip(category, "previous demolish not sent yet", -1, -1, -1);
        return false;
    }
    __int64 thisPtr = GetPlacementManagerThisPtr();
    g_demolishCategory = category;
    g_demolishCursor[0] = *(float*)(thisPtr + CURSOR_X_OFFSET);
    g_demolishCursor[1] = *(float*)(thisPtr + CURSOR_Y_OFFSET);
    g_demolishCursor[2] = *(float*)(thisPtr + CURSOR_Z_OFFSET);
    g_demolishHasRange = ReadDemolishRange(manager, g_demolishRangeA, g_demolishRangeB);
    g_demolishPieceCount = g_demolishHasRange ? 0 : ReadDemolishPieces(manager, g_demolishPieces, ROAD_SYNC_MAX_DEMOLISH_PIECES);
    return true;
}

// ---------------------------------------------------------------------------
// What a demolish commit really removed
// ---------------------------------------------------------------------------
// Not every terrain_demolish commit leaves its piece in +0x380/+0x388: when
// the cursor is on a node (the new end right after a cut) the tool commits
// on the hovered node (FUN_1403abc90 ~290-320, fcaf0 ~2032-2140) and the
// range is not readable from the hook. So the segments near the cursor are
// copied before the original commit and compared after it: every interval of
// a segment that is gone and is not covered by a new segment was removed.
// All buffers are static - nothing is allocated inside the hook.

#define DIFF_MAX_SEGS 32
#define DIFF_MAX_POINTS 512
#define DIFF_RADIUS 60.0f
#define DIFF_MAX_RUNS 8

struct DiffSeg {
    __int64 ptr, n0, n1;
    int count;            // interior points
    float ends[2][3];     // node 0, node 1 positions
    float pts[DIFF_MAX_POINTS][3];
};
static DiffSeg g_diffSegs[DIFF_MAX_SEGS];
static int g_diffSegCount = 0;
static bool g_diffOverflow = false;

struct DiffRun { float a[3], b[3], cursor[3]; int intervals; };
static DiffRun g_diffRuns[DIFF_MAX_RUNS];
static int g_diffRunCount = 0;
static int g_diffGone = 0, g_diffNew = 0;

static int SegPointCount(__int64 seg)
{
    const float* pts = *(const float**)(seg + SEG_POINTS_BEGIN_OFFSET);
    const float* end = *(const float**)(seg + SEG_POINTS_END_OFFSET);
    return (pts && end > pts) ? (int)((end - pts) / 6) : 0; // 24-byte records
}

static bool NearXZ(const float* p, const float c[3], float r)
{
    float dx = p[0] - c[0], dz = p[2] - c[2];
    return dx * dx + dz * dz <= r * r;
}

// Position k on a snapshot: -1 = node 0, count = node 1, else point k.
static const float* DiffPos(const DiffSeg& d, int k)
{
    if (k < 0) return d.ends[0];
    if (k >= d.count) return d.ends[1];
    return d.pts[k];
}

static int DiffIndexOf(const DiffSeg& d, const float* p)
{
    for (int k = -1; k <= d.count; k++) {
        const float* q = DiffPos(d, k);
        if (fabsf(q[0] - p[0]) < 0.05f && fabsf(q[2] - p[2]) < 0.05f && fabsf(q[1] - p[1]) < 0.5f)
            return k;
    }
    return -2;
}

static void DiffSnapshot(__int64 manager, const float cursor[3])
{
    g_diffSegCount = 0;
    g_diffOverflow = false;
    __int64* it = *(__int64**)(manager + MGR_SEGMENTS_BEGIN_OFFSET);
    __int64* end = *(__int64**)(manager + MGR_SEGMENTS_END_OFFSET);
    for (; it && it < end; ++it) {
        __int64 seg = *it;
        if (!seg) continue;
        __int64 n0 = *(__int64*)(seg + SEG_NODE0_OFFSET);
        __int64 n1 = *(__int64*)(seg + SEG_NODE1_OFFSET);
        if (!n0 || !n1) continue;
        const float* pts = *(const float**)(seg + SEG_POINTS_BEGIN_OFFSET);
        int count = SegPointCount(seg);
        bool isNear = NearXZ((const float*)(n0 + NODE_POS_OFFSET), cursor, DIFF_RADIUS) ||
                    NearXZ((const float*)(n1 + NODE_POS_OFFSET), cursor, DIFF_RADIUS);
        for (int i = 0; !isNear && i < count; i++) isNear = NearXZ(pts + i * 6, cursor, DIFF_RADIUS);
        if (!isNear) continue;
        if (g_diffSegCount >= DIFF_MAX_SEGS || count > DIFF_MAX_POINTS) { g_diffOverflow = true; continue; }
        DiffSeg& d = g_diffSegs[g_diffSegCount++];
        d.ptr = seg; d.n0 = n0; d.n1 = n1; d.count = count;
        memcpy(d.ends[0], (const float*)(n0 + NODE_POS_OFFSET), 12);
        memcpy(d.ends[1], (const float*)(n1 + NODE_POS_OFFSET), 12);
        for (int i = 0; i < count; i++) memcpy(d.pts[i], pts + i * 6, 12);
    }
}

// Snapshot index of `seg` if it is unchanged (same object, nodes, point
// count and node positions), else -1.
static int DiffUnchanged(__int64 seg)
{
    __int64 n0 = *(__int64*)(seg + SEG_NODE0_OFFSET);
    __int64 n1 = *(__int64*)(seg + SEG_NODE1_OFFSET);
    int count = SegPointCount(seg);
    for (int j = 0; j < g_diffSegCount; j++) {
        const DiffSeg& d = g_diffSegs[j];
        if (d.ptr != seg || d.n0 != n0 || d.n1 != n1 || d.count != count) continue;
        if (n0 && memcmp(d.ends[0], (const float*)(n0 + NODE_POS_OFFSET), 12) != 0) continue;
        if (n1 && memcmp(d.ends[1], (const float*)(n1 + NODE_POS_OFFSET), 12) != 0) continue;
        return j;
    }
    return -1;
}

static void DiffCompare(__int64 manager, const float cursor[3])
{
    static bool alive[DIFF_MAX_SEGS];
    static unsigned char covered[DIFF_MAX_SEGS][DIFF_MAX_POINTS + 1]; // interval k joins positions k-1 and k
    g_diffRunCount = 0;
    g_diffGone = g_diffNew = 0;
    memset(alive, 0, sizeof(alive));
    for (int j = 0; j < g_diffSegCount; j++) memset(covered[j], 0, g_diffSegs[j].count + 1);

    __int64* it = *(__int64**)(manager + MGR_SEGMENTS_BEGIN_OFFSET);
    __int64* end = *(__int64**)(manager + MGR_SEGMENTS_END_OFFSET);
    // Pass 1: which snapshot segments are untouched.
    for (__int64* p = it; p && p < end; ++p) {
        int j = *p ? DiffUnchanged(*p) : -1;
        if (j >= 0) alive[j] = true;
    }
    // Pass 2: new segments near the cursor cover parts of the gone ones.
    for (__int64* p = it; p && p < end; ++p) {
        __int64 seg = *p;
        if (!seg || DiffUnchanged(seg) >= 0) continue;
        __int64 n0 = *(__int64*)(seg + SEG_NODE0_OFFSET);
        __int64 n1 = *(__int64*)(seg + SEG_NODE1_OFFSET);
        if (!n0 || !n1) continue;
        const float* a = (const float*)(n0 + NODE_POS_OFFSET);
        const float* b = (const float*)(n1 + NODE_POS_OFFSET);
        if (!NearXZ(a, cursor, DIFF_RADIUS * 4) && !NearXZ(b, cursor, DIFF_RADIUS * 4)) continue;
        g_diffNew++;
        for (int g = 0; g < g_diffSegCount; g++) {
            if (alive[g]) continue;
            int ia = DiffIndexOf(g_diffSegs[g], a), ib = DiffIndexOf(g_diffSegs[g], b);
            if (ia == -2 || ib == -2 || ia == ib) continue;
            int lo = ia < ib ? ia : ib, hi = ia < ib ? ib : ia;
            for (int k = lo + 1; k <= hi; k++) covered[g][k] = 1;
        }
    }
    // Uncovered runs of intervals on the gone segments were removed.
    for (int g = 0; g < g_diffSegCount; g++) {
        if (alive[g]) continue;
        g_diffGone++;
        const DiffSeg& d = g_diffSegs[g];
        int k = 0;
        while (k <= d.count) {
            if (covered[g][k]) { k++; continue; }
            int first = k;
            while (k <= d.count && !covered[g][k]) k++;
            if (g_diffRunCount >= DIFF_MAX_RUNS) continue;
            DiffRun& r = g_diffRuns[g_diffRunCount++];
            int rs = first - 1, re = k - 1; // intervals first..k-1 = positions rs..re
            memcpy(r.a, DiffPos(d, rs), 12);
            memcpy(r.b, DiffPos(d, re), 12);
            r.intervals = re - rs;
            // Cursor for the receiver's tool frame: a point inside the piece,
            // or the middle of its only interval.
            if (re - rs >= 2) {
                memcpy(r.cursor, DiffPos(d, (rs + re) / 2), 12);
            } else {
                for (int c = 0; c < 3; c++) r.cursor[c] = (r.a[c] + r.b[c]) * 0.5f;
            }
        }
    }
}

// Results of the last demolish commit, handed to FlushCommitCaptures with
// the rest of the demolish capture.
static DiffRun g_demolishRuns[DIFF_MAX_RUNS];
static int g_demolishRunCount = 0;
static int g_demolishDiffGone = 0, g_demolishDiffNew = 0, g_demolishDiffSegs = 0;
static bool g_demolishDiffOverflow = false, g_demolishDiffOk = false;

// Lockstep (lockstep/commands): the local tool's commit becomes a command and
// is not made here - every PC makes it through the replay at the next tick
// boundary, this one included. The same three kinds as the capture above: a
// demolition with terrain_demolish (a cut the hook cannot read - the cursor on
// a hovered node - is refused, on every PC alike), an upgrade, or a segment.
// A commit the engine marked invalid builds nothing anywhere. True when the
// commit was taken (the original is then not called).
static RoadSyncMsg g_commandSegment; // ~48 KB: main thread only

// Lockstep: the demolition tool commits every frame while the button is held
// over a piece, and the piece stays until its command is made at a tick
// boundary - a piece already sent and not made yet is not sent again. Main
// thread (the commit hook and the commands' boundary).
#define DEMOLISH_PENDING_MAX 16
#define DEMOLISH_MAX_PIECES 64 // whole segments of one removal drag
#define DEMOLISH_PENDING_MS 5000
struct PendingDemolish {
    ULONGLONG at;
    RoadSyncDemolishMsg msg;
    __int64 seg; // a single piece: its segment and point range at the capture
    int rs, re;
    bool hovered; // a hover demolition: the hovered node / edge are its key
    RoadSyncDemolishHover hover;
};
static PendingDemolish g_pendingDemolish[DEMOLISH_PENDING_MAX];

static bool SameDemolish(const RoadSyncDemolishMsg& a, const RoadSyncDemolishMsg& b)
{
    if (!a.hasRange && !a.pieceCount) return false; // a hover demolition: compared by its hover
    if (a.category != b.category || a.hasRange != b.hasRange || a.pieceCount != b.pieceCount) return false;
    if (a.hasRange) return memcmp(a.rangeA, b.rangeA, sizeof(a.rangeA)) == 0 && memcmp(a.rangeB, b.rangeB, sizeof(a.rangeB)) == 0;
    return memcmp(a.pieces, b.pieces, sizeof(a.pieces[0]) * (a.pieceCount > 0 ? a.pieceCount : 0)) == 0;
}

// True when this piece is still waiting for its command - or, on the same
// segment, overlaps one that is (the brush moved while the cut waited for the
// tick boundary; after that cut the overlapping window would miss its ends) -
// else it is remembered. seg 0: whole segments, compared as they are.
static bool DemolishAlreadySent(const RoadSyncDemolishMsg& m, __int64 seg = 0, int rs = 0, int re = 0,
                                const RoadSyncDemolishHover* hover = nullptr)
{
    ULONGLONG now = GetTickCount64();
    int free = -1;
    for (int i = 0; i < DEMOLISH_PENDING_MAX; i++) {
        PendingDemolish& p = g_pendingDemolish[i];
        if (p.at && now - p.at > DEMOLISH_PENDING_MS) p.at = 0;
        if (!p.at) {
            if (free < 0) free = i;
            continue;
        }
        if (hover) {
            if (p.hovered && p.msg.category == m.category && memcmp(&p.hover, hover, sizeof(*hover)) == 0) return true;
            continue;
        }
        if (SameDemolish(p.msg, m)) return true;
        if (seg && p.seg == seg && rs < p.re && p.rs < re) return true;
    }
    if (free < 0) free = 0;
    PendingDemolish& n = g_pendingDemolish[free];
    n.at = now;
    n.msg = m;
    n.seg = seg;
    n.rs = rs;
    n.re = re;
    n.hovered = hover != nullptr;
    if (hover) n.hover = *hover;
    else memset(&n.hover, 0, sizeof(n.hover));
    return false;
}

void LocalBuilds_DemolishMade(const RoadSyncDemolishMsg& m, const RoadSyncDemolishHover* hover)
{
    for (int i = 0; i < DEMOLISH_PENDING_MAX; i++) {
        PendingDemolish& p = g_pendingDemolish[i];
        if (!p.at) continue;
        if (hover ? (p.hovered && p.msg.category == m.category && memcmp(&p.hover, hover, sizeof(*hover)) == 0)
                  : (!p.hovered && SameDemolish(p.msg, m)))
            p.at = 0;
    }
}

// Why a bulldozer commit's piece could not be read (lockstep diagnostics, capped).
static int g_hoverDemolishLogged = 0;

// The piece +0x380 is one of the network's segments (after a removal the tool
// keeps its selection on the segment that is gone).
static bool SegmentListed(__int64 manager, __int64 seg)
{
    __int64* it = *(__int64**)(manager + 0x2B0);
    __int64* end = *(__int64**)(manager + 0x2B8);
    for (; seg && it && it < end; ++it)
        if (*it == seg) return true;
    return false;
}

static void SubmitUpgradeCommandChunks(__int64 manager, int category)
{
    int totalPieces = 0;
    RoadSyncUpgradeMsg m = {};
    if (!LocalBuilds_FillUpgrade(manager, category, m, 0, &totalPieces)) return;
    char tool[128];
    ReadActiveToolName(GetPlacementManagerThisPtr(), tool, sizeof(tool));
    if (CheckAndLogRoadDlcBlocked(m.category, m.newType, tool[0] ? tool : nullptr)) return;
    const char* upgDesc = Tr("модернизация дороги/сети", "road/network upgrade");
    if (!TwoStates_CheckBuildAllowed(m.pieces[0].segStart[0], m.pieces[0].segStart[2], upgDesc) ||
        !TwoStates_CheckBuildAllowed(m.pieces[0].segEnd[0], m.pieces[0].segEnd[2], upgDesc))
        return;

    TerrainHook_LockstepFlush();
    m.mode = BuildMode_Read();
    Commands_Submit(LS_CMD_UPGRADE, &m, sizeof(m));
    for (int at = ROAD_SYNC_MAX_UPGRADE_PIECES; at < totalPieces; at += ROAD_SYNC_MAX_UPGRADE_PIECES) {
        RoadSyncUpgradeMsg nextChunk = {};
        if (LocalBuilds_FillUpgrade(manager, category, nextChunk, at, nullptr)) {
            nextChunk.mode = m.mode;
            Commands_Submit(LS_CMD_UPGRADE, &nextChunk, sizeof(nextChunk));
        }
    }
}

static bool TakeCommitAsCommand(__int64 manager, int category)
{
    __try {
        if (IsDemolishToolActive(manager)) {
            bool multi = *(unsigned char*)(manager + MGR_UPG_MULTI_OFFSET) != 0;
            __int64 seg = *(__int64*)(manager + MGR_UPG_SEGMENT_OFFSET);
            // No piece under the brush: the commit removes only with +0x390 set (518a80).
            if (*(unsigned char*)(manager + MGR_UPG_GATE_OFFSET) == 0) {
                return true;
            }
            bool listed = multi || SegmentListed(manager, seg);
            RoadSyncDemolishMsg m = {};
            __int64 thisPtr = GetPlacementManagerThisPtr();
            m.category = category;
            m.demolishType = *(int*)(manager + MGR_TYPE_OFFSET);
            m.mode = BuildMode_Read();
            m.cursor[0] = *(float*)(thisPtr + CURSOR_X_OFFSET);
            m.cursor[1] = *(float*)(thisPtr + CURSOR_Y_OFFSET);
            m.cursor[2] = *(float*)(thisPtr + CURSOR_Z_OFFSET);
            if (!TwoStates_CheckDemolishAllowed(m.cursor[0], m.cursor[2], Tr("снос инфраструктуры", "infrastructure demolition"))) {
                RoadSync_ClearCategoryPreview(category);
                return true;
            }
            m.hasRange = listed && ReadDemolishRange(manager, m.rangeA, m.rangeB) ? 1 : 0;
            // A removal drag over many segments: the message holds 8, so the
            // rest go in further commands (whole segments, independent).
            static RoadSyncUpgradePiece s_pieces[DEMOLISH_MAX_PIECES];
            int all = m.hasRange || !listed ? 0 : ReadDemolishPieces(manager, s_pieces, DEMOLISH_MAX_PIECES);
            if (!m.hasRange && all == 0) {
                // The piece is not readable (in normal play these are the commits
                // the old capture had to find by comparing segments): the cursor
                // on a cut's end, removed through the hovered node or edge.
                int rs = *(int*)(manager + MGR_UPG_RANGE_START_OFFSET), re = *(int*)(manager + MGR_UPG_RANGE_END_OFFSET);
                int count = !multi && seg && listed ? (int)((*(__int64*)(seg + SEG_POINTS_END_OFFSET) - *(__int64*)(seg + SEG_POINTS_BEGIN_OFFSET)) / 0x18) : -1;
                static LsDemolishHoverMsg s_hover;
                memset(&s_hover, 0, sizeof(s_hover));
                s_hover.m = m;
                bool haveHover = RoadSync_ReadDemolishHover(manager, &s_hover.hover);
                if (g_hoverDemolishLogged < 60) {
                    ++g_hoverDemolishLogged;
                    Logf("republicmp  LOCKSTEP: bulldozer piece not readable (multi %d, segment %s, points %d, range %d..%d) - hovered node %d, edge %d%s",
                         multi ? 1 : 0, !seg ? "none" : listed ? "listed" : "not in the network", count, rs, re,
                         s_hover.hover.nodeKind, s_hover.hover.edgeKind, haveHover ? " - sent with the hover" : " - nothing to send");
                }
                if (haveHover && !DemolishAlreadySent(m, 0, 0, 0, &s_hover.hover))
                    Commands_Submit(LS_CMD_NET_DEMOLISH, &s_hover, sizeof(s_hover));
                RoadSync_ClearCategoryPreview(category);
                return true;
            }
            if (m.hasRange) {
                if (!DemolishAlreadySent(m, seg, *(int*)(manager + MGR_UPG_RANGE_START_OFFSET),
                                         *(int*)(manager + MGR_UPG_RANGE_END_OFFSET))) {
                    Logf("republicmp  LOCKSTEP: demolition piece (%.1f,%.1f)-(%.1f,%.1f) range (%d,%d)", m.rangeA[0], m.rangeA[2],
                         m.rangeB[0], m.rangeB[2], *(int*)(manager + MGR_UPG_RANGE_START_OFFSET),
                         *(int*)(manager + MGR_UPG_RANGE_END_OFFSET));
                    Commands_Submit(LS_CMD_NET_DEMOLISH, &m, sizeof(m));
                }
            } else if (all > 0) {
                const int chunk = (int)(sizeof(m.pieces) / sizeof(m.pieces[0]));
                for (int at = 0; at < all; at += chunk) {
                    m.pieceCount = all - at < chunk ? all - at : chunk;
                    memset(m.pieces, 0, sizeof(m.pieces));
                    memcpy(m.pieces, s_pieces + at, sizeof(m.pieces[0]) * m.pieceCount);
                    if (DemolishAlreadySent(m)) continue;
                    Logf("republicmp  LOCKSTEP: demolition of %d whole segment(s) (%d-%d of %d in the drag)", m.pieceCount, at + 1,
                         at + m.pieceCount, all);
                    Commands_Submit(LS_CMD_NET_DEMOLISH, &m, sizeof(m));
                }
            } else {
                int count = 0;
                if (!multi && seg) count = (int)((*(__int64*)(seg + SEG_POINTS_END_OFFSET) - *(__int64*)(seg + SEG_POINTS_BEGIN_OFFSET)) / 0x18);
                NoteCommitSkip(category, "lockstep: the demolition piece cannot be read (count, range start, range end)", count,
                               *(int*)(manager + MGR_UPG_RANGE_START_OFFSET), *(int*)(manager + MGR_UPG_RANGE_END_OFFSET));
            }
            RoadSync_ClearCategoryPreview(category);
            return true;
        }
        if (*(unsigned char*)(manager + MGR_UPG_GATE_OFFSET) != 0) {
            SubmitUpgradeCommandChunks(manager, category);
            RoadSync_ClearCategoryPreview(category);
            return true;
        }
        memset(&g_commandSegment, 0, sizeof(g_commandSegment));
        if (FillSegment(manager, category, g_commandSegment.seg)) {
            char tool[128];
            ReadActiveToolName(GetPlacementManagerThisPtr(), tool, sizeof(tool));
            if (CheckAndLogRoadDlcBlocked(g_commandSegment.seg.category, g_commandSegment.seg.typeId, tool[0] ? tool : nullptr)) {
                RoadSync_ClearCategoryPreview(category);
                return true;
            }
            const char* segDesc = Tr("строительство дороги/сети", "road/network construction");
            if (!TwoStates_CheckBuildAllowed(g_commandSegment.seg.startNode[0], g_commandSegment.seg.startNode[2], segDesc) ||
                !TwoStates_CheckBuildAllowed(g_commandSegment.seg.endNode[0], g_commandSegment.seg.endNode[2], segDesc)) {
                RoadSync_ClearCategoryPreview(category);
                return true;
            }
            TerrainHook_LockstepFlush();
            g_commandSegment.mode = BuildMode_Read();
            size_t segBytes = ROAD_SYNC_MSG_HEADER_BYTES + RoadSync_PointBytes(g_commandSegment.seg.pointCount);
            Commands_Submit(LS_CMD_SEGMENT, &g_commandSegment, segBytes);
        }
        RoadSync_ClearCategoryPreview(category);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        NoteCommitSkip(category, "lockstep: exception reading the commit - not made", -1, -1, -1);
        RoadSync_ClearCategoryPreview(category);
        return true;
    }
}

// Entry of FUN_140518a80. Captures tool commits, then always runs the
// original unchanged.
void HookedRoadCommit(__int64 manager,
                      unsigned __int64 p2, unsigned __int64 p3,
                      unsigned __int64 p4, unsigned int p5,
                      unsigned __int64 p6, unsigned __int64 p7)
{
    if (SaveSync_GetState() == SESSION_IDLE && !Determinism_SessionRunning() && !IsDualTestbed()) {
        g_origRoadCommit(manager, p2, p3, p4, p5, p6, p7);
        return;
    }
    int category = RoadSync_CategoryForManager(GetPlacementManagerThisPtr(), manager);
    if ((SyncBlock_IsActive() || SaveSync_IsWaitingLobbyActive() || (NativeMenu_IsHostOnNextLoad() && SaveSync_GetState() != SESSION_IDLE)) &&
        category >= 0 && p2 == 0 && !RoadSync_IsApplyingSegment()) {
        RoadSync_ClearCategoryPreview(category);
        SaveSync_NotifyWaitingLobbyActionBlocked();
        return;
    }
    uintptr_t retRva = (uintptr_t)_ReturnAddress() - (uintptr_t)g_exeBase;
    bool fromToolWrapper = (retRva >= 0x3CB060 && retRva < 0x3F70D0);
    if (category >= 0 && p2 == 0 && fromToolWrapper && !RoadSync_IsApplyingSegment() &&
        !DemolishHook_InDemolish() && InterlockedCompareExchange(&g_buildingPlacementDepth, 0, 0) == 0 &&
        ShouldBlockRoadCommitByDlc(manager, category)) {
        RoadSync_ClearCategoryPreview(category);
        return;
    }
    if (category >= 0 && p2 == 0 && p3 == 0 && fromToolWrapper && Commands_TakeUi() && !RoadSync_IsApplyingSegment() &&
        !DemolishHook_InDemolish() && InterlockedCompareExchange(&g_buildingPlacementDepth, 0, 0) == 0) {
        if (Determinism_InStepFrame()) {
            static volatile LONG s_unwrappedCommitWarn = 0;
            if (InterlockedIncrement(&s_unwrappedCommitWarn) <= 10) {
                Logf("republicmp  ROAD_COMMIT: WARNING unwrapped tool wrapper commit at retRva=0x%llX (cat=%d) during step frame - still intercepted for lockstep",
                     (unsigned long long)retRva, category);
            }
        }
        if (TakeCommitAsCommand(manager, category))
            return;
    }
    // With the determinism layer on (lockstep, probe) the replay channels are
    // not used: what the simulation commits itself is not captured for them.
    if (Determinism_IsActive()) {
        g_origRoadCommit(manager, p2, p3, p4, p5, p6, p7);
        return;
    }
    // Tool wrappers always commit with p2 == 0; replays of remote work are
    // never echoed back.
    // Commits inside a demolition are its own side effects - the demolition
    // itself is synced (world_sync/buildings/demolish_hook).
    if (category >= 0 && p2 == 0 && !RoadSync_IsApplyingSegment() && !DemolishHook_InDemolish()) {
        if (InterlockedCompareExchange(&g_buildingPlacementDepth, 0, 0) != 0) {
            // Local placements: sent after the building (see CaptureAccessRoad).
            // Remote replays lay no roads (param_4 = 1); nothing to do.
            if (!BuildSync_IsApplyingRemote()) {
                __try {
                    CaptureAccessRoad(manager, category);
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                }
            }
        } else {
            if (TwoStates_IsActive()) {
                bool allowed = true;
                __try {
                    __int64 thisPtr = GetPlacementManagerThisPtr();
                    float cx = *(float*)(thisPtr + CURSOR_X_OFFSET);
                    float cz = *(float*)(thisPtr + CURSOR_Z_OFFSET);
                    int typeId = *(int*)(manager + MGR_TYPE_OFFSET);
                    char tool[128];
                    ReadActiveToolName(thisPtr, tool, sizeof(tool));
                    if (IsDemolishToolActive(manager)) {
                        allowed = TwoStates_CheckDemolishAllowed(cx, cz, Tr("снос инфраструктуры", "infrastructure demolition"));
                    } else if (CheckAndLogRoadDlcBlocked(category, typeId, tool[0] ? tool : nullptr)) {
                        allowed = false;
                    } else {
                        allowed = TwoStates_CheckBuildAllowed(cx, cz, Tr("строительство дороги/сети", "road/network construction"));
                    }
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                }
                if (!allowed) {
                    RoadSync_ClearCategoryPreview(category);
                    return;
                }
            }
            bool demolish = false;
            __try {
                if (IsDemolishToolActive(manager))
                    demolish = CaptureDemolish(manager, category);
                else if (*(unsigned char*)(manager + MGR_UPG_GATE_OFFSET) != 0)
                    CaptureUpgrade(manager, category);
                else
                    CaptureSegment(manager, category);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                // Nothing may escape into the game's commit.
                demolish = false;
            }
            if (demolish) {
                // Published only after the commit and the diff.
                float cursor[3] = { g_demolishCursor[0], g_demolishCursor[1], g_demolishCursor[2] };
                bool snapped = false;
                __try {
                    DiffSnapshot(manager, cursor);
                    snapped = true;
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                }
                g_demolishDiffOk = false;
                g_demolishRunCount = 0;
                g_origRoadCommit(manager, p2, p3, p4, p5, p6, p7);
                if (snapped) {
                    __try {
                        DiffCompare(manager, cursor);
                        memcpy(g_demolishRuns, g_diffRuns, sizeof(g_diffRuns));
                        g_demolishRunCount = g_diffRunCount;
                        g_demolishDiffGone = g_diffGone;
                        g_demolishDiffNew = g_diffNew;
                        g_demolishDiffSegs = g_diffSegCount;
                        g_demolishDiffOverflow = g_diffOverflow;
                        g_demolishDiffOk = true;
                    } __except (EXCEPTION_EXECUTE_HANDLER) {
                        g_demolishRunCount = 0;
                    }
                }
                MemoryBarrier();
                InterlockedExchange(&g_demolishPending, 1);
                return;
            }
        }
    }
    g_origRoadCommit(manager, p2, p3, p4, p5, p6, p7);
}

// Sends whatever the commit hook captured since the last frame.
static void FlushCommitCaptures()
{
    if (InterlockedCompareExchange(&g_commitSkipPending, 0, 0) != 0) {
        Logf("republicmp  ROAD_COMMIT: %s commit not sent - %s (points=%d valid=%d type=%d error=%d subcode=0x%x attached=%d/%d)",
             RoadSync_GetCategoryInfo(g_commitSkip.category)->name, g_commitSkip.reason,
             g_commitSkip.count, g_commitSkip.valid, g_commitSkip.type, g_commitSkip.error, g_commitSkip.subcode,
             g_commitSkip.attached[0], g_commitSkip.attached[1]);
        InterlockedExchange(&g_commitSkipPending, 0);
    }

    if (InterlockedCompareExchange(&g_segmentPending, 0, 0) != 0) {
        const RoadSyncSegment& seg = g_segmentCapture;
        Logf("republicmp  ROAD_COMMIT: %s type=%d variant=%d points=%d start=(%.3f,%.3f,%.3f) end=(%.3f,%.3f,%.3f) startPort=%d endPort=%d",
             RoadSync_GetCategoryInfo(seg.category)->name, seg.typeId, seg.variant, seg.pointCount,
             seg.startNode[0], seg.startNode[1], seg.startNode[2],
             seg.endNode[0], seg.endNode[1], seg.endNode[2],
             seg.startPort.valid ? seg.startPort.portIndex : -1,
             seg.endPort.valid ? seg.endPort.portIndex : -1);
        if (seg.category == ROAD_SYNC_CATEGORY_POWER_HIGH || seg.category == ROAD_SYNC_CATEGORY_POWER_LOW)
            Logf("republicmp  ROAD_COMMIT:   power line end: %s",
                 g_segmentCaptureEndHover == 1 ? "on a hovered node"
                 : g_segmentCaptureEndHover == 2 ? "on a hovered edge (joins mid-line)" : "free");
        RoadSync_SendSegment(seg);
        InterlockedExchange(&g_segmentPending, 0);
    }

    if (InterlockedCompareExchange(&g_upgradePending, 0, 0) != 0) {
        RoadSyncUpgradeMsg up = g_upgradeCapture;
        InterlockedExchange(&g_upgradePending, 0);
        Logf("republicmp  ROAD_COMMIT: upgrade %s newType=%d newVariant=%d pieces=%d",
             RoadSync_GetCategoryInfo(up.category)->name, up.newType, up.newVariant, up.pieceCount);
        RoadSync_SendUpgrade(up);
    }

    if (InterlockedCompareExchange(&g_demolishPending, 0, 0) != 0) {
        int category = g_demolishCategory;
        float cursor[3] = { g_demolishCursor[0], g_demolishCursor[1], g_demolishCursor[2] };
        bool hasRange = g_demolishHasRange;
        int pieceCount = g_demolishPieceCount;
        RoadSyncUpgradePiece pieces[ROAD_SYNC_MAX_DEMOLISH_PIECES];
        memcpy(pieces, g_demolishPieces, sizeof(pieces));
        float a[3] = { g_demolishRangeA[0], g_demolishRangeA[1], g_demolishRangeA[2] };
        float b[3] = { g_demolishRangeB[0], g_demolishRangeB[1], g_demolishRangeB[2] };
        bool diffOk = g_demolishDiffOk;
        int runCount = diffOk ? g_demolishRunCount : 0;
        DiffRun runs[DIFF_MAX_RUNS];
        memcpy(runs, g_demolishRuns, sizeof(runs));
        int diffSegs = g_demolishDiffSegs, diffGone = g_demolishDiffGone, diffNew = g_demolishDiffNew;
        bool diffOverflow = g_demolishDiffOverflow;
        InterlockedExchange(&g_demolishPending, 0);

        // No readable range: send what the commit really removed instead
        // (the node clean-up commits right after a cut).
        bool fromDiff = !hasRange && pieceCount == 0 && runCount > 0;
        if (fromDiff)
            Logf("republicmp  ROAD_COMMIT: DEMOLISH %s at cursor (%.2f,%.2f,%.2f) - %d piece(s) from the diff",
                 RoadSync_GetCategoryInfo(category)->name, cursor[0], cursor[1], cursor[2], runCount);
        if (diffOk) {
            Logf("republicmp  ROAD_COMMIT:   diff: %d segment(s) near the cursor%s, %d gone, %d new, %d removed piece(s)",
                 diffSegs, diffOverflow ? " (some skipped - too many/too long)" : "", diffGone, diffNew, runCount);
            for (int i = 0; i < runCount; i++)
                Logf("republicmp  ROAD_COMMIT:   removed (%.2f,%.2f,%.2f)-(%.2f,%.2f,%.2f) %d interval(s)",
                     runs[i].a[0], runs[i].a[1], runs[i].a[2], runs[i].b[0], runs[i].b[1], runs[i].b[2],
                     runs[i].intervals);
        }
        if (fromDiff) {
            for (int i = 0; i < runCount; i++)
                RoadSync_SendDemolish(category, runs[i].cursor, runs[i].a, runs[i].b, nullptr, 0);
            return;
        }
        if (hasRange)
            Logf("republicmp  ROAD_COMMIT: DEMOLISH %s at cursor (%.2f,%.2f,%.2f) piece (%.2f,%.2f,%.2f)-(%.2f,%.2f,%.2f)",
                 RoadSync_GetCategoryInfo(category)->name, cursor[0], cursor[1], cursor[2],
                 a[0], a[1], a[2], b[0], b[1], b[2]);
        else if (pieceCount > 0)
            Logf("republicmp  ROAD_COMMIT: DEMOLISH %s at cursor (%.2f,%.2f,%.2f) - %d whole segment(s)",
                 RoadSync_GetCategoryInfo(category)->name, cursor[0], cursor[1], cursor[2], pieceCount);
        else
            Logf("republicmp  ROAD_COMMIT: DEMOLISH %s at cursor (%.2f,%.2f,%.2f) (piece unknown)",
                 RoadSync_GetCategoryInfo(category)->name, cursor[0], cursor[1], cursor[2]);
        RoadSync_SendDemolish(category, cursor, hasRange ? a : nullptr, hasRange ? b : nullptr, pieces, pieceCount);
    }
}

// ---------------------------------------------------------------------------
// Per-frame tick
// ---------------------------------------------------------------------------

static bool g_toolDragActive = false;

bool LocalBuilds_IsToolDragActive()
{
    return g_toolDragActive;
}

void LocalBuilds_Tick()
{
    if (!IsWorldLoaded()) return;

    __int64 thisPtr = GetPlacementManagerThisPtr();
    __try {
        g_toolDragActive = *(char*)(thisPtr + TOOL_DRAG_ACTIVE_OFFSET) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_toolDragActive = false;
    }

    if (g_toolDragActive && !RoadSync_IsApplyingSegment() &&
        (SaveSync_GetState() != SESSION_IDLE || Determinism_SessionRunning() || IsDualTestbed())) {
        char tool[128];
        if (ReadActiveToolName(thisPtr, tool, sizeof(tool)) && !LocalBuilds_IsDemolishToolName(tool)) {
            int activeCat = CategoryFromToolName(tool);
            if (activeCat >= 0) {
                const RoadSyncCategoryInfo* info = RoadSync_GetCategoryInfo(activeCat);
                __int64 manager = 0;
                if (info && SafeReadPod((const void*)(thisPtr + info->managerOffset), &manager) &&
                    IsPointerLikeX64((uint64_t)manager) && ShouldBlockRoadCommitByDlc(manager, activeCat)) {
                    RoadSync_ClearCategoryPreview(activeCat);
                    g_toolDragActive = false;
                }
            }
        }
    }

    FlushCommitCaptures();

}

// ---------------------------------------------------------------------------
// Building placement hook
// ---------------------------------------------------------------------------

// Lockstep (lockstep/commands): the building tool runs with the real mouse,
// so the game itself decides what a press is: levelling the ground (2cb6aa,
// held: the timer +d2bc), an error, the interface's (2bade0 returns at once
// while a menu is open). Only the press that would place - the left-press
// read at 2cc37c with the placement valid (world+11a10 == -1) - is taken here
// (LocalBuilds_PlacementPress, through sim_patches): it reads "not pressed"
// for the game and becomes a placement command that every PC makes at the
// next tick boundary (BuildSync_ApplyPlacementCommand). The inputs are the
// ones the replay multiplayer sends.
static __int64 g_placeWorld = 0;
static char* g_placeType = nullptr;
static unsigned __int64 g_placeParam5 = 0;
static bool g_placeOpen = false;

static bool CheckLocalClickBuildingAllowed(const char* typeName, float cursorX, float cursorZ)
{
    if (!ModSync_CheckBuildingTypeAllowed(typeName)) return false;
    if (!BuildSync_CheckUserBuildingAllowed(typeName)) return false;
    if (LooksLikeValidType(typeName) && !SaveSync_CheckBuildingDlcAllowed(typeName)) return false;
    if (TwoStates_IsActive() &&
        !TwoStates_CheckBuildAllowed(cursorX, cursorZ, Tr("строительство здания", "building construction"))) {
        return false;
    }
    return true;
}

bool LocalBuilds_CheckClickAllowedForTest(const char* typeName, float cursorX, float cursorZ)
{
    return CheckLocalClickBuildingAllowed(typeName, cursorX, cursorZ);
}

static void PlacementAsCommand(__int64 param_1, char* param_2, char param_3, char param_4,
                               unsigned __int64 param_5, unsigned int param_6, char param_7, char param_8)
{
    void** vecBeginPtr = (void**)((uintptr_t)g_exeBase + VEC_BUILDINGS_BEGIN_RVA);
    void** vecEndPtr = (void**)((uintptr_t)g_exeBase + VEC_BUILDINGS_END_RVA);
    long long before = BuildingCount(*vecBeginPtr, *vecEndPtr);
    bool lmbDown = false;
    float cx = 0.0f;
    float cz = 0.0f;
    __try {
        lmbDown = *(g_exeBase + PLACE_LMB_HELD_RVA) || *(g_exeBase + PLACE_LMB_JUST_PRESSED_RVA);
        if (lmbDown) {
            char typeName[64] = {};
            SafeReadCStringDirect(param_2, typeName, sizeof(typeName));
            cx = *(float*)(param_1 + CURSOR_X_OFFSET);
            cz = *(float*)(param_1 + CURSOR_Z_OFFSET);
            if (!CheckLocalClickBuildingAllowed(typeName, cx, cz)) {
                *(g_exeBase + PLACE_LMB_HELD_RVA) = 0;
                *(g_exeBase + PLACE_LMB_JUST_PRESSED_RVA) = 0;
                lmbDown = false;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        lmbDown = false;
    }
    const int activeOwner = TwoStates_IsActive() ? TwoStates_LocalState() : 0;
    const bool scoped = lmbDown &&
                        ViewListScope_BeginPlacement(cx - PLACE_SCOPE_MARGIN, cz - PLACE_SCOPE_MARGIN,
                                                     cx + PLACE_SCOPE_MARGIN, cz + PLACE_SCOPE_MARGIN,
                                                     activeOwner);
    PlacementCollision_BeginScope(lmbDown);
    if (lmbDown) PlacementCollision_ResetLastHitDiag();
    g_placeWorld = param_1;
    g_placeType = param_2;
    g_placeParam5 = param_5;
    g_placeOpen = true;
    LocalBuilds_BeginBuildingPlacement();
    __try {
        g_origUniversal(param_1, param_2, param_3, param_4, param_5, param_6, param_7, param_8);
    } __finally {
        LocalBuilds_EndBuildingPlacement();
        g_placeOpen = false;
        PlacementCollision_EndScope(lmbDown);
        if (scoped) ViewListScope_End();
    }
    if (BuildingCount(*vecBeginPtr, *vecEndPtr) != before)
        Logf("republicmp  LOCKSTEP: the building tool placed a building here by itself - not covered, the PCs will differ");
}

static bool s_inPressValidation = false;

static bool ValidateLocalPressInCollisionScope(__int64 world, char* typePtr, unsigned __int64 param5,
                                               float cx, float cz)
{
    if (PlacementCollision_InScope() || !g_origUniversal || !g_exeBase) return true;
    if (!SafeOriginalBytesMatch(reinterpret_cast<const unsigned char*>(g_origUniversal),
                                kUniversalExpect, sizeof(kUniversalExpect))) {
        return true;
    }
    const int activeOwner = TwoStates_IsActive() ? TwoStates_LocalState() : 0;
    const bool scoped = ViewListScope_BeginPlacement(cx - PLACE_SCOPE_MARGIN, cz - PLACE_SCOPE_MARGIN,
                                                     cx + PLACE_SCOPE_MARGIN, cz + PLACE_SCOPE_MARGIN,
                                                     activeOwner);
    PlacementCollision_BeginScope(true);
    PlacementCollision_ResetLastHitDiag();
    s_inPressValidation = true;
    unsigned char savedHeld = 0;
    unsigned char savedPressed = 0;
    bool valid = false;
    __try {
        savedHeld = *(g_exeBase + PLACE_LMB_HELD_RVA);
        savedPressed = *(g_exeBase + PLACE_LMB_JUST_PRESSED_RVA);
        *(g_exeBase + PLACE_LMB_HELD_RVA) = 0;
        *(g_exeBase + PLACE_LMB_JUST_PRESSED_RVA) = 0;
        g_origUniversal(world, typePtr, 0, 0, param5, 0xffffffff, 0, 0);
        valid = *(const int*)(world + PLACEMENT_RESULT_OFFSET) == -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        valid = false;
    }
    __try {
        *(g_exeBase + PLACE_LMB_HELD_RVA) = savedHeld;
        *(g_exeBase + PLACE_LMB_JUST_PRESSED_RVA) = savedPressed;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    s_inPressValidation = false;
    PlacementCollision_EndScope(true);
    if (scoped) ViewListScope_End();
    return valid;
}

bool LocalBuilds_PlacementPress()
{
    if (s_inPressValidation) return false;
    if (SaveSync_GetState() == SESSION_IDLE && !Determinism_SessionRunning() && !IsDualTestbed())
        return false;
    if (SyncBlock_IsActive() || SaveSync_IsWaitingLobbyActive() || (NativeMenu_IsHostOnNextLoad() && SaveSync_GetState() != SESSION_IDLE)) {
        SaveSync_NotifyWaitingLobbyActionBlocked();
        return true;
    }
    if (!g_placeOpen || BuildSync_IsApplyingRemote() || !Commands_TakeLocal()) return false;
    __int64 world = g_placeWorld;
    const bool noAutoConn = InputBlock_IsButtonDownRaw(INPUT_BIND_BUILDING_SLOW_ROTATE);
    BuildSyncMsg msg = {};
    __try {
        if (*(int*)(world + PLACEMENT_RESULT_OFFSET) != -1) return false; // not a valid place: the game shows why
        char typeName[64];
        SafeReadCStringDirect(g_placeType, typeName, sizeof(typeName));
        if (!LooksLikeValidType(typeName)) return false;
        msg.kind = BUILD_SYNC_KIND_PLACE;
        msg.mode = BuildMode_Read();
        msg.cursorX = msg.x = *(float*)(world + CURSOR_X_OFFSET);
        msg.cursorY = msg.y = *(float*)(world + CURSOR_Y_OFFSET);
        msg.cursorZ = msg.z = *(float*)(world + CURSOR_Z_OFFSET);
        msg.cursorRot = *(float*)(world + CURSOR_YAW_OFFSET);
        msg.param5 = (unsigned long long)g_placeParam5;
        msg.mirrored = *(unsigned char*)(world + MIRROR_EFFECTIVE_OFFSET) != 0;
        msg.pickModes = (*(unsigned char*)(world + WORLD_PICK_MODE_A_OFFSET) ? BUILD_PLACE_PICK_MODE_A : 0) |
                        (*(unsigned char*)(world + WORLD_PICK_MODE_B_OFFSET) ? BUILD_PLACE_PICK_MODE_B : 0) |
                        (noAutoConn ? BUILD_PLACE_PICK_NO_AUTOCONN : 0);
        strncpy_s(msg.typeName, typeName, _TRUNCATE);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    if (!ValidateLocalPressInCollisionScope(world, g_placeType, g_placeParam5, msg.cursorX, msg.cursorZ))
        return false;
    if (!ModSync_CheckBuildingTypeAllowed(msg.typeName))
        return true; // swallow click so unshared Workshop building is not placed
    if (!BuildSync_CheckUserBuildingAllowed(msg.typeName))
        return true; // swallow click so local editor userbuildings are not placed in co-op
    if (!SaveSync_CheckBuildingDlcAllowed(msg.typeName))
        return true; // swallow click so unshared DLC building is not placed
    if (!TwoStates_CheckBuildAllowed(msg.x, msg.z, Tr("строительство здания", "building construction")))
        return true; // swallow click so building is not placed on foreign territory
    TerrainHook_LockstepFlush();
    msg.terrainFence = TerrainSync_GetFenceSeq();
    Commands_Submit(LS_CMD_PLACE, &msg, sizeof(msg));
    return true;
}

// Entry of FUN_1402bade0. Runs the original, and if it created buildings,
// sends the placement (see local_builds.h).
void HookedUniversal(__int64 param_1, char* param_2, char param_3, char param_4,
                      unsigned __int64 param_5, unsigned int param_6,
                      char param_7, char param_8)
{
    if (SaveSync_GetState() == SESSION_IDLE && !Determinism_SessionRunning() && !IsDualTestbed()) {
        g_origUniversal(param_1, param_2, param_3, param_4, param_5, param_6, param_7, param_8);
        return;
    }
    // Placements are refused while the save-sync block screen or waiting lobby is up.
    if (SyncBlock_IsActive() || SaveSync_IsWaitingLobbyActive() || (NativeMenu_IsHostOnNextLoad() && SaveSync_GetState() != SESSION_IDLE)) {
        __try {
            if (*(g_exeBase + PLACE_LMB_HELD_RVA) || *(g_exeBase + PLACE_LMB_JUST_PRESSED_RVA)) {
                *(g_exeBase + PLACE_LMB_HELD_RVA) = 0;
                *(g_exeBase + PLACE_LMB_JUST_PRESSED_RVA) = 0;
                SaveSync_NotifyWaitingLobbyActionBlocked();
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        return;
    }
    if (Commands_TakeLocal() && !BuildSync_IsApplyingRemote()) {
        PlacementAsCommand(param_1, param_2, param_3, param_4, param_5, param_6, param_7, param_8);
        return;
    }
    if (Determinism_IsActive()) { // no replay channels (see HookedRoadCommit)
        g_origUniversal(param_1, param_2, param_3, param_4, param_5, param_6, param_7, param_8);
        return;
    }


    char typeName[64];
    SafeReadCStringDirect(param_2, typeName, sizeof(typeName));

    void** vecBeginPtr = (void**)((uintptr_t)g_exeBase + VEC_BUILDINGS_BEGIN_RVA);
    void** vecEndPtr   = (void**)((uintptr_t)g_exeBase + VEC_BUILDINGS_END_RVA);
    void* beginBefore = nullptr;
    void* endBefore = nullptr;
    float cursorX = 0, cursorY = 0, cursorZ = 0, cursorYaw = 0;
    __try {
        beginBefore = *vecBeginPtr;
        endBefore = *vecEndPtr;
        // Placement inputs of this exact call - replayed as-is by the receiver.
        cursorX = *(float*)(param_1 + CURSOR_X_OFFSET);
        cursorY = *(float*)(param_1 + CURSOR_Y_OFFSET);
        cursorZ = *(float*)(param_1 + CURSOR_Z_OFFSET);
        cursorYaw = *(float*)(param_1 + CURSOR_YAW_OFFSET);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }

    g_accessCount = 0;
    int pathsBefore = RoadSync_SegmentCount(param_1, ROAD_SYNC_CATEGORY_PEDESTRIAN);
    // A click frame in a session places with the same "camera-visible" edges
    // the other PC's replay uses (view_list_scope.h); preview frames stay native.
    static bool s_lmbWasDown = false;
    bool lmbDown = false;
    __try {
        lmbDown = *(g_exeBase + PLACE_LMB_HELD_RVA) || *(g_exeBase + PLACE_LMB_JUST_PRESSED_RVA);
        if (lmbDown && !BuildSync_IsApplyingRemote()) {
            if (!CheckLocalClickBuildingAllowed(typeName, cursorX, cursorZ)) {
                *(g_exeBase + PLACE_LMB_HELD_RVA) = 0;
                *(g_exeBase + PLACE_LMB_JUST_PRESSED_RVA) = 0;
                lmbDown = false;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    const bool noAutoConn = InputBlock_IsButtonDownRaw(INPUT_BIND_BUILDING_SLOW_ROTATE);
    const int activeOwner = TwoStates_IsActive() ? TwoStates_LocalState() : 0;
    const bool clickActive = BuildSync_IsConnected() && (lmbDown || s_lmbWasDown);
    bool scoped = clickActive &&
                  ViewListScope_BeginPlacement(cursorX - PLACE_SCOPE_MARGIN, cursorZ - PLACE_SCOPE_MARGIN,
                                               cursorX + PLACE_SCOPE_MARGIN, cursorZ + PLACE_SCOPE_MARGIN,
                                               activeOwner);
    PlacementCollision_BeginScope(clickActive);
    if (clickActive) PlacementCollision_ResetLastHitDiag();
    s_lmbWasDown = lmbDown;
    LocalBuilds_BeginBuildingPlacement();
    __try {
        g_origUniversal(param_1, param_2, param_3, param_4, param_5, param_6, param_7, param_8);
    } __finally {
        LocalBuilds_EndBuildingPlacement();
        PlacementCollision_EndScope(clickActive);
        if (scoped) ViewListScope_End();
    }

    __try {
        void* beginAfter = *vecBeginPtr;
        void* endAfter = *vecEndPtr;
        long long countBefore = BuildingCount(beginBefore, endBefore);
        long long countAfter = BuildingCount(beginAfter, endAfter);
        if (countBefore < 0 || countAfter <= countBefore) return; // preview frame or refused

        long long countDelta = countAfter - countBefore;

        // The main object is the one created on the cursor; helper objects
        // of a multi-push sit elsewhere.
        void** vec = (void**)beginAfter;
        void* mainObj = nullptr;
        float bestD2 = 0.0f;
        for (long long i = countBefore; i < countAfter; i++) {
            void* obj = vec[i];
            if (!obj) continue;
            float dx = *(float*)((char*)obj + OBJ_POS_OFFSET) - cursorX;
            float dz = *(float*)((char*)obj + OBJ_POS_OFFSET + 8) - cursorZ;
            float d2 = dx * dx + dz * dz;
            if (!mainObj || d2 < bestD2) { mainObj = obj; bestD2 = d2; }
        }
        if (!mainObj) return;

        BuildSyncMsg msg = {};
        msg.x = *(float*)((char*)mainObj + OBJ_POS_OFFSET);
        msg.y = *(float*)((char*)mainObj + OBJ_POS_OFFSET + 4);
        msg.z = *(float*)((char*)mainObj + OBJ_POS_OFFSET + 8);
        msg.rotSin = *(float*)((char*)mainObj + OBJ_ROT_SIN_OFFSET);
        msg.rotCos = *(float*)((char*)mainObj + OBJ_ROT_COS_OFFSET);
        msg.cursorX = cursorX;
        msg.cursorY = cursorY;
        msg.cursorZ = cursorZ;
        msg.cursorRot = cursorYaw;
        msg.param5 = (unsigned long long)param_5;
        msg.mirrored = *(unsigned char*)(param_1 + MIRROR_EFFECTIVE_OFFSET) != 0;
        msg.pickModes = (*(unsigned char*)(param_1 + WORLD_PICK_MODE_A_OFFSET) ? BUILD_PLACE_PICK_MODE_A : 0) |
                        (*(unsigned char*)(param_1 + WORLD_PICK_MODE_B_OFFSET) ? BUILD_PLACE_PICK_MODE_B : 0) |
                        (noAutoConn ? BUILD_PLACE_PICK_NO_AUTOCONN : 0);
        strncpy_s(msg.typeName, LooksLikeValidType(typeName) ? typeName : "<unknown>", _TRUNCATE);

        Logf("republicmp  BUILD: placed type=[%s] objects=%lld pos=(%.2f,%.2f,%.2f) rotDeg=%.2f mirrored=%d noAutoConn=%d cursor=(%.2f,%.2f,%.2f) footpath segments %+d",
             msg.typeName, countDelta, msg.x, msg.y, msg.z,
             atan2(msg.rotSin, msg.rotCos) * 180.0 / 3.14159265358979323846,
             msg.mirrored, noAutoConn ? 1 : 0, cursorX, cursorY, cursorZ,
             RoadSync_SegmentCount(param_1, ROAD_SYNC_CATEGORY_PEDESTRIAN) - pathsBefore);

        BuildSync_SendPlacement(msg);

        // Its own access roads, right behind it on the same connection.
        for (int k = 0; k < g_accessCount; k++) {
            const RoadSyncSegment& seg = g_accessRoads[k];
            Logf("republicmp  BUILD:   access road %s points=%d start=(%.2f,%.2f,%.2f) end=(%.2f,%.2f,%.2f)",
                 RoadSync_GetCategoryInfo(seg.category)->name, seg.pointCount,
                 seg.startNode[0], seg.startNode[1], seg.startNode[2],
                 seg.endNode[0], seg.endNode[1], seg.endNode[2]);
            BuildSync_SendAccessRoad(seg);
        }
        g_accessCount = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Logf("republicmp  BUILD: <exception reading the new building>");
    }
}
