// SPDX-License-Identifier: GPL-3.0-only
// Road sync: network replication of every drag-built infrastructure tool
// (roads, pipes, rails, footpaths, fences, power lines, conveyors, ...).
//
// How the game builds these
// -------------------------
// Every drag tool is a per-frame wrapper (FUN_1403d00f0 for roads and one
// sibling per tool, dispatched by FUN_14030d1a0 on the active tool name) that
// drives three shared engine primitives on the tool's own "manager" object,
// found at a fixed offset off the placement god-object (thisPtr):
//   FUN_1404fc040  drag start  - picks/creates the start node (manager+0x428)
//   FUN_1404fcaf0  drag tick   - routes to the cursor, fills the route buffer
//   FUN_140518a80  commit      - turns the route into a real segment
//
// A finished segment is: start node -> interior points -> end node. The
// route buffer (manager+0x410/+0x418, 24-byte records: xyz + 3 engine floats)
// holds ONLY the interior points; the ends are the node objects
// manager+0x428 / manager+0x430 (or an existing node the end snapped to,
// manager+0x740 when manager+0x749 == 1).
//
// Sending side
// ------------
// world_sync/networks/local_builds.cpp hooks FUN_140518a80's entry and, for a tool manager,
// copies the interior records, both node positions and any building
// connection port at either end (RoadSyncSegment). Commits that happen inside
// a building placement (a building laying its own access road) are skipped -
// the building replay recreates them on the other side.
//
// Receiving side
// --------------
// The segment is replayed through the same primitives: the tool wrapper
// starts a drag on the start node, fc040 is re-run in fuzzy (+-1m) mode so the
// start attaches to the existing node there, fcaf0 is called ONCE with the
// cursor on the end node and the sender's interior records as its param_8
// (bulk route - the engine skips its own routing), and the wrapper releases,
// which commits. The result is bit-identical to the sender's segment.
//
// Upgrades (re-typing an existing segment, e.g. gravel -> panels) take a
// different commit branch (manager+0x390 != 0) and travel as
// RoadSyncUpgradeMsg; see ApplyUpgrade in road_sync.cpp.
//
// Transport: one dedicated TCP connection (ROAD_SYNC_PORT). Every payload is
// preceded by an int32 tag (ROAD_SYNC_WIRE_*). Segments/upgrades are queued
// while disconnected and sent in capture order once a connection is up; each
// one is acknowledged with the receiving engine's verdict.
//
// Both machines must run the same build - the message layout is not versioned.
#pragma once

#include "tesmio_plugin.h"
#include "../../core/host_config.h"
#include "../buildings/build_mode.h"
#include <stddef.h> // offsetof

#define ROAD_SYNC_PORT 5558
#define ROAD_SYNC_TEST_HOST_IP REPUBLICMP_HOST_IP

// Upper bound on interior points per segment (the longest real drags seen
// were ~125 points; 742 was seen on a long road).
#define ROAD_SYNC_MAX_POINTS 2048

// Tool categories. The value travels on the wire, so the order must match on
// both machines. Manager offsets / wrappers: see g_categories in road_sync.cpp.
enum RoadSyncCategory {
    ROAD_SYNC_CATEGORY_ROAD = 0,         // road_*, bridges, tunnels, one-way
    ROAD_SYNC_CATEGORY_PIPE = 1,         // pipe_underground, pipe_steam
    ROAD_SYNC_CATEGORY_WATERPIPE = 2,    // waterpipe_*, sewage
    ROAD_SYNC_CATEGORY_HEATPIPE = 3,     // heating_pipe
    ROAD_SYNC_CATEGORY_RAIL = 4,         // rail_*
    ROAD_SYNC_CATEGORY_PEDESTRIAN = 5,   // pedestrianway_*, pedestrian_tunel
    ROAD_SYNC_CATEGORY_FENCE = 6,        // fence_*
    ROAD_SYNC_CATEGORY_POWER_HIGH = 7,   // eletric_high*, eletric_uhigh*
    ROAD_SYNC_CATEGORY_POWER_LOW = 8,    // eletric_low*, eletric_ulow*
    ROAD_SYNC_CATEGORY_CONVEYOR = 9,     // conveyor
    ROAD_SYNC_CATEGORY_CABLEWAY = 10,    // create_cableway
    ROAD_SYNC_CATEGORY_AIRROAD = 11,     // create_airroad*
    ROAD_SYNC_CATEGORY_FACTORYCONN = 12, // factoryconnection (+ direction, see RoadSyncDirectionMsg)
    ROAD_SYNC_CATEGORY_SECOND_ROAD = 13, // second_road_* (decoration paths and pavements, by SoylentGreed)
    ROAD_SYNC_CATEGORY_COUNT
};

struct RoadSyncCategoryInfo {
    const char* name;
    int managerOffset; // *(thisPtr + managerOffset) = the tool's manager object
    bool enabled;      // disabled categories are neither captured nor applied
};

// nullptr for an out-of-range category.
const RoadSyncCategoryInfo* RoadSync_GetCategoryInfo(int category);
unsigned int RoadSync_GetCategoryWrapperRvaForTest(int category);

// Category whose manager object is `manager`, or -1 (also for disabled ones).
int RoadSync_CategoryForManager(__int64 thisPtr, __int64 manager);

// Number of segments in a category's network, or -1 if unreadable
// (diagnostics: which networks a building placement adds to).
int RoadSync_SegmentCount(__int64 thisPtr, int category);

// One route record exactly as the engine stores it in manager+0x410
// (24 bytes). `extra` is engine-internal per-point data (orientation and
// running length); it is transmitted verbatim, never interpreted.
struct RoadSyncPoint {
    float pos[3];
    float extra[3];
};

// A building connection port at one end of a segment. Pipes, conveyors and
// power lines can end on a building instead of a node; the engine reads that
// from the "hovered port" globals DAT_1409e45b0 (building) / DAT_1409e45b8
// (port index). Buildings are identified by position (obj+0x350); the port
// index is per building type and therefore identical on both machines.
struct RoadSyncBuildingPort {
    int valid;       // 0 = this end is not on a building port
    int portIndex;
    float bldPos[3];
};

// Where a footpath end joins a road (the footpath tool's hover state, see
// RoadSync_ReadFootpathLinks): a road edge it splits at one of its points,
// and/or a road node it meets. The commit links the two networks' nodes
// there - the pedestrian crossing. Edges and nodes are identified by
// position (an edge by its end nodes and point count).
struct RoadSyncRoadLink {
    int hasEdge;
    int pointIndex;     // the edge's point the road is split at
    float edgeA[3];     // the edge's node 0
    float edgeB[3];     // the edge's node 1
    int edgePoints;     // the edge's point count
    int hasNode;
    float node[3];
};

// High bits of RoadSyncSegment::snapFlags carry sender's local pick/snap modes
// (WORLD+0xF6A0 F4 near snap, WORLD+0xF738 F1 grid snap) for deterministic replay.
#define ROAD_SYNC_SNAP_PICK_A   0x10u
#define ROAD_SYNC_SNAP_PICK_B   0x20u
#define ROAD_SYNC_SNAP_HAS_PICK 0x40u

// Everything needed to rebuild one committed segment.
struct RoadSyncSegment {
    int category;       // RoadSyncCategory
    int typeId;         // manager+0x528
    int variant;        // manager+0x52c
    float curveValue;   // manager+0x48, the tool's curve setting
    float startNode[3]; // start node position
    float endNode[3];   // end node position
    RoadSyncBuildingPort startPort;
    RoadSyncBuildingPort endPort;
    RoadSyncRoadLink startLink; // footpaths only
    RoadSyncRoadLink endLink;
    RoadSyncRoadLink startOwnLink; // own-network hovered edge/node at start (rail switches, mid-segment T-junctions)
    RoadSyncRoadLink endOwnLink;   // own-network hovered edge/node at end
    unsigned char snapModeStart;     // manager+0x74A
    unsigned char snapModeEnd;       // manager+0x74B
    unsigned char needsTerrainLevel; // manager+0x312: auto-level terrain along road/footpath in 0x518A80
    unsigned char snapFlags;         // bit 0: +0x748, bit 1: +0x749, bit 2: +0x5CB, bit 3: +0x5CC, bits 4..6: ROAD_SYNC_SNAP_PICK_*
    float snapOffsetStart[3];        // manager+0x74C..0x754
    float snapOffsetEnd[3];          // manager+0x758..0x760
    int pointCount;     // interior points, 0..ROAD_SYNC_MAX_POINTS (power-line spans can have 0-1)
    RoadSyncPoint points[ROAD_SYNC_MAX_POINTS];
};

// Wire message for a segment. Only the first pointCount points are meaningful.
struct RoadSyncMsg {
    int seq; // sender-assigned, echoed by the ack
    int terrainFence; // TerrainSync_GetFenceSeq() at send - applied only after that terrain batch
    BuildMode mode;   // sender's rubles/dollars/realistic choice (build_mode.h), replayed with it
    RoadSyncSegment seg;
};

// Wire form of a segment (also inside RoadSyncMsg and after an access-road
// BuildSyncMsg): everything up to `points`, then only the pointCount points
// actually used - points[] is the last member of both structs. A 5-point
// path is ~200 bytes instead of the whole 2048-point array (~48 KB). The
// receiver reads the header, checks pointCount, then reads exactly that
// many points; a bad pointCount means the stream is out of step and the
// connection is dropped.
#define ROAD_SYNC_SEGMENT_HEADER_BYTES offsetof(RoadSyncSegment, points)
#define ROAD_SYNC_MSG_HEADER_BYTES (offsetof(RoadSyncMsg, seg) + ROAD_SYNC_SEGMENT_HEADER_BYTES)

inline bool RoadSync_PointCountValid(int pointCount)
{
    return pointCount >= 0 && pointCount <= ROAD_SYNC_MAX_POINTS;
}

inline size_t RoadSync_PointBytes(int pointCount)
{
    return RoadSync_PointCountValid(pointCount) ? (size_t)pointCount * sizeof(RoadSyncPoint) : 0;
}

// Upgrade of existing segments (FUN_140518a80's manager+0x390 branch). A
// single-segment drag re-types segment +0x380 over the point range
// (+0x388, +0x38c); a pathfound multi-segment drag re-types whole segments.
// Each piece identifies its segment by node positions.
#define ROAD_SYNC_MAX_UPGRADE_PIECES 128
#define ROAD_SYNC_MAX_DEMOLISH_PIECES 64
struct RoadSyncUpgradePiece {
    float segStart[3];  // segment's start node position
    float segEnd[3];    // segment's end node position
    int segPointCount;  // interior point count (identity check)
    int rangeStart;     // -1 = from the start node
    int rangeEnd;       // == segPointCount = to the end node
    int oldType;        // manager+0x394
    int oldVariant;     // manager+0x398
    int flag39c;        // manager+0x39c, one-way direction (0 = none)
};
struct RoadSyncUpgradeMsg {
    int seq;
    int terrainFence; // as RoadSyncMsg::terrainFence
    BuildMode mode;   // as RoadSyncMsg::mode
    int category;
    int newType;    // manager+0x528
    int newVariant; // manager+0x52c
    int flag5c4;    // manager+0x5c4
    int pieceCount;
    RoadSyncUpgradePiece pieces[ROAD_SYNC_MAX_UPGRADE_PIECES];
};

// Demolition with the terrain_demolish tool. The tool, every frame, calls
// fcaf0(manager, &cursor, 0x65, 0, 0...) - the engine finds the piece of
// path under the cursor and arms the commit (manager+0x390) - and, while the
// button is held, commits with FUN_140518a80(manager, 0, 0, 0). The receiver
// repeats that with the sender's cursor, so its own engine finds the segment
// and arms the commit. The piece the sender's engine cut (manager+0x388 ..
// +0x38c on segment +0x380) also travels, as the positions of its two ends;
// if the receiver's engine picked a different range, it is replaced with the
// sender's before the commit (route buffer and end nodes included, as the
// upgrade replay does).
//
// Commits on a hovered node (the cursor on a road end, e.g. right after a cut
// or while the button is held) leave no readable range; for those the sender
// compares the segments before and after the commit and sends each removed
// piece as its own message (cursor inside the piece, range = its ends). The
// receiver arms short pieces, which its cursor pick skips, through the node
// of the piece, as the tool does.
struct RoadSyncDemolishMsg {
    int seq;
    int terrainFence;
    int category;
    int demolishType;
    BuildMode mode;
    float cursor[3];  // thisPtr+0xf6c at the sender's commit
    int hasRange;     // 0 = only the cursor is known
    float rangeA[3];  // start of the cut piece (point rs, or node 0 when rs = -1)
    float rangeB[3];  // end of the cut piece (point re, or node 1 when re = count)
    // Multi-segment demolish (manager+0x3d0 set): whole segments, each
    // demolished on its own at the receiver.
    int pieceCount;
    RoadSyncUpgradePiece pieces[ROAD_SYNC_MAX_DEMOLISH_PIECES];
};

// Acknowledgement for a segment or upgrade. success = the receiving engine
// accepted it (+0x315 valid and no error category) or it already existed.
struct RoadSyncAckMsg {
    int seq;
    int category;
    int success;
    int attempts;
};

// Direction of a factory connection. The factoryconnection_oneway tool
// (FUN_1403d6e70 with mode 0x32) commits nothing: a click on an existing
// connection cycles segment+0x1bc (0 = both ways, 1 / 2 = one way, relative
// to the segment's node 0 / node 1) and refreshes the buildings at both ends
// (FUN_140191950). The sender scans its connections for changed directions;
// the receiver finds its segment like an upgrade piece, writes the direction
// (mirrored if its segment runs the other way) and runs the same refresh.
// Sent on this connection, so it never overtakes the segment it belongs to.
struct RoadSyncDirectionMsg {
    int seq;
    int category;
    RoadSyncUpgradePiece piece; // segStart / segEnd / segPointCount only
    int direction;              // segment+0x1bc
};

// "Start planned construction" (#20): drawn without starting, a road or rail
// is a plan (edge +0x140 = 1) on both PCs; the construction menu, the
// construction window and the network tool panel turn the plans into sites
// with FUN_1405258e0(network, dollars, rubles, count, group) - every planned
// edge of the network (count > 0: only among its last `count` edges; group
// >= 0: only edges of that group, +0x124) - or FUN_140525c30, the same over
// every group but `group`. That call travels as it is and the receiver makes
// it on its own network: the same plans become sites there.
struct RoadSyncPlanStartMsg {
    int seq;
    int terrainFence;
    int category;
    int exceptGroup; // 1 = FUN_140525c30, 2 = cancel all planned segments (0x39F497)
    int dollars;
    int rubles;
    int count;
    int group;
    int started;     // plans the call started on the sender (for the log)
    BuildMode mode;  // sender's build mode: each new site takes it (FUN_1402d9d40), replayed with it
};

// The group construction tools (group_build_rub = 0, group_build_usd = 1,
// group_build_co = 2, group_suspend_const = 3): FUN_14021c110(world, mode),
// called every frame one of them is selected. The first frame with the button
// up (exe+0xa54e90) and a drag marked (world+0x14033) commits: the box
// (world+0x13f5c..+0x13f70) turned by the camera yaw (exe+0x9e9d20) picks the
// planned pieces of every network (full edge lists) and the buildings, and
// starts (or suspends) their construction - no FUN_1405258e0 involved. That
// frame's box, cursor, yaw and build mode travel; the receiver writes them,
// makes the same call and puts its own back.
// (by SoylentGreed: the commit frame and the state it reads)
struct RoadSyncGroupToolMsg {
    int seq;
    int terrainFence;
    int category;    // ROAD_SYNC_GROUP_TOOL_CATEGORY (for the ack log)
    int mode;        // 0..3 = 0x21C110, 10 = Ctrl-rect demolish (0x213870), 11 = Ctrl-rect upgrade (0x214530), 12 = Shift+Click cancel plan (0x214220)
    float box[6];    // world+0x13f5c: the moving corner, then the press point (or ray dir + cam eye for mode 12)
    float cursor[3]; // world+0xf6c
    float yaw;       // exe+0x9e9d20
    BuildMode buildMode;
    int started;     // planned pieces the call started on the sender (for the log)
    int managerTypes[ROAD_SYNC_CATEGORY_COUNT];
    int managerVariants[ROAD_SYNC_CATEGORY_COUNT];
    char toolName[48];
};

#define ROAD_SYNC_GROUP_TOOL_CATEGORY (-2)

// int32 tag sent before every payload on the connection.
#define ROAD_SYNC_WIRE_SEGMENT 1 // RoadSyncMsg
#define ROAD_SYNC_WIRE_ACK 2     // RoadSyncAckMsg
#define ROAD_SYNC_WIRE_UPGRADE 3 // RoadSyncUpgradeMsg
#define ROAD_SYNC_WIRE_DEMOLISH 4 // RoadSyncDemolishMsg
#define ROAD_SYNC_WIRE_DIRECTION 5 // RoadSyncDirectionMsg
#define ROAD_SYNC_WIRE_PLAN_START 6 // RoadSyncPlanStartMsg
#define ROAD_SYNC_WIRE_GROUP_TOOL 7 // RoadSyncGroupToolMsg

// Longest a received item waits for its terrain fence before it is applied
// anyway (lost/reset terrain stream).
#define ROAD_SYNC_FENCE_TIMEOUT_MS 3000

// Receiving side retries a segment only when the apply itself threw.
#define ROAD_SYNC_MAX_APPLY_ATTEMPTS 3

void RoadSync_Bind(const TsmHost* host);

// Sends (or queues while disconnected) a locally committed segment / upgrade.
// Game thread only. Returns the assigned seq, 0 if queued, -1 if refused.
int RoadSync_SendSegment(const RoadSyncSegment& seg);
int RoadSync_SendUpgrade(const RoadSyncUpgradeMsg& msg);
int RoadSync_SendDemolish(int category, const float cursor[3], const float* rangeA, const float* rangeB,
                          const RoadSyncUpgradePiece* pieces = nullptr, int pieceCount = 0);

// True if this exact segment (same end nodes and middle point) exists here.
bool RoadSync_SegmentExists(const RoadSyncSegment& seg);

// Footpath commit (inside the commit hook, before the original runs): reads
// where its ends join roads - the start from the footpath manager
// (+0x360 edge, +0x368 point, +0x370 node), the end from the hover globals
// (0x9E4590 / 0x9E4598 / 0x9E45A0). Clears both links for other networks.
void RoadSync_ReadFootpathLinks(__int64 manager, int category, RoadSyncSegment& seg);

// Clears the hover globals the local mouse leaves (the node, edge and road
// under the cursor, the hovered building port): the road planner reads them
// when it lays a path, a building's access road included. Not restored - the
// game recomputes them on the next frame.
void RoadSync_ClearHover();

// Multi-manager drag state guard used around building placement replay so
// auto-connected roads/footpaths cannot leave live committed nodes in
// manager+0x428/+0x430 (nor clobber an active local drag on another tool).
struct RoadSyncManagerDragState {
    unsigned char dragActive;
    bool managerHadDrag;
    bool endNodeRejected;
    bool saveFaulted;
    bool hasCurve;
    bool hasPreviewState;
    unsigned char previewValid;      // manager + 0x530 (NET_MGR_PREVIEW_VALID_OFFSET)
    bool startNodeWasInNet;
    bool field740WasInNet;
    bool edge340WasInMgr;
    bool node348WasInMgr;
    bool seg360WasInRoad;
    bool node370WasInRoad;
    float curveValue;                // manager + 0x48 (NET_MGR_CURVE_OFFSET)
    float curveAux;                  // manager + 0x4C (NET_MGR_CURVE_AUX_OFFSET)
    float previewAccum;              // manager + 0x324 (NET_MGR_PREVIEW_ACCUM_OFFSET)
    void* previewA;                  // manager + 0x5F8
    void* previewB;                  // manager + 0x600
    __int64 startNode;               // manager + 0x428
    __int64 endNode;                 // manager + 0x430
    __int64 field740;                // manager + 0x740
    unsigned char startAttached;     // manager + 0x748
    unsigned char endAttached;       // manager + 0x749
    unsigned char snapModeStart;     // manager + 0x74A
    unsigned char snapModeEnd;       // manager + 0x74B
    unsigned char snapFlag5CB;       // manager + 0x5CB
    unsigned char snapFlag5CC;       // manager + 0x5CC
    unsigned char needsTerrainLevel; // manager + 0x312
    unsigned char startDir[24];      // manager + 0x328..0x33F
    float snapOffsetStart[3];        // manager + 0x74C..0x757
    float snapOffsetEnd[3];          // manager + 0x758..0x763
    long long portBldStart;          // manager + 0x340
    long long portIdxStart;          // manager + 0x348
    long long portBldEnd;            // manager + 0x350
    int portIdxEnd;                  // manager + 0x358
    long long ownSegStart;           // manager + 0x360
    int ownPtStart;                  // manager + 0x368
    long long ownNodeStart;          // manager + 0x370
    RoadSyncPoint* routePts;         // heap snapshot of manager + 0x410
    int routeCount;
};

struct RoadSyncAllDragGuard {
    bool active;
    __int64 thisPtr;
    unsigned char dragActive;        // thisPtr + TOOL_DRAG_ACTIVE_OFFSET
    float continuingY;               // thisPtr + CONTINUING_Y_OFFSET_OFFSET (0xFC0)
    unsigned char dragScratch[24];   // thisPtr + WORLD_DRAG_START_POS_OFFSET (0xD350)
    bool hasSecondRailCurve;
    bool hasSecondRailPreviewState;
    unsigned char secondRailPreviewValid; // *(thisPtr + 0xF9B0) + 0x530
    float secondRailCurve;           // *(thisPtr + 0xF9B0) + 0x48
    float secondRailCurveAux;        // *(thisPtr + 0xF9B0) + 0x4C
    float secondRailPreviewAccum;    // *(thisPtr + 0xF9B0) + 0x324
    RoadSyncManagerDragState managers[ROAD_SYNC_CATEGORY_COUNT];
};

void RoadSync_SaveAllManagersDragState(RoadSyncAllDragGuard* out);
void RoadSync_RestoreAllManagersDragState(RoadSyncAllDragGuard* saved);

// Hooks FUN_1405258e0 / FUN_140525c30 (see RoadSyncPlanStartMsg). Call once
// from TsmPluginStart.
bool RoadSync_InstallPlanStartHooks();

// Hooks FUN_14021c110 (see RoadSyncGroupToolMsg). Call once from
// TsmPluginStart.
bool RoadSync_InstallGroupToolHook();
void RoadSync_CtrlRectUpgradeTool(__int64 world);
void RoadSync_CtrlRectDemolishTool(__int64 world);
void RoadSync_ShiftCancelTool(__int64 world);

// Builds a path that a building laid as its own access road (sent on the
// build_sync connection right after the building). Returns true if the
// engine accepted it or an identical one already exists. Game thread only.
bool RoadSync_ApplySegmentForBuild(const RoadSyncSegment& seg);

// Per-frame (game thread, Present hook): logs incoming acks and applies
// received segments/upgrades once the world is loaded and the local player
// is not in the middle of a drag.
void RoadSync_Tick();

// Connection control (UI / save-sync flow).
void RoadSync_StartHost();
void RoadSync_StartClient(const char* hostIp = nullptr); // nullptr = keep last IP
void RoadSync_Reset();

bool RoadSync_IsConnected();
bool RoadSync_IsConnecting();
bool RoadSync_IsHostRole();
const char* RoadSync_GetTargetIp();

// True while this module is replaying a remote segment/upgrade, so the
// commit hook does not echo it back.
bool RoadSync_IsApplyingSegment();

// Lockstep commands (lockstep/commands): the replays above, made on every PC
// at a tick boundary, the PC that drew it included. One try each - a retry
// on a later frame would land at another point of the simulation. Main
// thread. True when the engine made it.
bool RoadSync_ApplyCommandSegment(const RoadSyncMsg& msg);
// Clears a category manager's finished drag/preview state right after a local
// commit is intercepted as a lockstep command, so Late and subsequent frames
// before the command echoes back do not read stale preview state.
void RoadSync_ClearCategoryPreview(int category);
// Ends a drag the local player has under way (every tool manager's preview
// cleared, the drag flag down) before a command uses the tools.
void RoadSync_CancelLocalDrag();
// Empties per-camera network spatial shortlists (+0xB00..+0xB08) across all network managers.
int RoadSync_EmptyAllShortlists(__int64 worldPtr);
// Start planned construction (the interface's buttons) and the group tools'
// commit frame become commands while commands are captured; made through the
// replays above.
bool RoadSync_ApplyCommandPlanStart(const RoadSyncPlanStartMsg& msg);
bool RoadSync_ApplyCommandGroupTool(const RoadSyncGroupToolMsg& msg);
// Factory connection directions (factoryconnection_oneway cycles one inline
// in the Late body): Baseline records them, Detect puts a changed one back
// and hands it over as a command; ApplyCommandDirection makes it.
void RoadSync_LockstepDirectionsBaseline();
void RoadSync_LockstepDirectionsDetect();
bool RoadSync_ApplyCommandDirection(const RoadSyncDirectionMsg& msg);
bool RoadSync_ApplyCommandUpgrade(const RoadSyncUpgradeMsg& msg);
bool RoadSync_ApplyCommandDemolish(const RoadSyncDemolishMsg& msg);

// Lockstep: a bulldozer commit whose piece the hook cannot read (the cursor
// on a cut's end: the game removes through the hovered node or edge). The
// hovered node and edge travel as positions in the commit's network; every PC
// sets them, runs the tool's update at the cursor and commits what it picks.
struct RoadSyncDemolishHover {
    int nodeKind;    // 0 none, 1 = exe+9e4560, 2 = exe+9e45e0
    float node[3];
    int edgeKind;    // 0 none, 1 = exe+9e4558, 2 = exe+9e45d8
    float edgeA[3];  // the edge's node 0 and node 1
    float edgeB[3];
    int edgePoints;
};
struct LsDemolishHoverMsg {
    RoadSyncDemolishMsg m; // the cursor; no range, no pieces
    RoadSyncDemolishHover hover;
};
// The hovered node / edge as they are now, when they belong to this network.
bool RoadSync_ReadDemolishHover(__int64 manager, RoadSyncDemolishHover* out);
bool RoadSync_ApplyCommandDemolishHover(const LsDemolishHoverMsg& msg);
bool RoadSync_TestArmHoverNodeDemolish(__int64 manager, __int64 hoverNode);
bool RoadSync_TestTryArmHoverNodeMismatch(__int64 manager, __int64 wrongArmedNode,
                                          __int64 resolvedHoverNode);
bool RoadSync_TestWriteHoverSlot2(__int64 node);
bool RoadSync_TestShortPedDemolishOccupantMask(bool simulateSegmentDeleted);
bool RoadSync_TestDidDemolishCommitRemove();
enum RoadLinkMatchMode {
    ROAD_LINK_MATCH_NONE = 0,
    ROAD_LINK_MATCH_EXACT = 1,
    ROAD_LINK_MATCH_REVERSED = 2,
    ROAD_LINK_MATCH_GEOMETRIC = 3
};

int RoadSync_GetPlannedSegmentOwner(__int64 seg);
void RoadSync_RegisterPlannedSegmentOwner(__int64 seg, int owner);
void RoadSync_BeginPlacementPlannedOwnerScope(int owner);
int RoadSync_EndPlacementPlannedOwnerScope(int owner);
void RoadSync_SetPlannedSegmentOwnerForTest(__int64 seg, int owner);
bool RoadSync_ReadSegOwnerCoordsForTest(__int64 seg, float* outX, float* outZ);
void RoadSync_ClearPlannedSegments();
__int64 RoadSync_FindNetworkLinkEdgeForTest(__int64 network, const RoadSyncRoadLink& l, const float* joinPos,
                                            bool requireInteriorPoint, int* outPointIndex, int* outMatchMode);
bool RoadSync_SetRoadHoverForTest(const RoadSyncRoadLink& l, const float* joinPos);
bool RoadSync_InPointerListForTest(__int64 list, __int64 p);

// Smoke testbed helpers: find an existing or newly built segment without touching hover globals.
bool RoadSync_FindSmokeSampleSegment(int category, int stateOwner, bool inBorderZone,
                                     RoadSyncRoadLink* outLink, float outMidPos[3],
                                     float outPerpDir[3], int* outTypeId, int* outVariant);
bool RoadSync_FindSmokeSegmentNearPos(int category, const float nearPos[3], float maxDistXZ,
                                      RoadSyncRoadLink* outLink, int* outTypeId, int* outVariant);

// Pure-POD snapshot/check helpers for live concurrent pedestrian drag E2E verification.
struct SmokePedCommittedNodeSnap {
    __int64 nodePtr;
    float pos[3];
};

struct SmokePedDragSnapshot {
    bool valid;
    __int64 startNode;
    __int64 endNode;
    int committedNodeCount;
    SmokePedCommittedNodeSnap* committedNodes;
};

struct SmokePedDragCheck {
    bool valid;
    __int64 startNode;
    __int64 endNode;
    bool endNodeInNetNodes;
    bool nodesPreserved;
    unsigned char dragActiveBeforeCancel;
    unsigned char dragActiveAfterCancel;
    int committedCountBefore;
    int committedCountAfter;
    float maxCommittedNodeDelta;
};

void RoadSync_FreeSmokePedDragSnapshot(SmokePedDragSnapshot* snap);
bool RoadSync_SetupSmokePedestrianDrag(const float startPos[3], const float endPos[3], SmokePedDragSnapshot* out);
bool RoadSync_VerifyAndCancelSmokePedestrianDrag(SmokePedDragSnapshot* snap, SmokePedDragCheck* out);

// Formats the applied-count tail for plan-start / group-tool log messages without false (DIFFERENT) in Lockstep.
void RoadSync_FormatStartedSummary(const char* noun, bool ok, int started, int senderStarted,
                                   bool fromLockstep, char* outBuf, size_t outCap);

// Bug #1/#3 pure & boundary helpers exposed for unit tests.
void RoadSync_SetDragNodeAllocatorForTest(__int64 (*allocFn)());
bool RoadSync_ResetManagerDragStateForTest(__int64 manager);
bool RoadSync_ManagerHasLiveDragFieldsForTest(__int64 manager);
bool RoadSync_ResolveUpgradeTargetForTest(int pieceOldType, int pieceOldVariant,
                                          int msgNewType, int msgNewVariant,
                                          int segType, int segVariant, int dirFlag,
                                          int* outType394, int* outVar398);

// 0x238E80 rail block lifetime & networks desync fixes exposed for unit tests.
struct RoadSyncRailBlockStats {
    long unregisterAllCalls;
    long dtorScrubs;
    long invalidBlockSkips;
    long scrubbedVehRefs;
};
bool RoadSync_ValidateRailBlockForTest(__int64 blk);
bool RoadSync_UnregisterAllRailBlockSafeForTest(__int64 blk, const __int64* worldVehs, size_t worldVehCount,
                                               void (*unregisterVehCb)(__int64, __int64));
bool RoadSync_ScrubRailBlockFromVehiclesForTest(__int64 blk, const __int64* worldVehs, size_t worldVehCount);
RoadSyncRailBlockStats RoadSync_GetRailBlockStatsForTest();
void RoadSync_ResetRailBlockStatsForTest();
int RoadSync_IndexOnSegmentForTest(__int64 seg, const float pos[3]);
__int64 RoadSync_FindSegmentWithRangeForTest(__int64 manager, const float a[3], const float b[3]);
bool RoadSync_ShouldCommitDemolishForTest(bool hasRange, bool adopted, bool hoverNodeDirect);
bool RoadSync_AdoptSenderRangeForTest(__int64 manager, const RoadSyncDemolishMsg& m,
                                      int* outEngineRs, int* outEngineRe, int* outRs, int* outRe);
bool RoadSync_ShouldForceHoverNodeDemolishForTest(bool hasRange, int hoverNodeKind, int hoverEdgeKind, __int64 resolvedNode);

// Smoke testbed helpers: factory direction read/submit & group tool submit.
bool RoadSync_ReadSmokeSegmentDirection(int category, const RoadSyncRoadLink& link, int* outDir);
bool RoadSync_SubmitSmokeFactoryDirection(const RoadSyncRoadLink& link, int newDir);
bool RoadSync_IsCommandDirectionAllowedForOwner(const RoadSyncDirectionMsg& msg, int cmdOwner);
bool RoadSync_SubmitSmokeGroupTool(const float minPt[3], const float maxPt[3], int mode, const BuildMode& buildMode);

// Group B1b & RC-5 behavioral test helpers.
bool RoadSync_TestNormalizeFootpathManagerForAutoConn(__int64 manager,
                                                      float* outDuringAccum324,
                                                      unsigned char* outDuringValid530);
void RoadSync_TestFinalizeReplayEndNodeAfterFcaf0(__int64 manager,
                                                  const RoadSyncSegment& seg,
                                                  __int64 endHoverNode);
