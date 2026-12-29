// SPDX-License-Identifier: GPL-3.0-only
// See route_tools.h. The capture and the replay follow SoylentGreed's stop
// and copy line tool routes (RepublicLAN, read against the disassembly of
// 1.1.1.9).
#include "route_tools.h"
#include "commands.h"
#include "world_refs.h"
#include "../core/diag_log.h"
#include "../core/safe_mem.h"
#include "../core/engine_rva.h"
#include "../session/two_states.h"
#include "../ui/lang.h"
#include "../world_sync/buildings/build_mode.h"
#include "../world_sync/networks/road_sync.h"
#include <math.h>
#include <string.h>

#define WORLD_RVA 0xA1EF20
#define TARGET_OFFSET 0xD338      // the tool's object: a vehicle or a line
#define WINDOW_OFFSET 0xD340      // the tool's window
#define SELECTED_OFFSET 0xD4C8    // the selected tool
#define MENU_OFFSETS { 0xFEC, 0xFEE, 0xFF3 }
#define WINDOW_INDEX 0x264        // the window's stop index
#define WINDOW_KIND 0x248         // 1: a vehicle window
#define WINDOW_VEHICLE 0x240
#define LINE_WINDOWS_RVA 0xA2BA80 // the line windows (a vector of window pointers)
#define LINE_WINDOW_COPY 0x270    // a line window's working copy
#define LINES_OFFSET 0x128B8      // the lines manager: +0 and +18 line vectors
#define PRESS_RVA 0xA9EF51        // the left press, as the tools read it
#define DOWN_RVA 0xA9EF50         // the left button held, as the tools read it
#define RPRESS_RVA 0xA9ED5F       // the right press, as the tools read it
#define CTRL_RVA 0xA9EC6D         // the left Ctrl key
#define CURSOR_POS_OFFSET 0xF9C   // world cursor (x, y, z)
#define SECOND_ROAD_TOOL_RVA 0x3EE750
#define SECOND_ROAD_MGR_OFFSET 0xF848
#define SECOND_ROAD_SQ_DRAG_ACTIVE_OFFSET 0xD34C
#define SECOND_ROAD_SQ_PREVIEW_BEGIN 0xF6A8
#define SECOND_ROAD_SQ_PREVIEW_END 0xF6B0
#define SECOND_ROAD_SQ_START_OFFSET 0xF6C0
#define SECOND_ROAD_SQ_END_OFFSET 0xF6CC // verified in SOVIET64.exe (0x3EEF60, 0x3ED8D1, 0x3ED920)
#define SECOND_ROAD_SQ_YAW_RVA 0xA33DE0
#define SECOND_ROAD_CANCEL_SEG_RVA 0x569980
#define STAND_IN_BYTES 0x400

static const unsigned kStopTools[2] = { 0x2CE180, 0x2D0530 };
#define LINE_COPY_TOOL 0x2D0740
#define LINE_MARK 0x430D40
#define LINE_TEST 0x4BEE10
#define LINE_HOME_TEST 0x1C3220
#define LINE_PUT 0x4BDF90
#define LINE_START 0x3DA390
#define DEPOT_TOOL 0x2CE7F0
#define DEPOT_MARK 0x42FC30
#define DEPOT_MARK_RETURN 0x2CF213 // after the mark's call at 2b3790
#define DEPOT_LIST_BEGIN (0x100 - 0x58) // the tool's vehicle list, from the mark caller's rsp
#define DEPOT_LIST_END (0x100 - 0x50)
#ifndef DEPOT_MAX
#define DEPOT_MAX ROUTE_TOOLS_DEPOT_MAX
#endif

static const TsmRoutineSig kRoutines[] = {
    { 0x2D0C00, { 0x4c, 0x89, 0x4c, 0x24, 0x20, 0x89, 0x54, 0x24, 0x10, 0x48, 0x89, 0x4c, 0x24, 0x08, 0x55, 0x41 }, 0 },
    { 0x2CE180, { 0x40, 0x53, 0x56, 0x57, 0x48, 0x83, 0xec, 0x50, 0x48, 0x8b, 0x99, 0x38, 0xd3, 0x00, 0x00, 0x48 }, 0 },
    { 0x2D0530, { 0x40, 0x53, 0x57, 0x48, 0x83, 0xec, 0x48, 0x48, 0x8b, 0xb9, 0x38, 0xd3, 0x00, 0x00, 0x48, 0x8b }, 0 },
    { 0x2D0740, { 0x40, 0x55, 0x56, 0x41, 0x54, 0x48, 0x8d, 0x6c, 0x24, 0xd0, 0x48, 0x81, 0xec, 0x30, 0x01, 0x00 }, 0 },
    { 0x430D40, { 0x40, 0x55, 0x56, 0x57, 0x48, 0x8d, 0xac, 0x24, 0xf0, 0xe5, 0xff, 0xff, 0xb8, 0x10, 0x1b, 0x00 }, 0 },
    { 0x4BEE10, { 0x4c, 0x89, 0x4c, 0x24, 0x20, 0x48, 0x89, 0x4c, 0x24, 0x08, 0x41, 0x55, 0x41, 0x57, 0x48, 0x83 }, 0 },
    { 0x1C3220, { 0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0x9a, 0xf8, 0x04, 0x00 }, 0 },
    { 0x3DA390, { 0x48, 0x89, 0x5c, 0x24, 0x10, 0x57, 0x48, 0x83, 0xec, 0x50, 0x83, 0xb9, 0xe4, 0x05, 0x00, 0x00 }, 0 },
    { 0x4BDF90, { 0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xec, 0xf0 }, 0 },
    { 0x2CE7F0, { 0x48, 0x8b, 0xc4, 0x55, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8d, 0xa8, 0xd8 }, 0 },
    { 0x2CE800, { 0xfe, 0xff, 0xff, 0x48, 0x81, 0xec, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }, 10 },
    { 0x42FC30, { 0x40, 0x55, 0x53, 0x56, 0x48, 0x8d, 0xac, 0x24, 0xe0, 0xe5, 0xff, 0xff, 0xb8, 0x20, 0x1b, 0x00 }, 0 },
    { 0x6BDC80, { 0x48, 0x8b, 0x81, 0x48, 0x17, 0x00, 0x00, 0x48, 0x85, 0xc0, 0x74, 0x29, 0xf3, 0x0f, 0x10, 0x05 }, 0 },
    { 0x401C70, { 0x48, 0x89, 0x5c, 0x24, 0x10, 0x48, 0x89, 0x6c, 0x24, 0x18, 0x44, 0x88, 0x4c, 0x24, 0x20, 0x56 }, 0 },
    { 0x4033A0, { 0x44, 0x89, 0x4c, 0x24, 0x20, 0x53, 0x56, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x48, 0x83, 0xec }, 0 },
    { 0x3C2950, { 0x48, 0x8b, 0x82, 0x48, 0x0a, 0x00, 0x00, 0x45, 0x33, 0xc0, 0x48, 0x2b, 0x82, 0x40, 0x0a, 0x00 }, 0 },
    { 0x3C2890, { 0x45, 0x33, 0xd2, 0x0f, 0x28, 0xd9, 0x45, 0x85, 0xc9, 0x79, 0x56, 0x49, 0x8b, 0x80, 0x48, 0x0a }, 0 },
    { 0x713650, { 0x40, 0x57, 0x48, 0x83, 0xec, 0x40, 0x83, 0xb9, 0x9c, 0x1a, 0x00, 0x00, 0x03, 0x48, 0x8b, 0xf9 }, 0 },
    { 0x1C6DF0, { 0x48, 0x85, 0xd2, 0x0f, 0x84, 0xd9, 0x00, 0x00, 0x00, 0x48, 0x89, 0x5c, 0x24, 0x10, 0x57, 0x48 }, 0 },
    { 0x6EB0C0, { 0x48, 0x89, 0x54, 0x24, 0x10, 0x55, 0x56, 0x57, 0x48, 0x81, 0xec, 0xe0, 0x01, 0x00, 0x00, 0x48 }, 0 },
    { 0x6EB470, { 0x40, 0x56, 0x41, 0x57, 0x48, 0x83, 0xec, 0x28, 0x48, 0x89, 0x5c, 0x24, 0x40, 0x4d, 0x8b, 0xf8 }, 0 },
};

typedef U64 (*PickFn)(U64, U64, U64, U64, U64, U64, U64*, U64*);
typedef U64 (*ToolFn)(U64 world);
typedef U64 (*MarkFn)(U64 world, U64 vehicle, U64 a3, U64 refused);
typedef unsigned char (*LineTestFn)(U64 world, U64 vehicle, U64 line, int* result, U64 zero);
typedef unsigned char (*HomeTestFn)(U64 world, U64 vehicle);
typedef void (*LinePutFn)(U64 lines, U64 line, U64 vehicle, U64 one, U64 subject);
typedef void (*StartFn)(U64 world, U64 vehicle);

static int g_ready = -1;
static unsigned g_origin = 0; // this PC's commands, to use its own window

void RouteTools_Bind(const TsmHost* host)
{
    TsmBind(host);
    g_origin = (unsigned)(GetTickCount64() * 2654435761u) ^ GetCurrentProcessId() ^ (unsigned)(U64)&g_origin;
    if (!g_origin) g_origin = 1;
}

bool RouteTools_Ready()
{
    return Ref_CheckRoutineTable(&g_ready, kRoutines, sizeof(kRoutines) / sizeof(kRoutines[0]), "ROUTE");
}

void RouteTools_ResetReadyForTest()
{
    g_ready = -1;
}

static BYTE* World() { return g_exeBase + WORLD_RVA; }
static U64 Q(U64 at) { return *(U64*)at; }

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------

#pragma pack(push, 1)
enum {
    ROUTE_VEHICLE_STOP = 0,
    ROUTE_LINE_STOP = 1,
    ROUTE_LINE_COPY = 2,
    ROUTE_DEPOT = 3,
    ROUTE_SQUARE_ROAD = 4,
    ROUTE_GO_THERE = 5,
    ROUTE_BOJKA = 6,
    ROUTE_JOIN_HUB_STOP = 7,
    ROUTE_JOIN_HUB = 8,
    ROUTE_WORKER_RELOCATE = 9,
    ROUTE_VEHICLE_COPY = 10,
    ROUTE_VEHICLE_REPLACE = 11,
    ROUTE_VEHICLE_REPLACE_AUTO = 12,
    ROUTE_VEHICLE_TO_VEHICLE = 13,
    ROUTE_VEHICLE_SEND_CONSTR = 14
};

struct RouteMsg {
    unsigned kind;
    unsigned origin;
    int index;        // stops: the window's stop index; square: type; bojka/relocate/replace: mode
    RouteRef object;  // stops: the vehicle (kind 0) or the line (kind 1); line copy: the line
    RouteRef building;
    RouteRef node;
    RouteRef vehicle; // line copy: the picked vehicle
    RouteRef subject; // line copy: the window's vehicle, or none
    unsigned char ctrl;
    float posA[3];
    float posB[3];
};

// The depot tool: the depot and the vehicles the tool listed, in its order.
struct DepotMsg {
    unsigned kind; // ROUTE_DEPOT
    unsigned count;
    RouteRef depot;
    RouteRef vehicles[DEPOT_MAX];
};
#pragma pack(pop)


static const char* const kRouteKindNames[] = {
    "a vehicle's stop",                 // ROUTE_VEHICLE_STOP (0)
    "a line's stop",                    // ROUTE_LINE_STOP (1)
    "a vehicle on a line",              // ROUTE_LINE_COPY (2)
    "vehicles sent to a depot",         // ROUTE_DEPOT (3)
    "a square road/water area",         // ROUTE_SQUARE_ROAD (4)
    "a vehicle's go-there target",      // ROUTE_GO_THERE (5)
    "a buoy action",                    // ROUTE_BOJKA (6)
    "a hub stop link",                  // ROUTE_JOIN_HUB_STOP (7)
    "a network node join",              // ROUTE_JOIN_HUB (8)
    "a worker relocation",              // ROUTE_WORKER_RELOCATE (9)
    "a vehicle's schedule copy",        // ROUTE_VEHICLE_COPY (10)
    "a vehicle replacement",            // ROUTE_VEHICLE_REPLACE (11)
    "an auto-replace vehicle pick",     // ROUTE_VEHICLE_REPLACE_AUTO (12)
    "a vehicle loaded onto a vehicle",  // ROUTE_VEHICLE_TO_VEHICLE (13)
    "a construction vehicle dispatch",  // ROUTE_VEHICLE_SEND_CONSTR (14)
};

static const char* KindText(unsigned kind)
{
    const unsigned n = (unsigned)(sizeof(kRouteKindNames) / sizeof(kRouteKindNames[0]));
    return kind < n ? kRouteKindNames[kind] : "?";
}

static constexpr unsigned kRouteBuildModeMagic = 0x424D4F44u;   // 'BMOD'
static constexpr unsigned kRouteAutoSearchMagic = 0x41535243u;  // 'ASRC'

static void PackRouteBuildMode(RouteMsg& m, U64 world, bool includeAutoSearch)
{
    if (!world) return;
    int rub = 0, usd = 0, b00 = 0, b04 = 0;
    if (SafeReadPod((const int*)(world + BUILD_MODE_RUB_OFFSET), &rub) &&
        SafeReadPod((const int*)(world + BUILD_MODE_USD_OFFSET), &usd) &&
        SafeReadPod((const int*)(world + BUILD_MODE_B00_OFFSET), &b00) &&
        SafeReadPod((const int*)(world + BUILD_MODE_B04_OFFSET), &b04)) {
        m.building.list  = (unsigned)rub;
        m.building.place = usd;
        m.building.check = kRouteBuildModeMagic;
        m.node.list      = (unsigned)b00;
        m.node.place     = b04;
    }
    if (includeAutoSearch) {
        BYTE autoVal = 0;
        if (SafeReadPod((const BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET), &autoVal)) {
            m.vehicle.check = kRouteAutoSearchMagic;
            m.vehicle.list  = (unsigned)autoVal;
            m.vehicle.place = TwoStates_IsActive() ? TwoStates_LocalState() : 0;
        }
    }
}

struct ScopedRouteBuildMode {
    U64 world = 0;
    bool swappedMode = false;
    bool swappedAuto = false;
    int keptMode[4] = {};
    BYTE keptAuto = 0;

    ScopedRouteBuildMode(U64 w, const RouteMsg& m) : world(w)
    {
        if (!world) return;
        if (m.building.check == kRouteBuildModeMagic &&
            SafeReadPod((const int*)(world + BUILD_MODE_RUB_OFFSET), &keptMode[0]) &&
            SafeReadPod((const int*)(world + BUILD_MODE_USD_OFFSET), &keptMode[1]) &&
            SafeReadPod((const int*)(world + BUILD_MODE_B00_OFFSET), &keptMode[2]) &&
            SafeReadPod((const int*)(world + BUILD_MODE_B04_OFFSET), &keptMode[3])) {
            (void)SafeWritePod((int*)(world + BUILD_MODE_RUB_OFFSET), (int)m.building.list);
            (void)SafeWritePod((int*)(world + BUILD_MODE_USD_OFFSET), m.building.place);
            (void)SafeWritePod((int*)(world + BUILD_MODE_B00_OFFSET), (int)m.node.list);
            (void)SafeWritePod((int*)(world + BUILD_MODE_B04_OFFSET), m.node.place);
            swappedMode = true;
        }
        if (m.vehicle.check == kRouteAutoSearchMagic &&
            SafeReadPod((const BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET), &keptAuto)) {
            const BYTE targetAuto = (BYTE)(m.vehicle.list & 0xFFu);
            (void)SafeWritePod((BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET), targetAuto);
            swappedAuto = true;
        }
    }

    ~ScopedRouteBuildMode()
    {
        if (!world) return;
        if (swappedMode) {
            (void)SafeWritePod((int*)(world + BUILD_MODE_RUB_OFFSET), keptMode[0]);
            (void)SafeWritePod((int*)(world + BUILD_MODE_USD_OFFSET), keptMode[1]);
            (void)SafeWritePod((int*)(world + BUILD_MODE_B00_OFFSET), keptMode[2]);
            (void)SafeWritePod((int*)(world + BUILD_MODE_B04_OFFSET), keptMode[3]);
        }
        if (swappedAuto) {
            (void)SafeWritePod((BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET), keptAuto);
        }
    }

    ScopedRouteBuildMode(const ScopedRouteBuildMode&) = delete;
    ScopedRouteBuildMode& operator=(const ScopedRouteBuildMode&) = delete;
};

static void InitRouteMsg(RouteMsg& m, unsigned kind, int index = 0, unsigned char ctrl = 0)
{
    memset(&m, 0, sizeof(m));
    m.kind = kind;
    m.origin = g_origin;
    m.index = index;
    m.ctrl = ctrl ? 1 : 0;
    m.object = m.building = m.node = m.vehicle = m.subject = kNoRef;
}

// ---------------------------------------------------------------------------
// The clicking PC
// ---------------------------------------------------------------------------

// An open line window whose working copy is this object.
static bool LineWindowCopy(U64 object)
{
    U64 v = (U64)(g_exeBase + LINE_WINDOWS_RVA);
    U64 begin = Q(v), end = Q(v + 8);
    if (!begin || end < begin || (end - begin) / 8 > 4096) return false;
    for (U64 at = begin; at < end; at += 8) {
        U64 w = Q(at);
        if (w && Q(w + LINE_WINDOW_COPY) == object) return true;
    }
    return false;
}

static void Refused(const char* what, const char* why)
{
    Logf("republicmp  ROUTE: %s not shared - %s; nothing is done", what, why);
}

static const char* CaptureStop(int kind, U64 building, U64 node, RouteMsg& m)
{
    U64 world = (U64)World();
    U64 object = Q(world + TARGET_OFFSET), window = Q(world + WINDOW_OFFSET);
    memset(&m, 0, sizeof(m));
    m.kind = kind == 0 ? ROUTE_VEHICLE_STOP : ROUTE_LINE_STOP;
    m.origin = g_origin;
    m.building = m.node = m.vehicle = m.subject = kNoRef;
    if (!object || !window) return "no window";
    m.index = *(int*)(window + WINDOW_INDEX);
    if (kind == 0 ? !Ref_Vehicle(object, m.object) : !Ref_Line(object, m.object)) return kind == 0 ? "the vehicle" : "the line";
    if (building && !Ref_Building(building, m.building)) return "the building";
    if (node && !Ref_Node(node, m.node)) return "the node";
    if (!building && !node) return "nothing picked";
    return nullptr;
}

// The replay (main thread): while set, the pick answers 1 with the carried result.
static bool t_forced = false;
static U64 t_forcedBuilding = 0, t_forcedNode = 0;
static int t_forcedUsed = 0;

U64 RouteTools_StopPick(int kind, U64 world, U64 a2, U64 a3, U64 a4, U64 a5, U64 a6, U64* building, U64* node)
{
    if (t_forced) {
        t_forcedUsed++;
        if (building) *building = t_forcedBuilding;
        if (node) *node = t_forcedNode;
        return 1;
    }
    U64 r = ((PickFn)(g_exeBase + 0x2D0C00))(world, a2, a3, a4, a5, a6, building, node);
    if (!(r & 0xff) || !Commands_TakeLocal()) return r;
    bool keepLocal = false;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        // The line window's "New stop" edits its working copy: local until the window's Accept.
        if (kind == 1 && LineWindowCopy(Q((U64)World() + TARGET_OFFSET))) {
            keepLocal = true;
            __leave;
        }
        if (kind == 0 && !TwoStates_CheckVehicleControlAllowed((const BYTE*)Q((U64)World() + TARGET_OFFSET),
                                                               Tr("изменение маршрута чужого транспорта", "changing foreign vehicle route"))) {
            __leave;
        }
        RouteMsg m;
        const char* why = RouteTools_Ready() ? CaptureStop(kind, building ? *building : 0, node ? *node : 0, m)
                                              : "a game routine differs";
        if (why)
            Refused(KindText(kind), why);
        else
            Commands_Submit(LS_CMD_ROUTE, &m, sizeof(m));
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        Refused(KindText(kind), "a fault while reading it");
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] stop_pick SEH fault 0x%08lX", (unsigned long)faultCode);
    }
    if (keepLocal) return r;
    if (building) *building = 0;
    if (node) *node = 0;
    return r & ~(U64)0xff; // the tool adds nothing now
}

// The copy line tool with the click hidden: its mark tells the pick.
static bool g_markArmed = false, g_markSeen = false, g_markAllowed = false;
static U64 g_markVehicle = 0;

U64 RouteTools_LineMark(U64 world, U64 vehicle, U64 a3, U64 refused)
{
    if (g_markArmed && !g_markSeen) {
        g_markSeen = true;
        g_markVehicle = vehicle;
        g_markAllowed = (refused & 0xff) == 0;
    }
    return ((MarkFn)(g_exeBase + LINE_MARK))(world, vehicle, a3, refused);
}

U64 RouteTools_LineCopyTool(U64 world)
{
    ToolFn tool = (ToolFn)(g_exeBase + LINE_COPY_TOOL);
    BYTE* press = g_exeBase + PRESS_RVA;
    if (!*press || !Commands_TakeLocal()) return tool(world);
    U64 window = Q(world + WINDOW_OFFSET), subject = 0;
    if (window && *(int*)(window + WINDOW_KIND) == 1) subject = Q(window + WINDOW_VEHICLE);
    unsigned char ctrl = *(g_exeBase + CTRL_RVA);
    BYTE kept = *press;
    *press = 0;
    g_markArmed = true;
    g_markSeen = g_markAllowed = false;
    g_markVehicle = 0;
    U64 r = tool(world);
    g_markArmed = false;
    *press = kept;
    if (!g_markSeen || !g_markAllowed || !g_markVehicle) return r;
    if (!TwoStates_CheckVehicleControlAllowed((const BYTE*)g_markVehicle, Tr("назначение маршрута чужому транспорту", "assigning line to a foreign vehicle")))
        return r;
    const char* what = KindText(ROUTE_LINE_COPY);
    if (!RouteTools_Ready()) {
        Refused(what, "a game routine differs");
        return r;
    }
    RouteMsg m;
    memset(&m, 0, sizeof(m));
    m.kind = ROUTE_LINE_COPY;
    m.origin = g_origin;
    m.index = 0;
    m.building = m.node = m.subject = kNoRef;
    m.ctrl = ctrl ? 1 : 0;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        if (!Ref_Line(Q(world + TARGET_OFFSET), m.object)) Refused(what, "the line");
        else if (!Ref_Vehicle(g_markVehicle, m.vehicle)) Refused(what, "the vehicle");
        else if (subject && !Ref_Vehicle(subject, m.subject)) Refused(what, "the window's vehicle");
        else Commands_Submit(LS_CMD_ROUTE, &m, sizeof(m));
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        Refused(what, "a fault while reading it");
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] line_copy_capture SEH fault 0x%08lX", (unsigned long)faultCode);
    }
    return r;
}

// The depot tool (vehicle_godepo, vehicle_godepo_batch) and other 40bd60-marked tools
// with the click hidden: its mark gives the target and whether it is allowed.
static bool g_depotArmed = false, g_depotSeen = false, g_depotOverflow = false, g_depotAllowed = false;
static U64 g_depot = 0, g_depotReturnTo = 0;
static U64 g_depotList[DEPOT_MAX];
static unsigned g_depotCount = 0;

U64 RouteTools_DepotMark(U64 world, U64 depot, U64 a3, U64 a4, U64 a5, U64 callerRsp, U64 returnTo)
{
    if (g_depotArmed && !g_depotSeen) {
        g_depotSeen = true;
        g_depot = depot;
        g_depotAllowed = (a4 & 0xff) == 0;
        g_depotReturnTo = returnTo;
        DWORD faultCode = 0;
        DiagLog_BeginSafeSeh();
        __try {
            if (returnTo == (U64)(g_exeBase + DEPOT_MARK_RETURN)) {
                U64 begin = Q(callerRsp + DEPOT_LIST_BEGIN), end = Q(callerRsp + DEPOT_LIST_END);
                if (begin && end >= begin && (end - begin) % 8 == 0) {
                    U64 n = (end - begin) / 8;
                    if (n > DEPOT_MAX) g_depotOverflow = true;
                    else {
                        for (U64 i = 0; i < n; i++) g_depotList[i] = Q(begin + i * 8);
                        g_depotCount = (unsigned)n;
                    }
                }
            }
        } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
            g_depotCount = 0;
        }
        DiagLog_EndSafeSeh();
        if (faultCode) {
            DiagLog_Printf("WARN", "[ROUTE] depot_mark SEH fault 0x%08lX", (unsigned long)faultCode);
        }
    }
    typedef U64 (*DepotMarkFn)(U64, U64, U64, U64, U64);
    return ((DepotMarkFn)(g_exeBase + DEPOT_MARK))(world, depot, a3, a4, a5);
}

U64 RouteTools_DepotTool(U64 world, U64 batch)
{
    typedef U64 (*DepotToolFn)(U64, U64);
    DepotToolFn tool = (DepotToolFn)(g_exeBase + DEPOT_TOOL);
    BYTE* press = g_exeBase + PRESS_RVA;
    if (!*press || !Commands_TakeLocal()) return tool(world, batch);
    BYTE kept = *press;
    *press = 0;
    g_depotArmed = true;
    g_depotSeen = g_depotOverflow = g_depotAllowed = false;
    g_depot = g_depotReturnTo = 0;
    g_depotCount = 0;
    U64 r = tool(world, batch);
    g_depotArmed = false;
    *press = kept;
    if (!g_depotSeen || !g_depot || (!g_depotCount && !g_depotOverflow)) return r;
    const char* what = KindText(ROUTE_DEPOT);
    if (g_depotOverflow) {
        Refused(what, "more vehicles than a command carries");
        return r;
    }
    if (!RouteTools_Ready()) {
        Refused(what, "a game routine differs");
        return r;
    }
    DepotMsg m;
    memset(&m, 0, sizeof(m));
    m.kind = ROUTE_DEPOT;
    m.count = g_depotCount;
    for (unsigned i = 0; i < DEPOT_MAX; i++) m.vehicles[i] = kNoRef;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        if (!TwoStates_CheckBuildingControlAllowed(*(int*)g_depot, *(float*)(g_depot + 0x350), *(float*)(g_depot + 0x358),
                                                   Tr("отправка в чужое депо", "sending to a foreign depot")))
            __leave;
        for (unsigned i = 0; i < g_depotCount; i++) {
            if (!TwoStates_CheckVehicleControlAllowed((const BYTE*)g_depotList[i], Tr("отправка чужого транспорта в депо", "sending foreign vehicle to depot")))
                __leave;
        }
        const char* why = nullptr;
        if (!Ref_Building(g_depot, m.depot)) why = "the depot";
        for (unsigned i = 0; !why && i < g_depotCount; i++)
            if (!Ref_Vehicle(g_depotList[i], m.vehicles[i])) why = "a vehicle";
        if (why) Refused(what, why);
        else Commands_Submit(LS_CMD_ROUTE, &m, sizeof(m));
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        Refused(what, "a fault while reading it");
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] depot_capture SEH fault 0x%08lX", (unsigned long)faultCode);
    }
    return r;
}

static void CancelSecondRoadPreviewSegments(U64 world)
{
    U64 secondRoadMgr = Q(world + SECOND_ROAD_MGR_OFFSET);
    U64* sqBegin = (U64*)Q(world + SECOND_ROAD_SQ_PREVIEW_BEGIN);
    U64* sqEnd = (U64*)Q(world + SECOND_ROAD_SQ_PREVIEW_END);
    if (secondRoadMgr && sqBegin && sqEnd > sqBegin && (sqEnd - sqBegin) <= 4096) {
        typedef void (*CancelSegFn)(U64, U64, int, int, BYTE);
        CancelSegFn cancelSeg = (CancelSegFn)(g_exeBase + SECOND_ROAD_CANCEL_SEG_RVA);
        for (U64* it = sqBegin; it < sqEnd; ++it) {
            if (*it) cancelSeg(secondRoadMgr, *it, 0, -1, 0);
        }
    }
    *(U64*)(world + SECOND_ROAD_SQ_PREVIEW_END) = *(U64*)(world + SECOND_ROAD_SQ_PREVIEW_BEGIN);
}

bool RouteTools_IsSquareRoadValidForTest(U64 sqBegin, U64 sqEnd, const float startPos[3], const float endPos[3])
{
    if (!sqBegin || sqEnd <= sqBegin) return false;
    const U64 diff = sqEnd - sqBegin;
    if ((diff & 7u) != 0u || (diff >> 3) > 4096u) return false;
    if (!startPos || !endPos) return false;
    for (int i = 0; i < 3; ++i) {
        if (!isfinite(startPos[i]) || !isfinite(endPos[i])) return false;
    }
    return true;
}

unsigned int RouteTools_GetSecondRoadEndPosOffsetForTest()
{
    return SECOND_ROAD_SQ_END_OFFSET;
}

U64 RouteTools_SecondRoadTool(U64 world, U64 type, U64 square)
{
    typedef U64 (*SecondRoadFn)(U64, U64, U64);
    SecondRoadFn tool = (SecondRoadFn)(g_exeBase + SECOND_ROAD_TOOL_RVA);
    if ((square & 0xff) == 0) return tool(world, type, square);
    BYTE* down = g_exeBase + DOWN_RVA;
    if (*down || !*(BYTE*)(world + SECOND_ROAD_SQ_DRAG_ACTIVE_OFFSET)) return tool(world, type, square);
    if (!Commands_TakeLocal()) {
        // If mouse release lands on a simulation step frame, force preview-only so
        // 0x3EE750 does not commit locally outside lockstep; the next UI frame captures it.
        if (Commands_Capturing() && !Commands_IsApplying()) {
            *down = 1;
            U64 stepPreview = tool(world, type, square);
            *down = 0;
            return stepPreview;
        }
        return tool(world, type, square);
    }
    // On mouse release while dragging a square: keep down = 1 during the call so 0x3ED720
    // updates the preview segments (+0xF6A8..+0xF6B0) without committing locally.
    *down = 1;
    U64 r = tool(world, type, square);
    *down = 0;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        float start[3], end[3];
        memcpy(start, (const void*)(world + SECOND_ROAD_SQ_START_OFFSET), 12);
        memcpy(end, (const void*)(world + SECOND_ROAD_SQ_END_OFFSET), 12);
        const bool valid = RouteTools_IsSquareRoadValidForTest(
            Q(world + SECOND_ROAD_SQ_PREVIEW_BEGIN), Q(world + SECOND_ROAD_SQ_PREVIEW_END), start, end);
        float squareYaw = *(float*)(g_exeBase + SECOND_ROAD_SQ_YAW_RVA);
        CancelSecondRoadPreviewSegments(world);
        *(BYTE*)(world + SECOND_ROAD_SQ_DRAG_ACTIVE_OFFSET) = 0;
        if (!valid) __leave;
        const char* sqDesc = Tr("строительство площади/водоёма", "square/water area construction");
        if (!TwoStates_CheckBuildAllowed(start[0], start[2], sqDesc) ||
            !TwoStates_CheckBuildAllowed(end[0], end[2], sqDesc))
            __leave;
        RouteMsg m;
        memset(&m, 0, sizeof(m));
        m.kind = ROUTE_SQUARE_ROAD;
        m.origin = g_origin;
        m.index = (int)type;
        m.object = m.building = m.node = m.vehicle = m.subject = kNoRef;
        m.object.list = 1;
        memcpy(&m.object.check, &squareYaw, sizeof(float));
        PackRouteBuildMode(m, world, true);
        memcpy(m.posA, start, 12);
        memcpy(m.posB, end, 12);
        Commands_Submit(LS_CMD_ROUTE, &m, sizeof(m));
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        Refused(KindText(ROUTE_SQUARE_ROAD), "a fault while reading it");
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] square_road_capture SEH fault 0x%08lX", (unsigned long)faultCode);
    }
    return r;
}

U64 RouteTools_GoThereTool(U64 world)
{
    ToolFn tool = (ToolFn)(g_exeBase + 0x3E95C0);
    BYTE* press = g_exeBase + PRESS_RVA;
    if (!*press || !Commands_TakeLocal()) return tool(world);
    BYTE kept = *press;
    *press = 0;
    U64 r = tool(world);
    *press = kept;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        U64 v = Q(world + TARGET_OFFSET);
        if (!v || !Q(world + SELECTED_OFFSET)) __leave;
        if (!TwoStates_CheckVehicleControlAllowed((const BYTE*)v, Tr("отправка чужого транспорта в точку", "sending foreign vehicle to a point"))) __leave;
        RouteMsg m;
        memset(&m, 0, sizeof(m));
        m.kind = ROUTE_GO_THERE;
        m.origin = g_origin;
        m.object = m.building = m.node = m.vehicle = m.subject = kNoRef;
        memcpy(m.posA, (const void*)(world + 0xF9C), 12);
        if (!Ref_Vehicle(v, m.vehicle)) {
            Refused(KindText(ROUTE_GO_THERE), "the vehicle");
            __leave;
        }
        *(U64*)(world + SELECTED_OFFSET) = 0;
        Commands_Submit(LS_CMD_ROUTE, &m, sizeof(m));
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        Refused(KindText(ROUTE_GO_THERE), "a fault while reading it");
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] go_there_capture SEH fault 0x%08lX", (unsigned long)faultCode);
    }
    return r;
}

static bool InvokeTwoArgPressTool(U64 world, U64 arg2, unsigned rva, U64* outResult)
{
    typedef U64 (*TwoArgToolFn)(U64, U64);
    TwoArgToolFn tool = (TwoArgToolFn)(g_exeBase + rva);
    BYTE* press = g_exeBase + PRESS_RVA;
    if (!*press || !Commands_TakeLocal()) {
        *outResult = tool(world, arg2);
        return false;
    }
    BYTE kept = *press;
    *press = 0;
    *outResult = tool(world, arg2);
    *press = kept;
    return true;
}

static bool InvokeArmedCaptureTool(U64 world, unsigned rva, bool useMarkPick, U64* outResult)
{
    ToolFn tool = (ToolFn)(g_exeBase + rva);
    BYTE* press = g_exeBase + PRESS_RVA;
    if (!*press || !Commands_TakeLocal()) {
        *outResult = tool(world);
        return false;
    }
    BYTE kept = *press;
    *press = 0;
    if (useMarkPick) {
        g_markArmed = true;
        g_markSeen = g_markAllowed = false;
        g_markVehicle = 0;
    } else {
        g_depotArmed = true;
        g_depotSeen = g_depotOverflow = g_depotAllowed = false;
        g_depot = g_depotReturnTo = 0;
    }
    *outResult = tool(world);
    if (useMarkPick) g_markArmed = false;
    else g_depotArmed = false;
    *press = kept;
    return useMarkPick ? (g_markSeen && g_markAllowed && g_markVehicle != 0)
                       : (g_depotSeen && g_depotAllowed && g_depot != 0);
}

static bool SubmitPointRouteTool(unsigned kind, int index, const float pos[3], const char* actionDesc)
{
    if (!TwoStates_CheckBuildAllowed(pos[0], pos[2], actionDesc)) return false;
    RouteMsg m;
    InitRouteMsg(m, kind, index);
    memcpy(m.posA, pos, 12);
    if (kind == ROUTE_JOIN_HUB && g_exeBase) {
        PackRouteBuildMode(m, (U64)World(), true);
    }
    Commands_Submit(LS_CMD_ROUTE, &m, sizeof(m));
    return true;
}

U64 RouteTools_BojkaTool(U64 world, U64 mode)
{
    U64 r = 0;
    if (!InvokeTwoArgPressTool(world, mode, 0x3E7610, &r)) return r;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        float pos[3];
        memcpy(pos, (const void*)(world + 0xF9C), 12);
        SubmitPointRouteTool(ROUTE_BOJKA, (int)(mode & 0xff), pos, Tr("установка/снос буйка", "placing/removing buoy"));
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        Refused(KindText(ROUTE_BOJKA), "a fault while reading it");
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] bojka_capture SEH fault 0x%08lX", (unsigned long)faultCode);
    }
    return r;
}

static bool NodeInHubVector(U64 node, U64 beg, U64 end)
{
    for (U64 p = beg; p && p < end; p += 8) {
        if (Q(p) == node) return true;
    }
    return false;
}

static bool IsOtherMultiNodeHub(U64 stopNode, U64 liveHub)
{
    U64 otherHub = Q(stopNode + 0xC0);
    if (!otherHub || otherHub == liveHub) return false;
    U64 oBeg = Q(otherHub + 0x88), oEnd = Q(otherHub + 0x90);
    return oBeg && oEnd > oBeg && ((oEnd - oBeg) >> 3) > 1;
}

U64 RouteTools_JoinHubStopTool(U64 world)
{
    ToolFn tool = (ToolFn)(g_exeBase + 0x2CDDD0);
    BYTE* press = g_exeBase + PRESS_RVA;
    if (!*press || !Commands_TakeLocal()) return tool(world);
    BYTE kept = *press;
    *press = 0;
    U64 r = tool(world);
    *press = kept;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        U64 hub = Q(world + TARGET_OFFSET);
        U64 win = Q(world + WINDOW_OFFSET);
        U64 stopNode = Q(world + 0xF6F0);
        if (!hub || !stopNode) __leave;
        U64 hubBeg = Q(hub + 0x88), hubEnd = Q(hub + 0x90);
        if (!hubBeg || hubEnd <= hubBeg) __leave;
        U64 firstNode = Q(hubBeg);
        if (!firstNode) __leave;
        bool inHub = NodeInHubVector(stopNode, hubBeg, hubEnd);
        if (inHub) {
            if (((hubEnd - hubBeg) >> 3) < 2) __leave;
        } else {
            U64 liveHub = (win && Q(win + 0x240)) ? Q(win + 0x240) : Q(firstNode + 0xC0);
            if (IsOtherMultiNodeHub(stopNode, liveHub)) __leave;
        }
        const char* joinHubDesc = Tr("объединение перекрёстков", "joining intersections");
        if (!TwoStates_CheckBuildAllowed(*(float*)(firstNode + 4), *(float*)(firstNode + 0xC), joinHubDesc) ||
            !TwoStates_CheckBuildAllowed(*(float*)(stopNode + 4), *(float*)(stopNode + 0xC), joinHubDesc))
            __leave;
        RouteMsg m;
        InitRouteMsg(m, ROUTE_JOIN_HUB_STOP);
        memcpy(m.posA, (const void*)(firstNode + 4), 12);
        memcpy(m.posB, (const void*)(stopNode + 4), 12);
        Commands_Submit(LS_CMD_ROUTE, &m, sizeof(m));
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        Refused(KindText(ROUTE_JOIN_HUB_STOP), "a fault while reading it");
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] join_hub_stop_capture SEH fault 0x%08lX", (unsigned long)faultCode);
    }
    return r;
}

static bool EdgeHasVehicleOrBlocker(U64 edge)
{
    if (!edge) return true;
    U64 vBeg = Q(edge + 0x38), vEnd = Q(edge + 0x40);
    if (((vEnd - vBeg) & ~7ULL) != 0) return true;
    return Q(edge + 0x100) != 0;
}

// Matches SOVIET64.exe v1.2.0.9 0x3E8C23..0x3E8D61 (and 0x3E9340): a node is joinable
// only when it joins two edges of identical type/subtype, has no attached signs/objects,
// and neither edge has vehicles or construction blockers (error 0x4EBE).
static bool JoinNodeCanBeJoined(U64 node)
{
    if (!node) return false;
    U64 eBeg = Q(node + 0x28), eEnd = Q(node + 0x30);
    if (!eBeg || ((eEnd - eBeg) & ~7ULL) != 16ULL) return false;
    U64 e0 = Q(eBeg), e1 = Q(eBeg + 8);
    if (!e0 || !e1) return false;
    if (*(int*)(e0 + 0x120) != *(int*)(e1 + 0x120)) return false;
    if (*(int*)(e0 + 0x124) != *(int*)(e1 + 0x124)) return false;
    if (Q(node + 0xD0) != 0 || Q(node + 0xD8) != 0 || Q(node + 0xB8) != 0) return false;
    return !EdgeHasVehicleOrBlocker(e0) && !EdgeHasVehicleOrBlocker(e1);
}

U64 RouteTools_JoinHubTool(U64 world, U64 a2)
{
    U64 r = 0;
    if (!InvokeTwoArgPressTool(world, a2, 0x3E8A60, &r)) return r;
    DWORD faultCode = 0;
    bool canJoin = false;
    float pos[3] = {};
    DiagLog_BeginSafeSeh();
    __try {
        U64 node = Q(world + 0xF6F0);
        if (node && JoinNodeCanBeJoined(node)) {
            memcpy(pos, (const void*)(node + 4), 12);
            canJoin = true;
        }
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] join_hub_capture SEH fault 0x%08lX", (unsigned long)faultCode);
        Refused(KindText(ROUTE_JOIN_HUB), "a fault while reading it");
    } else if (canJoin) {
        SubmitPointRouteTool(ROUTE_JOIN_HUB, (int)(a2 & 0xff), pos,
                             Tr("объединение узлов сети", "joining network nodes"));
    }
    return r;
}

U64 RouteTools_WorkerRelocateTool(U64 world)
{
    int mode = 0;
    DWORD modeFault = 0;
    DiagLog_BeginSafeSeh();
    __try {
        U64 sel = Q(world + SELECTED_OFFSET);
        const char* name = sel ? (const char*)sel : nullptr;
        if (name) {
            if (strcmp(name, "worker_relocate_educated") == 0) mode = 1;
            else if (strcmp(name, "worker_relocate_inmate") == 0) mode = 2;
        }
    } __except (modeFault = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
    if (modeFault) {
        DiagLog_Printf("WARN", "[ROUTE] worker_reloc_mode SEH fault 0x%08lX", (unsigned long)modeFault);
    }
    unsigned char ctrl = *(g_exeBase + CTRL_RVA);
    U64 r = 0;
    if (!InvokeArmedCaptureTool(world, 0x2D55C0, false, &r)) return r;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        U64 srcBld = Q(world + TARGET_OFFSET);
        if (!srcBld) __leave;
        if (!TwoStates_CheckBuildingControlAllowed(*(int*)srcBld, *(float*)(srcBld + 0x350), *(float*)(srcBld + 0x358),
                                                   Tr("переселение граждан из чужого здания", "relocating citizens from a foreign building")) ||
            !TwoStates_CheckBuildingControlAllowed(*(int*)g_depot, *(float*)(g_depot + 0x350), *(float*)(g_depot + 0x358),
                                                   Tr("переселение граждан в чужое здание", "relocating citizens into a foreign building")))
            __leave;
        RouteMsg m;
        InitRouteMsg(m, ROUTE_WORKER_RELOCATE, mode, ctrl);
        if (!Ref_Building(srcBld, m.object) || !Ref_Building(g_depot, m.building)) {
            Refused(KindText(ROUTE_WORKER_RELOCATE), "a building");
            __leave;
        }
        Commands_Submit(LS_CMD_ROUTE, &m, sizeof(m));
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        Refused(KindText(ROUTE_WORKER_RELOCATE), "a fault while reading it");
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] worker_reloc_capture SEH fault 0x%08lX", (unsigned long)faultCode);
    }
    return r;
}

U64 RouteTools_VehicleCopyTool(U64 world)
{
    U64 r = 0;
    if (!InvokeArmedCaptureTool(world, 0x2CD2E0, false, &r)) return r;
    RouteMsg m;
    const char* err = nullptr;
    bool submit = false;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        U64 srcVeh = Q(world + TARGET_OFFSET);
        if (srcVeh && srcVeh != g_depot &&
            TwoStates_CheckVehicleControlAllowed((const BYTE*)g_depot, Tr("копирование расписания чужому транспорту", "copying schedule to a foreign vehicle"))) {
            InitRouteMsg(m, ROUTE_VEHICLE_COPY);
            if (!Ref_Vehicle(srcVeh, m.object) || !Ref_Vehicle(g_depot, m.vehicle)) {
                err = "a vehicle";
            } else {
                submit = true;
            }
        }
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        err = "a fault while reading it";
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] vehicle_copy_capture SEH fault 0x%08lX", (unsigned long)faultCode);
    }
    if (err) Refused(KindText(ROUTE_VEHICLE_COPY), err);
    else if (submit) Commands_Submit(LS_CMD_ROUTE, &m, sizeof(m));
    return r;
}

U64 RouteTools_VehicleReplaceTool(U64 world)
{
    U64 r = 0;
    if (!InvokeArmedCaptureTool(world, 0x2CF760, false, &r)) return r;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        U64 srcVeh = Q(world + TARGET_OFFSET);
        const char* replDesc = Tr("замена чужого транспорта", "replacing foreign vehicle");
        if (!srcVeh || !TwoStates_CheckVehicleControlAllowed((const BYTE*)srcVeh, replDesc)) __leave;
        RouteMsg m;
        InitRouteMsg(m, ROUTE_VEHICLE_REPLACE);
        if (!Ref_Vehicle(srcVeh, m.object)) {
            Refused(KindText(ROUTE_VEHICLE_REPLACE), "the source vehicle");
            __leave;
        }
        if (g_depotReturnTo == (U64)(g_exeBase + 0x2CFF44)) {
            if (!TwoStates_CheckVehicleControlAllowed((const BYTE*)g_depot, replDesc)) __leave;
            m.index = 0;
            if (!Ref_Vehicle(g_depot, m.vehicle)) {
                Refused(KindText(ROUTE_VEHICLE_REPLACE), "the target vehicle");
                __leave;
            }
        } else {
            m.index = 1;
            if (!Ref_Building(g_depot, m.building)) {
                Refused(KindText(ROUTE_VEHICLE_REPLACE), "the target building");
                __leave;
            }
        }
        *(U64*)(world + SELECTED_OFFSET) = 0;
        Commands_Submit(LS_CMD_ROUTE, &m, sizeof(m));
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        Refused(KindText(ROUTE_VEHICLE_REPLACE), "a fault while reading it");
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] vehicle_replace_capture SEH fault 0x%08lX", (unsigned long)faultCode);
    }
    return r;
}

U64 RouteTools_VehicleReplaceAutoTool(U64 world)
{
    U64 r = 0;
    if (!InvokeArmedCaptureTool(world, 0x2D0160, false, &r)) return r;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        if (!TwoStates_CheckVehicleControlAllowed((const BYTE*)g_depot, Tr("автозамена чужого транспорта", "auto-replacing foreign vehicle"))) __leave;
        RouteMsg m;
        InitRouteMsg(m, ROUTE_VEHICLE_REPLACE_AUTO);
        if (!Ref_Vehicle(g_depot, m.vehicle)) {
            Refused(KindText(ROUTE_VEHICLE_REPLACE_AUTO), "the vehicle");
            __leave;
        }
        Commands_Submit(LS_CMD_ROUTE, &m, sizeof(m));
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        Refused(KindText(ROUTE_VEHICLE_REPLACE_AUTO), "a fault while reading it");
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] vehicle_replace_auto_capture SEH fault 0x%08lX", (unsigned long)faultCode);
    }
    return r;
}

U64 RouteTools_VehicleToVehicleTool(U64 world)
{
    U64 r = 0;
    if (!InvokeArmedCaptureTool(world, 0x2D3250, true, &r)) return r;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        U64 srcVeh = Q(world + TARGET_OFFSET);
        if (!srcVeh ||
            !TwoStates_CheckVehicleControlAllowed((const BYTE*)srcVeh, Tr("погрузка чужого транспорта", "loading foreign vehicle")) ||
            !TwoStates_CheckVehicleControlAllowed((const BYTE*)g_markVehicle, Tr("погрузка на чужой транспорт", "loading onto a foreign vehicle")))
            __leave;
        RouteMsg m;
        InitRouteMsg(m, ROUTE_VEHICLE_TO_VEHICLE);
        if (!Ref_Vehicle(srcVeh, m.object) || !Ref_Vehicle(g_markVehicle, m.vehicle)) {
            Refused(KindText(ROUTE_VEHICLE_TO_VEHICLE), "a vehicle");
            __leave;
        }
        Commands_Submit(LS_CMD_ROUTE, &m, sizeof(m));
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        Refused(KindText(ROUTE_VEHICLE_TO_VEHICLE), "a fault while reading it");
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] vehicle_to_vehicle_capture SEH fault 0x%08lX", (unsigned long)faultCode);
    }
    return r;
}

U64 RouteTools_VehicleSendConstrTool(U64 world)
{
    U64 r = 0;
    if (!InvokeArmedCaptureTool(world, 0x1F31D0, false, &r)) return r;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        U64 srcVeh = Q(world + TARGET_OFFSET);
        if (!srcVeh || !TwoStates_CheckVehicleControlAllowed((const BYTE*)srcVeh, Tr("отправка чужой строительной техники", "dispatching foreign construction vehicle")))
            __leave;
        RouteMsg m;
        InitRouteMsg(m, ROUTE_VEHICLE_SEND_CONSTR, *(int*)(world + 0xD348));
        if (!Ref_Vehicle(srcVeh, m.object) || !Ref_Building(g_depot, m.building)) {
            Refused(KindText(ROUTE_VEHICLE_SEND_CONSTR), "the vehicle or building");
            __leave;
        }
        Commands_Submit(LS_CMD_ROUTE, &m, sizeof(m));
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        Refused(KindText(ROUTE_VEHICLE_SEND_CONSTR), "a fault while reading it");
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] vehicle_send_constr_capture SEH fault 0x%08lX", (unsigned long)faultCode);
    }
    return r;
}

// ---------------------------------------------------------------------------
// Every PC, at the boundary
// ---------------------------------------------------------------------------

static BYTE g_standInWindow[STAND_IN_BYTES], g_standInTool[STAND_IN_BYTES];

// The tool itself with this PC's own state put aside: the object as +d298, a
// window (this PC's own when it is the clicking PC and still shows the object,
// else a stand-in holding the index) as +d2a0, a tool selected, menus closed,
// the pick forced to the carried result.
static const char* ApplyStop(const RouteMsg& m, int* used)
{
    U64 world = (U64)World();
    U64 object = m.kind == ROUTE_VEHICLE_STOP ? Ref_VehicleAt(m.object) : Ref_LineAt(m.object);
    if (!object) return m.kind == ROUTE_VEHICLE_STOP ? "the vehicle is gone" : "the line is gone";
    U64 building = 0, node = 0;
    if (m.building.place >= 0 && !(building = Ref_BuildingAt(m.building))) return "the building is gone";
    if (m.node.place >= 0 && !(node = Ref_NodeAt(m.node))) return "the node is gone";
    if (!building && !node) return "nothing picked";
    static const unsigned kMenus[3] = MENU_OFFSETS;
    U64 own298 = Q(world + TARGET_OFFSET), own2a0 = Q(world + WINDOW_OFFSET), own428 = Q(world + SELECTED_OFFSET);
    BYTE menus[3];
    for (int i = 0; i < 3; i++) menus[i] = *(BYTE*)(world + kMenus[i]);
    bool ownWindow = m.origin == g_origin && own2a0 && own298 == object;
    memset(g_standInWindow, 0, sizeof(g_standInWindow));
    memset(g_standInTool, 0, sizeof(g_standInTool));
    U64 window = ownWindow ? own2a0 : (U64)g_standInWindow;
    *(int*)(window + WINDOW_INDEX) = m.index;
    *(U64*)(world + TARGET_OFFSET) = object;
    *(U64*)(world + WINDOW_OFFSET) = window;
    *(U64*)(world + SELECTED_OFFSET) = own428 ? own428 : (U64)g_standInTool;
    for (int i = 0; i < 3; i++) *(BYTE*)(world + kMenus[i]) = 0;
    t_forced = true;
    t_forcedBuilding = building;
    t_forcedNode = node;
    t_forcedUsed = 0;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        ((ToolFn)(g_exeBase + kStopTools[m.kind]))(world);
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
    t_forced = false;
    *used = t_forcedUsed;
    *(U64*)(world + TARGET_OFFSET) = own298;
    *(U64*)(world + WINDOW_OFFSET) = own2a0;
    *(U64*)(world + SELECTED_OFFSET) = own428;
    for (int i = 0; i < 3; i++) *(BYTE*)(world + kMenus[i]) = menus[i];
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] stop_replay SEH fault 0x%08lX", (unsigned long)faultCode);
        return "the tool faulted";
    }
    return nullptr;
}

// The copy line tool's click steps (2b4f69..2b4fd6).
static const char* ApplyLineCopy(const RouteMsg& m, int* result)
{
    U64 world = (U64)World();
    U64 line = Ref_LineAt(m.object), vehicle = Ref_VehicleAt(m.vehicle), subject = 0;
    if (!line) {
        Logf("republicmp  ROUTE: the line (list %u, place %d) is not in this PC's lines manager", m.object.list, m.object.place);
        return "the line is gone";
    }
    if (!vehicle) return "the vehicle is gone";
    if (m.subject.place >= 0 && !(subject = Ref_VehicleAt(m.subject))) return "the window's vehicle is gone";
    U64 lines = Q(world + LINES_OFFSET);
    if (!lines) return "no lines manager";
    *result = -1;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        ((LineTestFn)(g_exeBase + LINE_TEST))(world, vehicle, line, result, 0);
        if (*result != -1) __leave;
        bool home = Q(vehicle + 0x4F8) != 0 && ((HomeTestFn)(g_exeBase + LINE_HOME_TEST))(world, vehicle) != 0;
        ((LinePutFn)(g_exeBase + LINE_PUT))(lines, line, vehicle, 1, subject);
        if (home && m.ctrl) ((StartFn)(g_exeBase + LINE_START))(world, vehicle);
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] line_copy_replay SEH fault 0x%08lX", (unsigned long)faultCode);
        return "the steps faulted";
    }
    return nullptr;
}

// The depot tool's sending steps (2b380b..2b3a63), last listed vehicle first.
static const char* ApplyDepot(const DepotMsg& m, unsigned* sent)
{
    typedef unsigned char (*UnusableFn)(U64 vehicle);
    typedef unsigned char (*DepotTypeFn)(U64 world, U64 depot, U64 type, U64, U64);
    typedef unsigned char (*LinkedFn)(U64, U64 depot, U64 vehicle, U64);
    typedef int (*SlotFn)(U64, U64 depot);
    typedef unsigned char (*SlotFitsFn)(U64, float, U64 depot, int);
    typedef void (*UnloadFn)(U64 vehicle);
    typedef unsigned char (*AtHomeFn)(U64, U64 vehicle);
    typedef void (*RouteFn)(U64 world, U64, U64 vehicle, U64);
    typedef void (*SendFn)(U64 vehicle, U64 depot);
    typedef void (*SendResultFn)(U64 vehicle, U64 depot, int*, int*);
    U64 world = (U64)World();
    U64 depot = Ref_BuildingAt(m.depot);
    if (!depot) return "the depot is gone";
    if (!m.count || m.count > DEPOT_MAX) return "no vehicles";
    U64 list[DEPOT_MAX] = {};
    for (unsigned i = 0; i < m.count; i++)
        if (!(list[i] = Ref_VehicleAt(m.vehicles[i]))) return "a vehicle is gone";
    *sent = 0;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        for (unsigned k = m.count; k-- > 0;) {
            U64 v = list[k];
            U64 type = Q(v + 0x1748);
            if (m.count > 1 && *(unsigned*)(type + 0x2B8) != 1) continue;
            if (((UnusableFn)(g_exeBase + 0x6BDC80))(v)) continue;
            if (!((DepotTypeFn)(g_exeBase + 0x401C70))(world, depot, type, 0, 0) ||
                !((DepotTypeFn)(g_exeBase + 0x4033A0))(world, depot, type, 0, 0))
                continue;
            if (*(BYTE*)(Q(v + 0x1750) + 0x25C)) {
                float load = *(float*)(type + 0x7AA4);
                for (U64 at = Q(v + 0x3A0); at < Q(v + 0x3A8); at += 8) load += *(float*)(Q(Q(at) + 0x1748) + 0x7AA4);
                if (((LinkedFn)(g_exeBase + 0x3DA6A0))(0, depot, v, 0) && load > *(float*)(Q(depot + 0x318) + 0xBF4))
                    continue;
            }
            if (Q(v + 0x4F8) == depot) continue;
            if (!Q(depot + 0x5D0) && *(unsigned*)(type + 0x2B8) == 6) {
                int slot = ((SlotFn)(g_exeBase + 0x3C2950))(0, depot);
                if (slot < 0 || !((SlotFitsFn)(g_exeBase + 0x3C2890))(0, *(float*)(type + 0x7AA4), depot, slot)) continue;
            }
            U64 dt = Q(depot + 0x318);
            if (dt && *(unsigned*)(dt + 0x368) == 0x2B && Q(v + 0x490) != Q(v + 0x488)) continue;
            if (*(unsigned*)(type + 0x2B8) == 8 && Q(v + 0xC80)) continue;
            if (*(unsigned*)(type + 0x2B8) == 0xA && *(unsigned*)(v + 0x1A9C) == 3) ((UnloadFn)(g_exeBase + 0x713650))(v);
            if (Q(v + 0x4F8) && !((AtHomeFn)(g_exeBase + 0x1C3220))(0, v)) {
                *(U64*)(v + 0x600) = depot;
                U64 route = Q(v + 0x1C28);
                if (!route) continue;
                ((RouteFn)(g_exeBase + 0x1C6DF0))(world, route, v, 0);
            } else {
                ((SendFn)(g_exeBase + 0x6EB0C0))(v, depot);
                int a = -1, c = -1;
                ((SendResultFn)(g_exeBase + 0x6EB470))(v, depot, &a, &c);
            }
            ++*sent;
        }
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] depot_replay SEH fault 0x%08lX", (unsigned long)faultCode);
        return "the steps faulted";
    }
    return nullptr;
}

static DWORD ApplySquareRoadGuarded(U64 world, int index)
{
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        typedef U64 (*SecondRoadFn)(U64, U64, U64);
        ((SecondRoadFn)(g_exeBase + SECOND_ROAD_TOOL_RVA))(world, (U64)(unsigned)index, 1);
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] square_road_replay SEH fault 0x%08lX", (unsigned long)faultCode);
    }
    return faultCode;
}

static const char* ApplySquareRoad(const RouteMsg& m)
{
    U64 world = (U64)World();
    static const unsigned kMenus[3] = MENU_OFFSETS;
    BYTE* down = g_exeBase + DOWN_RVA;
    BYTE* press = g_exeBase + PRESS_RVA;
    BYTE* rpress = g_exeBase + RPRESS_RVA;
    float keptStart[3], keptEnd[3], keptCur[3];
    memcpy(keptStart, (const void*)(world + SECOND_ROAD_SQ_START_OFFSET), 12);
    memcpy(keptEnd, (const void*)(world + SECOND_ROAD_SQ_END_OFFSET), 12);
    memcpy(keptCur, (const void*)(world + CURSOR_POS_OFFSET), 12);
    float* groupYaw = (float*)(g_exeBase + SECOND_ROAD_SQ_YAW_RVA);
    float keptYaw = *groupYaw;
    BYTE keptDown = *down, keptPress = *press, keptRPress = *rpress;
    U64 own428 = Q(world + SELECTED_OFFSET);
    BYTE menus[3];
    for (int i = 0; i < 3; i++) menus[i] = *(BYTE*)(world + kMenus[i]);
    CancelSecondRoadPreviewSegments(world);
    memset(g_standInTool, 0, sizeof(g_standInTool));
    memcpy((void*)(world + SECOND_ROAD_SQ_START_OFFSET), m.posA, 12);
    memcpy((void*)(world + SECOND_ROAD_SQ_END_OFFSET), m.posB, 12);
    memcpy((void*)(world + CURSOR_POS_OFFSET), m.posB, 12);
    if (m.object.list == 1) memcpy(groupYaw, &m.object.check, sizeof(float));
    *(BYTE*)(world + SECOND_ROAD_SQ_DRAG_ACTIVE_OFFSET) = 1;
    *down = 0;
    *press = 0;
    *rpress = 0;
    *(U64*)(world + SELECTED_OFFSET) = own428 ? own428 : (U64)g_standInTool;
    for (int i = 0; i < 3; i++) *(BYTE*)(world + kMenus[i]) = 0;
    DWORD faultCode = 0;
    {
        ScopedRouteBuildMode modeGuard(world, m);
        faultCode = ApplySquareRoadGuarded(world, m.index);
    }
    *groupYaw = keptYaw;
    memcpy((void*)(world + SECOND_ROAD_SQ_START_OFFSET), keptStart, 12);
    memcpy((void*)(world + SECOND_ROAD_SQ_END_OFFSET), keptEnd, 12);
    memcpy((void*)(world + CURSOR_POS_OFFSET), keptCur, 12);
    *(BYTE*)(world + SECOND_ROAD_SQ_DRAG_ACTIVE_OFFSET) = 0;
    *down = keptDown;
    *press = keptPress;
    *rpress = keptRPress;
    *(U64*)(world + SELECTED_OFFSET) = own428;
    for (int i = 0; i < 3; i++) *(BYTE*)(world + kMenus[i]) = menus[i];
    return faultCode ? "the tool faulted" : nullptr;
}

static const char* ApplyGoThere(const RouteMsg& m)
{
    U64 v = Ref_VehicleAt(m.vehicle);
    if (!v) return "the vehicle is gone";
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        alignas(16) BYTE stopObj[0x200] = {};
        typedef void (*InitStopFn)(void*);
        typedef void (*ClearStopsFn)(U64);
        typedef void (*PushPtrFn)(U64, const U64*);
        typedef void (*AddStopFn)(U64, void*);
        typedef void (*DtorSubFn)(void*);
        ((InitStopFn)(g_exeBase + 0x169D80))(stopObj);
        *(void**)(stopObj + 0x190) = g_exeBase + 0xA9F770;
        memcpy((void*)(v + 0x728), m.posA, 12);
        *(U64*)(v + 0x688) = *(U64*)(v + 0x680);
        ((ClearStopsFn)(g_exeBase + 0x21A4A0))(v + 0x638);
        U64 zero = 0;
        ((PushPtrFn)(g_exeBase + 0x054960))(v + 0x680, &zero);
        ((AddStopFn)(g_exeBase + 0x21A5F0))(v + 0x638, stopObj);
        *(int*)(v + 0x698) = 0;
        *(BYTE*)(v + 0xD78) = 1;
        ((DtorSubFn)(g_exeBase + CARGO_HALF_DTOR_RVA))(stopObj + 0xC8);
        ((DtorSubFn)(g_exeBase + CARGO_HALF_DTOR_RVA))(stopObj);
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] go_there replay SEH fault 0x%08lX", (unsigned long)faultCode);
        return "the steps faulted";
    }
    return nullptr;
}

static const char* ApplyBojka(const RouteMsg& m)
{
    U64 world = (U64)World();
    static const unsigned kMenus[3] = MENU_OFFSETS;
    BYTE* press = g_exeBase + PRESS_RVA;
    float keptCur[3];
    memcpy(keptCur, (const void*)(world + 0xF9C), 12);
    BYTE keptPress = *press;
    BYTE menus[3];
    for (int i = 0; i < 3; i++) menus[i] = *(BYTE*)(world + kMenus[i]);
    memcpy((void*)(world + 0xF9C), m.posA, 12);
    *press = 1;
    for (int i = 0; i < 3; i++) *(BYTE*)(world + kMenus[i]) = 0;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        typedef U64 (*BojkaFn)(U64, U64);
        ((BojkaFn)(g_exeBase + 0x3E7610))(world, (U64)(unsigned)m.index);
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
    memcpy((void*)(world + 0xF9C), keptCur, 12);
    *press = keptPress;
    for (int i = 0; i < 3; i++) *(BYTE*)(world + kMenus[i]) = menus[i];
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] bojka_replay SEH fault 0x%08lX", (unsigned long)faultCode);
        return "the tool faulted";
    }
    return nullptr;
}

static U64 FindNetworkNodeByPos(U64 world, const float pos[3], U64* outNet = nullptr)
{
    auto match = [&](U64 n) {
        if (!n) return false;
        float dx = *(float*)(n + 4) - pos[0];
        float dy = *(float*)(n + 8) - pos[1];
        float dz = *(float*)(n + 0xC) - pos[2];
        return dx * dx + dy * dy + dz * dz <= 0.05f;
    };
    auto checkNet = [&](U64 net) -> U64 {
        if (!net) return 0;
        for (U64 p = Q(net + 0x298); p && p < Q(net + 0x2A0); p += 8) {
            U64 n = Q(p);
            if (match(n)) {
                if (outNet) *outNet = net;
                return n;
            }
        }
        for (U64 p = Q(net + 0xAA0); p && p < Q(net + 0xAA8); p += 8) {
            U64 seg = Q(p);
            if (!seg) continue;
            for (int k = 0; k < 2; k++) {
                U64 n = Q(seg + 0x20 + k * 8);
                if (match(n)) {
                    if (outNet) *outNet = net;
                    return n;
                }
            }
        }
        for (U64 p = Q(net + 0x2B0); p && p < Q(net + 0x2B8); p += 8) {
            U64 seg = Q(p);
            if (!seg) continue;
            for (int k = 0; k < 2; k++) {
                U64 n = Q(seg + 0x20 + k * 8);
                if (match(n)) {
                    if (outNet) *outNet = net;
                    return n;
                }
            }
            for (U64 lp = Q(seg + 0xD0); lp && lp < Q(seg + 0xD8); lp += 8) {
                U64 n = Q(lp);
                if (match(n)) {
                    if (outNet) *outNet = net;
                    return n;
                }
            }
        }
        return 0;
    };
    // SOVIET64.exe v1.2.0.9 0x3E8B50/0x3E92C7: world+0x140F0 is an array of 0x50-byte
    // network descriptors whose first qword (+0x00) is the Network* pointer.
    int netCount = *(int*)(world + 0x140EC);
    for (int i = 0; i < netCount && i < 32; i++) {
        U64 n = checkNet(Q(world + 0x140F0 + (U64)i * 0x50));
        if (n) return n;
    }
    static const unsigned kExtraNets[4] = { 0xF840u, 0xF9A8u, 0xFA08u, 0xFAC8u };
    for (unsigned off : kExtraNets) {
        U64 n = checkNet(Q(world + off));
        if (n) return n;
    }
    return 0;
}

unsigned __int64 RouteTools_FindNetworkNodeByPosForTest(unsigned __int64 world, const float pos[3], unsigned __int64* outNet)
{
    if (!world || !pos) return 0;
    return FindNetworkNodeByPos(world, pos, outNet);
}

bool RouteTools_SubmitSmokeJoinHub(const float nodePos[3])
{
    if (!nodePos || !g_exeBase || !Commands_Capturing() || !RouteTools_Ready()) return false;
    U64 world = (U64)World();
    float pos[3] = {};
    U64 foundNode = 0;
    bool joinable = false;
    DiagLog_BeginSafeSeh();
    __try {
        foundNode = FindNetworkNodeByPos(world, nodePos, nullptr);
        if (foundNode) {
            joinable = JoinNodeCanBeJoined(foundNode);
            if (joinable) memcpy(pos, (const void*)(foundNode + 4), 12);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        foundNode = 0;
        joinable = false;
    }
    DiagLog_EndSafeSeh();
    if (!foundNode || !joinable) {
        int eCnt = -1, t0 = -1, t1 = -1;
        U64 d0 = 0, d8 = 0, b8 = 0;
        DiagLog_BeginSafeSeh();
        __try {
            if (foundNode) {
                U64 eb = Q(foundNode + 0x28), ee = Q(foundNode + 0x30);
                eCnt = (eb && ee >= eb) ? (int)((ee - eb) / 8) : 0;
                if (eCnt >= 2) {
                    U64 e0 = Q(eb), e1 = Q(eb + 8);
                    t0 = e0 ? *(int*)(e0 + 0x120) : -2;
                    t1 = e1 ? *(int*)(e1 + 0x120) : -2;
                }
                d0 = Q(foundNode + 0xD0);
                d8 = Q(foundNode + 0xD8);
                b8 = Q(foundNode + 0xB8);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        DiagLog_EndSafeSeh();
        Logf("republicmp  ROUTE: smoke join_hub refused at (%.2f,%.2f,%.2f): node=%llX joinable=%d edges=%d t=%d/%d d0=%llX d8=%llX b8=%llX",
             nodePos[0], nodePos[1], nodePos[2], foundNode, joinable ? 1 : 0, eCnt, t0, t1, d0, d8, b8);
        return false;
    }
    return SubmitPointRouteTool(ROUTE_JOIN_HUB, 1, pos,
                                Tr("объединение узлов сети", "joining network nodes"));
}

bool RouteTools_SubmitSmokeGoThere(unsigned long long veh, const float targetPos[3])
{
    if (!veh || !targetPos || !g_exeBase || !Commands_Capturing() || !RouteTools_Ready()) return false;
    RouteMsg m = {};
    InitRouteMsg(m, ROUTE_GO_THERE, 0);
    memcpy(m.posA, targetPos, 12);
    bool okRef = false;
    DiagLog_BeginSafeSeh();
    __try {
        okRef = Ref_Vehicle(veh, m.vehicle);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        okRef = false;
    }
    DiagLog_EndSafeSeh();
    if (!okRef) return false;
    Commands_Submit(LS_CMD_ROUTE, &m, sizeof(m));
    return true;
}

void RouteTools_ClampTrafficHubActivePhase(void* hub)
{
    if (!hub || !IsCanonicalAlignedPtrX64(hub, alignof(void*))) {
        return;
    }
    DiagLog_BeginSafeSeh();
    __try {
        BYTE* const h = static_cast<BYTE*>(hub);
        const uintptr_t begin = *reinterpret_cast<const uintptr_t*>(h + TRAFFIC_HUB_PHASES_BEGIN_OFF);
        const uintptr_t end   = *reinterpret_cast<const uintptr_t*>(h + TRAFFIC_HUB_PHASES_END_OFF);
        int32_t phaseCount = 0;
        if (begin != 0 && end >= begin &&
            (end - begin) <= static_cast<uintptr_t>(TRAFFIC_HUB_PHASE_STRIDE) * 65536u) {
            phaseCount = static_cast<int32_t>((end - begin) / TRAFFIC_HUB_PHASE_STRIDE);
        }
        if (phaseCount <= 0) {
            *reinterpret_cast<uint8_t*>(h + TRAFFIC_HUB_LIGHTS_ACTIVE_OFF) = 0u;
        }
        const int32_t curIdx = *reinterpret_cast<const int32_t*>(h + TRAFFIC_HUB_CUR_PHASE_IDX_OFF);
        if (curIdx < 0 || curIdx >= phaseCount) {
            *reinterpret_cast<int32_t*>(h + TRAFFIC_HUB_CUR_PHASE_IDX_OFF) = 0;
            *reinterpret_cast<float*>(h + TRAFFIC_HUB_PHASE_TIMER_OFF) = 0.0f;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
    }
    DiagLog_EndSafeSeh();
}

static void SyncJunctionCopyIfOpen(U64 world, U64 liveHub, U64 stopNode, bool remove)
{
    U64 copy = Q(world + TARGET_OFFSET);
    U64 win = Q(world + WINDOW_OFFSET);
    if (!copy || copy == liveHub || !win) return;
    if (Q(win + 0x240) != liveHub || Q(win + 0x270) != copy) return;
    U64 cBeg = Q(copy + 0x88), cEnd = Q(copy + 0x90);
    if (!cBeg || cEnd <= cBeg) return;
    if (remove) {
        if (((cEnd - cBeg) >> 3) >= 2 && NodeInHubVector(stopNode, cBeg, cEnd)) {
            ((void (*)(U64, U64))(g_exeBase + 0x111350))(stopNode, copy + 0x88);
            unsigned char ok = ((unsigned char (*)(U64, U64))(g_exeBase + RVA_TRAFFIC_HUB_UPDATE))(copy, 0);
            RouteTools_ClampTrafficHubActivePhase(reinterpret_cast<void*>(copy));
            *(int*)(win + 0x264) = ok ? 0 : 1;
        }
    } else if (!NodeInHubVector(stopNode, cBeg, cEnd)) {
        ((void (*)(U64, U64, unsigned char))(g_exeBase + 0x23E400))(copy, stopNode, 0);
        unsigned char ok = ((unsigned char (*)(U64, U64))(g_exeBase + RVA_TRAFFIC_HUB_UPDATE))(copy, 0);
        RouteTools_ClampTrafficHubActivePhase(reinterpret_cast<void*>(copy));
        *(int*)(win + 0x264) = ok ? 0 : 1;
    }
}

static void UpdateMatchingHubWindowStatus(U64 world, U64 liveHub, U64 stopNode, bool remove, unsigned char ok)
{
    U64 copy = Q(world + TARGET_OFFSET);
    U64 win = Q(world + WINDOW_OFFSET);
    if (!win) return;
    if (copy == liveHub && Q(win + 0x240) == liveHub) {
        *(int*)(win + 0x264) = ok ? 0 : 1;
        return;
    }
    SyncJunctionCopyIfOpen(world, liveHub, stopNode, remove);
}

static const char* ApplyJoinHubStop(const RouteMsg& m)
{
    U64 world = (U64)World();
    const char* err = nullptr;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        U64 firstNode = FindNetworkNodeByPos(world, m.posA);
        U64 stopNode = FindNetworkNodeByPos(world, m.posB);
        U64 hub = firstNode ? Q(firstNode + 0xC0) : 0;
        if (!hub || !stopNode) {
            err = "the hub or stop is gone";
            __leave;
        }
        U64 beg = Q(hub + 0x88), end = Q(hub + 0x90);
        bool inHub = NodeInHubVector(stopNode, beg, end);
        typedef void (*RemoveFromHubFn)(U64 node, U64 hubVec);
        typedef unsigned char (*UpdateHubFn)(U64 hub, U64 zero);
        typedef unsigned char (*CanJoinHubFn)(U64 hub, U64 node);
        typedef float (*HubDistFn)(U64 hub, U64 node);
        typedef void (*AddToHubFn)(U64 hub, U64 node, unsigned char setOwner);
        if (inHub) {
            if (((end - beg) >> 3) >= 2) {
                ((RemoveFromHubFn)(g_exeBase + 0x111350))(stopNode, hub + 0x88);
                if (Q(stopNode + 0xC0) == hub) *(U64*)(stopNode + 0xC0) = 0;
                unsigned char ok = ((UpdateHubFn)(g_exeBase + RVA_TRAFFIC_HUB_UPDATE))(hub, 0);
                RouteTools_ClampTrafficHubActivePhase(reinterpret_cast<void*>(hub));
                if (m.origin == g_origin) UpdateMatchingHubWindowStatus(world, hub, stopNode, true, ok);
            }
        } else {
            if (IsOtherMultiNodeHub(stopNode, hub)) {
                err = "the stop belongs to another junction";
                __leave;
            }
            if (((CanJoinHubFn)(g_exeBase + 0x240230))(hub, stopNode) &&
                ((HubDistFn)(g_exeBase + 0x240590))(hub, stopNode) <= *(float*)(g_exeBase + 0x951FDC)) {
                U64 oldHub = Q(stopNode + 0xC0);
                if (oldHub && oldHub != hub) {
                    ((RemoveFromHubFn)(g_exeBase + 0x111350))(stopNode, oldHub + 0x88);
                }
                ((AddToHubFn)(g_exeBase + 0x23E400))(hub, stopNode, 1);
                *(U64*)(stopNode + 0xC0) = hub;
                unsigned char ok = ((UpdateHubFn)(g_exeBase + RVA_TRAFFIC_HUB_UPDATE))(hub, 0);
                RouteTools_ClampTrafficHubActivePhase(reinterpret_cast<void*>(hub));
                if (m.origin == g_origin) UpdateMatchingHubWindowStatus(world, hub, stopNode, false, ok);
                *(U64*)(stopNode + 0xC0) = hub;
            }
        }
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        err = "the steps faulted";
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] join_hub_stop_replay SEH fault 0x%08lX", (unsigned long)faultCode);
    }
    return err;
}

static bool IsLoopExtraNode(U64 seg, U64 node)
{
    if (!seg || !node) return false;
    U64 lb = Q(seg + 0xD0), le = Q(seg + 0xD8);
    for (U64 p = lb; p && p < le; p += 8) {
        if (Q(p) == node) return true;
    }
    return false;
}

static void ApplyRoadOrPedJoinNodeUpdates(U64 world, U64 primaryNode, U64 secondaryNode, bool updateSecondary)
{
    if (g_exeBase[0x146570] != 0) {
        ((void (*)(U64, U64, U64))(g_exeBase + 0x146570))(world, primaryNode, secondaryNode);
    }
    if (g_exeBase[0x147BC0] != 0) {
        ((void (*)(U64, U64, U64))(g_exeBase + 0x147BC0))(world, primaryNode, secondaryNode);
    }
    if (g_exeBase[0x59EFA0] != 0) {
        U64 ctx = Q(world + 0x68);
        if (ctx) ((void (*)(U64, U64, U64, U64))(g_exeBase + 0x59EFA0))(ctx, primaryNode, 0, 0);
    }
    if (g_exeBase[0x054960] != 0) {
        U64 tmpNode = primaryNode;
        ((void (*)(U64, U64*))(g_exeBase + 0x054960))(world + 0x12070, &tmpNode);
    }
    if (updateSecondary && secondaryNode && g_exeBase[0x148590] != 0) {
        ((void (*)(U64, U64, U64, unsigned char))(g_exeBase + 0x148590))(world, secondaryNode, 0, 1);
    }
}

static int ResolvePreJoinSiteOwner(U64 e0, U64 e1, const float pos[3], int senderOwner, const char** outSrc)
{
    if (outSrc) *outSrc = "none";
    if (!TwoStates_IsActive()) return 0;
    const U64 edges[2] = { e0, e1 };
    for (U64 edge : edges) {
        U64 sitePtr = 0;
        float bx = 0.0f, bz = 0.0f;
        if (edge && SafeReadPod((const U64*)(edge + 0x138), &sitePtr) && IsPointerLikeX64(sitePtr) &&
            SafeReadPod((const float*)(sitePtr + OBJ_POS_OFFSET), &bx) &&
            SafeReadPod((const float*)(sitePtr + OBJ_POS_OFFSET + 8), &bz) &&
            isfinite(bx) && isfinite(bz)) {
            const int slot = TwoStates_GetBuildingOwnerSlot((const BYTE*)sitePtr);
            if (slot == 1 || slot == 2) {
                if (outSrc) *outSrc = "site";
                return slot;
            }
        }
    }
    for (U64 edge : edges) {
        U64 sitePtr = 0;
        BYTE isPlanned = 0;
        if (edge && SafeReadPod((const U64*)(edge + 0x138), &sitePtr) && sitePtr == 0 &&
            SafeReadPod((const BYTE*)(edge + 0x140), &isPlanned) && isPlanned != 0) {
            const int plannedOwner = RoadSync_GetPlannedSegmentOwner((__int64)edge);
            if (plannedOwner == 1 || plannedOwner == 2) {
                if (outSrc) *outSrc = "planned";
                return plannedOwner;
            }
        }
    }
    if (senderOwner == 1 || senderOwner == 2) {
        if (outSrc) *outSrc = "sender";
        return senderOwner;
    }
    const int zone = TwoStates_GetZoneAt(pos[0], pos[2]);
    if (zone == 1 || zone == 2) {
        if (outSrc) *outSrc = "zone";
        return zone;
    }
    return 0;
}

static void PreserveMergedSiteOwner(U64 net, int preservedOwner, U64* outSitePtr)
{
    if (outSitePtr) *outSitePtr = 0;
    if (!net) return;
    U64 segBeg = 0, segEnd = 0;
    if (!SafeReadPod((const U64*)(net + 0x2B0), &segBeg) ||
        !SafeReadPod((const U64*)(net + 0x2B8), &segEnd) ||
        !segBeg || segEnd <= segBeg) {
        return;
    }
    U64 lastSeg = 0;
    if (!SafeReadPod((const U64*)(segEnd - 8), &lastSeg) || !lastSeg) return;
    U64 sitePtr = 0;
    if (!SafeReadPod((const U64*)(lastSeg + 0x138), &sitePtr)) return;
    if (outSitePtr) *outSitePtr = sitePtr;
    if (!TwoStates_IsActive() || (preservedOwner != 1 && preservedOwner != 2)) return;
    if (sitePtr == 0) {
        BYTE isPlanned = 0;
        if (SafeReadPod((const BYTE*)(lastSeg + 0x140), &isPlanned) && isPlanned != 0) {
            RoadSync_RegisterPlannedSegmentOwner((__int64)lastSeg, preservedOwner);
        }
        return;
    }
    float bx = 0.0f, bz = 0.0f;
    if (IsPointerLikeX64(sitePtr) &&
        SafeReadPod((const float*)(sitePtr + OBJ_POS_OFFSET), &bx) &&
        SafeReadPod((const float*)(sitePtr + OBJ_POS_OFFSET + 8), &bz) &&
        isfinite(bx) && isfinite(bz)) {
        TwoStates_RegisterBuildingOwner(TwoStates_BuildingPosKey(bx, bz), preservedOwner);
    }
}

struct JoinHubOutcome {
    const char* netKind;
    bool joined;
    bool didLoop;
    int owner;
    const char* ownerSrc;
    U64 sitePtr;
};

static const char* ClassifyJoinNetKind(U64 world, U64 net)
{
    if (net == Q(world + 0xF840)) return "road";
    if (net == Q(world + 0xFA08)) return "ped";
    if (net == Q(world + 0xF9A8)) return "rail";
    return "other";
}

static const char* ApplyJoinHubSinglePass(U64 world, const float pos[3], int senderOwner,
                                          bool* outDidLoopRemove, JoinHubOutcome* outOutcome)
{
    if (outDidLoopRemove) *outDidLoopRemove = false;
    U64 net = 0;
    U64 node = FindNetworkNodeByPos(world, pos, &net);
    if (!node || !net) return "the node is gone";
    if (!JoinNodeCanBeJoined(node)) return "node cannot be joined";
    if (outOutcome) outOutcome->netKind = ClassifyJoinNetKind(world, net);
    U64 eBeg = Q(node + 0x28);
    U64 e0 = Q(eBeg), e1 = Q(eBeg + 8);
    int idx0 = -1, idx1 = -1;
    U64 nBeg = Q(net + 0x2B0), nEnd = Q(net + 0x2B8);
    for (U64 p = nBeg; p && p < nEnd; p += 8) {
        int idx = (int)((p - nBeg) / 8);
        if (Q(p) == e0) idx0 = idx;
        if (Q(p) == e1) idx1 = idx;
    }
    if (idx0 < 0 || idx1 < 0) return "edges not found in network";

    // Loop / intermediate segment node (0x3E93AC..0x3E93E1): remove loop segment.
    if (idx0 == idx1) {
        if (!IsLoopExtraNode(e0, node)) return "node joins identical non-loop edge";
        typedef void (*RemoveLoopSegFn)(U64 netPtr, U64 seg);
        if (g_exeBase[0x567A10] != 0) ((RemoveLoopSegFn)(g_exeBase + 0x567A10))(net, e0);
        if (outDidLoopRemove) *outDidLoopRemove = true;
        if (outOutcome) outOutcome->didLoop = true;
        return nullptr;
    }

    int lo = idx0 < idx1 ? idx0 : idx1;
    int hi = idx0 < idx1 ? idx1 : idx0;
    const char* ownerSrc = "none";
    const int preservedOwner = ResolvePreJoinSiteOwner(e0, e1, pos, senderOwner, &ownerSrc);
    if (outOutcome) {
        outOutcome->owner = preservedOwner;
        outOutcome->ownerSrc = ownerSrc;
    }
    typedef unsigned char (*JoinEdgesFn)(U64 netPtr, int firstIdx, int secondIdx, unsigned char zero);

    // Exact match to SOVIET64.exe v1.2.0.9 0x3E93E6..0x3E9593:
    // Road (0xF840) / Pedestrian (0xFA08) vs Rail (0xF9A8) vs all other networks.
    const bool isRoadOrPed = (net == Q(world + 0xF840)) || (net == Q(world + 0xFA08));
    if (isRoadOrPed) {
        unsigned char joined = (g_exeBase[0x564AF0] != 0)
            ? ((JoinEdgesFn)(g_exeBase + 0x564AF0))(net, lo, hi, 0) : 0;
        if (joined) {
            U64 mergedSite = 0;
            PreserveMergedSiteOwner(net, preservedOwner, &mergedSite);
            if (outOutcome) {
                outOutcome->joined = true;
                outOutcome->sitePtr = mergedSite;
            }
            U64 segBeg = Q(net + 0x2B0), segEnd = Q(net + 0x2B8);
            if (segBeg && segEnd > segBeg) {
                U64 lastSeg = Q(segEnd - 8);
                U64 nodeA = lastSeg ? Q(lastSeg + 0x20) : 0;
                U64 nodeB = lastSeg ? Q(lastSeg + 0x28) : 0;
                if (g_exeBase[0x577D90] != 0) ((void (*)(U64))(g_exeBase + 0x577D90))(net);
                ApplyRoadOrPedJoinNodeUpdates(world, nodeA, nodeB, true);
            }
            if (g_exeBase[0x577D90] != 0) ((void (*)(U64))(g_exeBase + 0x577D90))(net);
        } else {
            ApplyRoadOrPedJoinNodeUpdates(world, node, 0, false);
            if (g_exeBase[0x577D90] != 0) ((void (*)(U64))(g_exeBase + 0x577D90))(net);
        }
        return nullptr;
    }

    unsigned char joined = (g_exeBase[0x564AF0] != 0)
        ? ((JoinEdgesFn)(g_exeBase + 0x564AF0))(net, lo, hi, 0) : 0;
    if (joined) {
        U64 mergedSite = 0;
        PreserveMergedSiteOwner(net, preservedOwner, &mergedSite);
        if (outOutcome) {
            outOutcome->joined = true;
            outOutcome->sitePtr = mergedSite;
        }
    }
    if (net == Q(world + 0xF9A8) && g_exeBase[0x577A10] != 0) {
        ((void (*)(U64))(g_exeBase + 0x577A10))(Q(world + 0xF9A8));
    }
    return nullptr;
}

static const char* ApplyJoinHubGuarded(U64 world, const RouteMsg& m, int senderOwner)
{
    const char* err = nullptr;
    DWORD faultCode = 0;
    JoinHubOutcome outcome = { "other", false, false, 0, "none", 0 };
    DiagLog_BeginSafeSeh();
    __try {
        bool didLoopRemove = false;
        err = ApplyJoinHubSinglePass(world, m.posA, senderOwner, &didLoopRemove, &outcome);
        // 0x3E93CC..0x3E93DC: when invoked with a2 != 0 and a loop segment was removed,
        // the game runs one recursive pass (a2 = 0) to join any remaining seam at the same point.
        if (!err && didLoopRemove && m.index != 0) {
            bool secondLoop = false;
            JoinHubOutcome secondOutcome = outcome;
            if (ApplyJoinHubSinglePass(world, m.posA, senderOwner, &secondLoop, &secondOutcome) == nullptr) {
                secondOutcome.didLoop = true;
                outcome = secondOutcome;
            }
        }
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        err = "the steps faulted";
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] join_hub replay SEH fault 0x%08lX at (%.1f,%.1f,%.1f)",
                       (unsigned long)faultCode, m.posA[0], m.posA[1], m.posA[2]);
    } else if (!err) {
        int bmod[4] = {};
        BYTE autoVal = 0;
        (void)SafeReadPod((const int*)(world + BUILD_MODE_RUB_OFFSET), &bmod[0]);
        (void)SafeReadPod((const int*)(world + BUILD_MODE_USD_OFFSET), &bmod[1]);
        (void)SafeReadPod((const int*)(world + BUILD_MODE_B00_OFFSET), &bmod[2]);
        (void)SafeReadPod((const int*)(world + BUILD_MODE_B04_OFFSET), &bmod[3]);
        (void)SafeReadPod((const BYTE*)(world + WORLD_AUTO_SEARCH_OFFICES_OFFSET), &autoVal);
        DiagLog_Printf("INFO",
                       "[ROUTE] join_hub net=%s joined=%d loop=%d bmod=%d/%d/%d/%d auto=%u owner=%d(src=%s) site=%llX pos=(%.1f,%.1f)",
                       outcome.netKind, outcome.joined ? 1 : 0, outcome.didLoop ? 1 : 0,
                       bmod[0], bmod[1], bmod[2], bmod[3], autoVal ? 1u : 0u,
                       outcome.owner, outcome.ownerSrc, (unsigned long long)outcome.sitePtr,
                       m.posA[0], m.posA[2]);
    }
    return err;
}

static const char* ApplyJoinHub(const RouteMsg& m)
{
    U64 world = (U64)World();
    const int senderOwner = (m.vehicle.check == kRouteAutoSearchMagic) ? m.vehicle.place : 0;
    // Temporarily mirror sender's BuildMode (world+0xB20..0xB2C) and autoSearchOffices (world+0xC838)
    // because JoinEdges (0x564AF0 -> 0x2F68C0 -> 0x2F6960) initializes a merged construction site's
    // paidRub/paidUsd (+0x608/+0x609) and auto-start (+0x879) from those world globals.
    ScopedRouteBuildMode modeGuard(world, m);
    return ApplyJoinHubGuarded(world, m, senderOwner);
}

static bool IsBuildingReadyForWorkerRelocate(U64 bld)
{
    float progress = 0.0f;
    unsigned char isDemolishing = 1u;
    if (!SafeReadPod((const float*)(bld + BLD_PROGRESS_OFFSET), &progress) ||
        !SafeReadPod((const unsigned char*)(bld + BLD_IS_DEMOLITION_SITE_OFFSET), &isDemolishing)) {
        return false;
    }
    return (progress >= 1.0f) && (isDemolishing == 0);
}

static const char* ApplyWorkerRelocate(const RouteMsg& m)
{
    U64 world = (U64)World();
    U64 srcBld = Ref_BuildingAt(m.object), dstBld = Ref_BuildingAt(m.building);
    if (!srcBld || !dstBld) return "a building is gone";
    if (!IsBuildingReadyForWorkerRelocate(srcBld) || !IsBuildingReadyForWorkerRelocate(dstBld)) {
        return "building under construction or demolishing";
    }
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        U64 cBeg = Q(dstBld + 0xBC0), cEnd = Q(dstBld + 0xBC8);
        int currentIndependent = 0;
        for (U64 p = cBeg; p && p < cEnd; p += 8) {
            U64 cit = Q(p);
            if (cit && Q(cit + 0xC8) == 0) currentIndependent++;
        }
        U64 slot0 = Q(dstBld + 0x970);
        int freeCap = slot0 ? (int)(*(float*)(slot0 + 0x8C) - (float)currentIndependent) : 0;
        int maxStep = (m.index == 1) ? 5 : 10;
        int limit = freeCap < maxStep ? freeCap : maxStep;
        if (m.index == 2) {
            typedef void (*RelocInmateFn)(U64 world, U64 inmateCitizen, U64 dstBld);
            U64 iBeg = Q(srcBld + 0xBD8), iEnd = Q(srcBld + 0xBE0);
            int count = (iBeg && iEnd >= iBeg) ? (int)((iEnd - iBeg) >> 3) : 0;
            if (count > 0) {
                int idx = (int)(((unsigned)(*(int*)srcBld + *(int*)dstBld)) % (unsigned)count);
                int moved = 0, attempts = 0;
                while (moved < 5) {
                    iBeg = Q(srcBld + 0xBD8);
                    iEnd = Q(srcBld + 0xBE0);
                    int curCount = (iBeg && iEnd >= iBeg) ? (int)((iEnd - iBeg) >> 3) : 0;
                    if (curCount <= 0 || attempts >= curCount) break;
                    if (idx >= curCount) idx = 0;
                    U64 inmate = Q(iBeg + (U64)idx * 8);
                    if (inmate) ((RelocInmateFn)(g_exeBase + 0x87E180))(world, inmate, dstBld);
                    moved++;
                    attempts++;
                    U64 newBeg = Q(srcBld + 0xBD8), newEnd = Q(srcBld + 0xBE0);
                    int newCount = (newBeg && newEnd >= newBeg) ? (int)((newEnd - newBeg) >> 3) : 0;
                    if (newCount >= curCount) idx = (idx + 1) % (newCount > 0 ? newCount : 1);
                }
            }
        } else if (limit > 0) {
            typedef unsigned char (*RelocWorkerFn)(U64 world, U64 src, U64 dst, unsigned char testOnly, unsigned char onlyEducated);
            unsigned char edu = (m.index == 1) ? 1 : 0;
            for (int i = 0; i < limit; i++)
                ((RelocWorkerFn)(g_exeBase + 0x87DDD0))(world, srcBld, dstBld, 0, edu);
        }
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] worker_relocate_replay SEH fault 0x%08lX", (unsigned long)faultCode);
        return "the steps faulted";
    }
    return nullptr;
}

static const char* ApplyVehicleCopy(const RouteMsg& m)
{
    U64 world = (U64)World();
    U64 srcVeh = Ref_VehicleAt(m.object), dstVeh = Ref_VehicleAt(m.vehicle);
    if (!srcVeh || !dstVeh) return "a vehicle is gone";
    if (srcVeh == dstVeh) {
        DiagLog_Printf("INFO", "[ROUTE] veh_copy src=#%d dst=#%d n=0 depotStop=0 self=1",
                       m.object.place, m.vehicle.place);
        return nullptr;
    }
    DWORD faultCode = 0;
    U64 copiedN = 0;
    U64 savedDepotStop = 0;
    DiagLog_BeginSafeSeh();
    __try {
        // Exact match to SOVIET64.exe v1.2.0.9 VehicleCopyTool (0x2CD416..0x2CDA56):
        // 0x219C00 = vector<void*>::resize(dst+0x680, n)
        // 0x46ED00 = vector<CargoRec>::resize(dst+0x638, n)
        // 0x6AF210 = InitStopDefaults(dstVeh, &dstStops[i])
        // 0x1FBA40 = CargoHalf::operator=(dstHalf, srcHalf)
        typedef void (*ResizePtrVecFn)(U64 vec680, U64 count);
        typedef void (*ResizeStopVecFn)(U64 vec638, U64 count);
        typedef void (*InitStopDefFn)(U64 veh, U64 stopRec);
        typedef void (*CopyHalfFn)(U64 dstHalf, U64 srcHalf);
        typedef void (*PushPtrFn)(U64 vec, const U64* ptr);
        typedef void (*InitStopObjFn)(void*);
        typedef void (*AddStopObjFn)(U64 vec638, void* stopObj);
        typedef void (*DtorHalfFn)(void*);

        if (*(BYTE*)(dstVeh + 0x5FD)) {
            U64 dBeg = Q(dstVeh + 0x680), dEnd = Q(dstVeh + 0x688);
            if (dBeg && dEnd > dBeg) savedDepotStop = Q(dEnd - 8);
        }

        U64 sBeg = Q(srcVeh + 0x680), sEnd = Q(srcVeh + 0x688);
        U64 n = (sBeg && sEnd >= sBeg) ? ((sEnd - sBeg) >> 3) : 0;
        U64 sRecBeg = Q(srcVeh + 0x638), sRecEnd = Q(srcVeh + 0x640);
        U64 nRec = (sRecBeg && sRecEnd >= sRecBeg) ? ((sRecEnd - sRecBeg) / 0x198ULL) : 0;
        if (nRec < n) n = nRec;
        if (*(BYTE*)(srcVeh + 0x5FD) && n > 0) n--;
        copiedN = n;

        ((ResizePtrVecFn)(g_exeBase + 0x219C00))(dstVeh + 0x680, n);
        ((ResizeStopVecFn)(g_exeBase + 0x46ED00))(dstVeh + 0x638, n);
        for (U64 i = 0; i < n; i++) {
            *(U64*)(Q(dstVeh + 0x680) + i * 8) = Q(Q(srcVeh + 0x680) + i * 8);
            U64 dstRec = Q(dstVeh + 0x638) + i * 0x198;
            U64 srcRec = Q(srcVeh + 0x638) + i * 0x198;
            ((InitStopDefFn)(g_exeBase + 0x6AF210))(dstVeh, dstRec);
            ((CopyHalfFn)(g_exeBase + 0x1FBA40))(dstRec, srcRec);
            ((CopyHalfFn)(g_exeBase + 0x1FBA40))(dstRec + 0xC8, srcRec + 0xC8);
            *(U64*)(dstRec + 0x190) = Q(srcRec + 0x190);
        }
        if (*(int*)(dstVeh + 0x698) >= (int)n) {
            *(int*)(dstVeh + 0x698) = (int)n - 1;
        }
        if (savedDepotStop != 0) {
            *(BYTE*)(dstVeh + 0x5FD) = 1;
            *(U64*)(dstVeh + 0x5E8) = 0;
            ((PushPtrFn)(g_exeBase + 0x054960))(dstVeh + 0x680, &savedDepotStop);
            alignas(16) BYTE stopObj[0x200] = {};
            ((InitStopObjFn)(g_exeBase + 0x169D80))(stopObj);
            *(U64*)(stopObj + 0x190) = 0;
            ((AddStopObjFn)(g_exeBase + 0x21A5F0))(dstVeh + 0x638, stopObj);
            U64 dBeg = Q(dstVeh + 0x680), dEnd = Q(dstVeh + 0x688);
            U64 dCount = (dBeg && dEnd >= dBeg) ? ((dEnd - dBeg) >> 3) : 0;
            *(int*)(dstVeh + 0x698) = (int)dCount - 1;
            *(BYTE*)(dstVeh + 0xD78) = 1;
            *(BYTE*)(dstVeh + 0xD79) = 1;
            ((DtorHalfFn)(g_exeBase + CARGO_HALF_DTOR_RVA))(stopObj + 0xC8);
            ((DtorHalfFn)(g_exeBase + CARGO_HALF_DTOR_RVA))(stopObj);
        } else {
            *(BYTE*)(dstVeh + 0x5FD) = 0;
        }
        U64 lines = Q(world + LINES_OFFSET);
        if (lines) ((LinePutFn)(g_exeBase + LINE_PUT))(lines, Q(srcVeh + 0x650), dstVeh, 0, 0);
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] vehicle_copy replay SEH fault 0x%08lX", (unsigned long)faultCode);
        return "the steps faulted";
    }
    DiagLog_Printf("INFO", "[ROUTE] veh_copy src=#%d dst=#%d n=%llu depotStop=%d self=0",
                   m.object.place, m.vehicle.place, (unsigned long long)copiedN, savedDepotStop != 0 ? 1 : 0);
    return nullptr;
}

static const char* ApplyVehicleReplace(const RouteMsg& m)
{
    U64 world = (U64)World();
    U64 srcVeh = Ref_VehicleAt(m.object);
    if (!srcVeh) return "the source vehicle is gone";
    int oldOwner = TwoStates_GetVehicleOwner(*(const int*)(srcVeh + VEH_ID_OFFSET), (const BYTE*)srcVeh);
    const char* err = nullptr;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        if (m.index == 0) {
            U64 dstVeh = Ref_VehicleAt(m.vehicle);
            if (!dstVeh) {
                err = "the target vehicle is gone";
                __leave;
            }
            typedef unsigned char (*CanReplaceVehFn)(U64 world, U64 src, U64 dst, U64 zero);
            typedef unsigned char (*DoReplaceVehFn)(U64 world, U64 src, U64 dst, unsigned char one);
            if (((CanReplaceVehFn)(g_exeBase + 0x1C33C0))(world, srcVeh, dstVeh, 0)) {
                const unsigned char repOk = ((DoReplaceVehFn)(g_exeBase + 0x1C3780))(world, srcVeh, dstVeh, 1);
                if (repOk && (oldOwner == 1 || oldOwner == 2)) {
                    TwoStates_RegisterVehiclePtrOwner((const BYTE*)dstVeh, oldOwner);
                }
            }
        } else {
            U64 dstBld = Ref_BuildingAt(m.building);
            if (!dstBld) {
                err = "the target building is gone";
                __leave;
            }
            typedef unsigned char (*DoReplaceBldFn)(U64 world, U64 src, U64 dst);
            int vehBefore = g_exeBase ? (int)SafeCountStdVector(g_exeBase + VEC_VEHICLES_BEGIN_RVA, sizeof(void*)) : 0;
            const unsigned char repOk = ((DoReplaceBldFn)(g_exeBase + 0x1C3A50))(world, srcVeh, dstBld);
            int vehAfter = g_exeBase ? (int)SafeCountStdVector(g_exeBase + VEC_VEHICLES_BEGIN_RVA, sizeof(void*)) : 0;
            if (repOk && vehAfter > vehBefore && (oldOwner == 1 || oldOwner == 2) && g_exeBase) {
                BYTE** v = *(BYTE***)(g_exeBase + VEC_VEHICLES_BEGIN_RVA);
                for (int i = vehBefore; v && i < vehAfter; ++i) {
                    if (v[i]) TwoStates_RegisterVehiclePtrOwner(v[i], oldOwner);
                }
            }
        }
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        err = "the steps faulted";
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] vehicle_replace_replay SEH fault 0x%08lX", (unsigned long)faultCode);
    }
    return err;
}

static const char* ApplyVehicleReplaceAuto(const RouteMsg& m)
{
    U64 world = (U64)World();
    U64 dstVeh = Ref_VehicleAt(m.vehicle);
    if (!dstVeh) return "the vehicle is gone";
    const char* err = nullptr;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        U64 mgr = Q(world + 0xD4E0);
        if (!mgr) {
            err = "no auto-replace manager";
            __leave;
        }
        typedef unsigned char (*AutoRepFn)(U64 mgr, U64 veh);
        if (((AutoRepFn)(g_exeBase + 0x63BEE0))(mgr, dstVeh)) {
            U64 beg = Q(mgr + 0x40), end = Q(mgr + 0x48);
            bool found = false;
            for (U64 p = beg; p && p < end; p += 8)
                if (Q(p) == dstVeh) {
                    found = true;
                    break;
                }
            if (!found) {
                typedef void (*PushPtrFn)(U64 vec, const U64* ptr);
                ((PushPtrFn)(g_exeBase + 0x054960))(mgr + 0x40, &dstVeh);
            }
            *(BYTE*)(dstVeh + 0x1BC4) = 1;
        }
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        err = "the steps faulted";
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] vehicle_replace_auto_replay SEH fault 0x%08lX", (unsigned long)faultCode);
    }
    return err;
}

static const char* ApplyVehicleToVehicle(const RouteMsg& m)
{
    U64 world = (U64)World();
    U64 srcVeh = Ref_VehicleAt(m.object), dstVeh = Ref_VehicleAt(m.vehicle);
    if (!srcVeh || !dstVeh) return "a vehicle is gone";
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        typedef unsigned char (*LoadVehOntoVehFn)(U64 dst, U64 src, unsigned char one);
        if (((LoadVehOntoVehFn)(g_exeBase + 0x6BCDE0))(dstVeh, srcVeh, 1) && m.origin == g_origin) {
            *(U64*)(world + SELECTED_OFFSET) = 0;
            *(BYTE*)(world + 0xFEC) = 1;
        }
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] vehicle_to_vehicle_replay SEH fault 0x%08lX", (unsigned long)faultCode);
        return "the steps faulted";
    }
    return nullptr;
}

static const char* ApplyVehicleSendConstr(const RouteMsg& m)
{
    U64 world = (U64)World();
    U64 r15 = Ref_VehicleAt(m.object);
    U64 r13 = Ref_BuildingAt(m.building);
    if (!r15 || !r13) return "the vehicle or building is gone";
    const char* err = nullptr;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        U64 r12 = Q(r15 + 0x4F0);
        if (!r12) {
            err = "no construction office";
            __leave;
        }
        U64 vtype = Q(r15 + 0x1748);
        bool isMechanism = vtype && *(int*)(vtype + 0x8650) == 0x12;
        bool zeroSpeed = vtype && *(float*)(vtype + 0x8674) <= 0.0f;
        U64 carrier = 0;
        if (isMechanism || zeroSpeed) {
            U64 vec[3] = {};
            typedef void* (*CollectCarriersFn)(U64 world, U64* vec, U64 list, unsigned char one);
            typedef U64 (*PickCarrierFn)(U64 world, U64 veh, void* vec, unsigned char one);
            typedef void (*FreeVecFn)(U64 ptr, U64 count, U64 elemSize);
            void* vptr = ((CollectCarriersFn)(g_exeBase + 0x16DD70))(world, vec, r12 + 0xC70, 1);
            carrier = ((PickCarrierFn)(g_exeBase + 0x16E630))(world, r15, vptr, 1);
            if (vec[0]) ((FreeVecFn)(g_exeBase + RVA_STD_DEALLOCATE))(vec[0], (vec[2] - vec[0]) >> 3, 8);
        }
        if (r13 == r12) {
            bool done = false;
            if (!zeroSpeed) {
                if (((unsigned char (*)(U64, U64))(g_exeBase + 0x41EC10))(world, r15)) done = true;
                else if (isMechanism && ((unsigned char (*)(U64, U64, U64, U64))(g_exeBase + 0x169C30))(world, r15, carrier, r12))
                    done = true;
            } else {
                if (((unsigned char (*)(U64, U64, U64, U64))(g_exeBase + 0x169C30))(world, r15, carrier, r12)) done = true;
            }
            if (!done)
                ((void (*)(U64, U64, U64, U64, unsigned char, unsigned char))(g_exeBase + 0x41F0F0))(world, r15, 0, 0, 1, 1);
            if (m.origin == g_origin) *(U64*)(world + TARGET_OFFSET) = 0;
        } else {
            alignas(16) BYTE info[64] = {};
            typedef void* (*SiteInfoFn)(U64 world, void* out, U64 veh, U64 office, U64 site, int idx, int* idxOut);
            void* res = ((SiteInfoFn)(g_exeBase + 0x168900))(world, info, r15, r12, r13, m.index, nullptr);
            alignas(16) BYTE req[64] = {};
            memcpy(req, res, 64);
            U64 r14_site = *(U64*)(req + 0);
            U64 r11_veh = *(U64*)(req + 0x10);
            U64 rbx_host = r11_veh ? Q(r11_veh + VEH_LINK_PTR_OFFSET) : 0;
            bool ok = false;
            if (rbx_host) {
                if (r14_site && ((unsigned char (*)(U64, U64))(g_exeBase + 0x111440))(r11_veh, rbx_host + 0x488)) {
                    *(int*)(r11_veh + 0x50C) = 8;
                    *(int*)(rbx_host + 0x50C) = 8;
                    ((void (*)(U64, unsigned char))(g_exeBase + 0x6AF020))(rbx_host, 1);
                    ((void (*)(U64, U64, int, U64))(g_exeBase + 0x6AFAC0))(rbx_host, r14_site, -1, 0);
                    *(int*)(rbx_host + 0x698) = 0;
                    *(BYTE*)(rbx_host + 0xD78) = 1;
                    ok = true;
                }
            } else if (r11_veh) {
                bool sentViaCarrier = false;
                if (isMechanism || zeroSpeed) {
                    if (carrier && Q(r11_veh + 0x4F8) == Q(r11_veh + 0x4F0) && Q(r11_veh + 0x4F0) == Q(carrier + 0x4F0)) {
                        *(U64*)(req + 0x18) = carrier;
                    } else {
                        sentViaCarrier =
                            ((unsigned char (*)(U64, U64, U64, U64))(g_exeBase + 0x169C30))(world, r11_veh, carrier, r14_site) != 0;
                    }
                }
                if (isMechanism && sentViaCarrier) {
                    ok = true;
                } else {
                    ok = ((unsigned char (*)(U64, void*, U64))(g_exeBase + 0x169440))(world, req, r12) != 0;
                }
            }
            if (ok && m.origin == g_origin) *(U64*)(world + TARGET_OFFSET) = 0;
        }
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        err = "the steps faulted";
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[ROUTE] vehicle_send_constr_replay SEH fault 0x%08lX", (unsigned long)faultCode);
    }
    return err;
}

bool RouteTools_ApplyCommand(const void* data, size_t size)
{
    if (!RouteTools_Ready()) return false;
    if (size == sizeof(DepotMsg) && *(const unsigned*)data == ROUTE_DEPOT) {
        DepotMsg d;
        memcpy(&d, data, sizeof(d));
        unsigned sent = 0;
        const char* why = ApplyDepot(d, &sent);
        Logf("republicmp  ROUTE: %s (%u listed, %u sent): %s", KindText(ROUTE_DEPOT), d.count, sent, why ? why : "done");
        return why == nullptr;
    }
    if (size != sizeof(RouteMsg)) return false;
    RouteMsg m;
    memcpy(&m, data, sizeof(m));
    const char* why = nullptr;
    char detail[64] = "";
    if (m.kind == ROUTE_VEHICLE_STOP || m.kind == ROUTE_LINE_STOP) {
        int used = 0;
        why = ApplyStop(m, &used);
        if (!why && !used) why = "the tool did not pick";
        _snprintf_s(detail, sizeof(detail), _TRUNCATE, ", stop index %d", m.index);
    } else if (m.kind == ROUTE_LINE_COPY) {
        int result = -1;
        why = ApplyLineCopy(m, &result);
        if (!why && result != -1) _snprintf_s(detail, sizeof(detail), _TRUNCATE, " - refused by the game (%d)", result);
    } else if (m.kind == ROUTE_SQUARE_ROAD) {
        why = ApplySquareRoad(m);
    } else if (m.kind == ROUTE_GO_THERE) {
        why = ApplyGoThere(m);
    } else if (m.kind == ROUTE_BOJKA) {
        why = ApplyBojka(m);
    } else if (m.kind == ROUTE_JOIN_HUB_STOP) {
        why = ApplyJoinHubStop(m);
    } else if (m.kind == ROUTE_JOIN_HUB) {
        why = ApplyJoinHub(m);
    } else if (m.kind == ROUTE_WORKER_RELOCATE) {
        why = ApplyWorkerRelocate(m);
    } else if (m.kind == ROUTE_VEHICLE_COPY) {
        why = ApplyVehicleCopy(m);
    } else if (m.kind == ROUTE_VEHICLE_REPLACE) {
        why = ApplyVehicleReplace(m);
    } else if (m.kind == ROUTE_VEHICLE_REPLACE_AUTO) {
        why = ApplyVehicleReplaceAuto(m);
    } else if (m.kind == ROUTE_VEHICLE_TO_VEHICLE) {
        why = ApplyVehicleToVehicle(m);
    } else if (m.kind == ROUTE_VEHICLE_SEND_CONSTR) {
        why = ApplyVehicleSendConstr(m);
    } else {
        why = "unknown kind";
    }
    Logf("republicmp  ROUTE: %s%s%s: %s", KindText(m.kind), detail, m.origin == g_origin ? " (this PC)" : "",
         why ? why : "done");
    return why == nullptr;
}

static bool SubmitSmokeRouteObjectBuilding(unsigned kind, int index, bool objectIsVeh,
                                           unsigned long long objPtr, unsigned long long bldPtr)
{
    if (!g_exeBase || !RouteTools_Ready() || !Commands_Capturing() ||
        !IsPointerLikeX64(objPtr) || !IsPointerLikeX64(bldPtr)) {
        return false;
    }
    RouteMsg m = {};
    InitRouteMsg(m, kind, index, false);
    const bool objOk = objectIsVeh ? Ref_Vehicle(objPtr, m.object) : Ref_Building(objPtr, m.object);
    if (!objOk || !Ref_Building(bldPtr, m.building)) {
        return false;
    }
    Commands_Submit(LS_CMD_ROUTE, &m, sizeof(m));
    return true;
}

bool RouteTools_SubmitSmokeWorkerRelocate(unsigned long long srcBldPtr, unsigned long long dstBldPtr, int mode)
{
    return SubmitSmokeRouteObjectBuilding(ROUTE_WORKER_RELOCATE, mode, false, srcBldPtr, dstBldPtr);
}

bool RouteTools_SubmitSmokeVehicleCopy(unsigned long long srcVehPtr, unsigned long long dstVehPtr)
{
    if (!g_exeBase || !RouteTools_Ready() || !Commands_Capturing() ||
        !IsPointerLikeX64(srcVehPtr) || !IsPointerLikeX64(dstVehPtr) || srcVehPtr == dstVehPtr) {
        return false;
    }
    RouteMsg m = {};
    InitRouteMsg(m, ROUTE_VEHICLE_COPY, 0, false);
    if (!Ref_Vehicle(srcVehPtr, m.object) || !Ref_Vehicle(dstVehPtr, m.vehicle)) {
        return false;
    }
    Commands_Submit(LS_CMD_ROUTE, &m, sizeof(m));
    return true;
}

bool RouteTools_SubmitSmokeVehicleReplace(unsigned long long srcVehPtr, unsigned long long dstObjPtr,
                                          bool targetIsBuilding)
{
    if (!g_exeBase || !RouteTools_Ready() || !Commands_Capturing() ||
        !IsPointerLikeX64(srcVehPtr) || !IsPointerLikeX64(dstObjPtr)) {
        return false;
    }
    RouteMsg m = {};
    InitRouteMsg(m, ROUTE_VEHICLE_REPLACE, targetIsBuilding ? 1 : 0, false);
    if (!Ref_Vehicle(srcVehPtr, m.object)) return false;
    if (targetIsBuilding) {
        if (!Ref_Building(dstObjPtr, m.building)) return false;
    } else {
        if (srcVehPtr == dstObjPtr || !Ref_Vehicle(dstObjPtr, m.vehicle)) return false;
    }
    Commands_Submit(LS_CMD_ROUTE, &m, sizeof(m));
    return true;
}

bool RouteTools_SubmitSmokeAddVehicleStop(unsigned long long vehPtr, unsigned long long bldPtr, int stopIndex)
{
    return SubmitSmokeRouteObjectBuilding(ROUTE_VEHICLE_STOP, stopIndex, true, vehPtr, bldPtr);
}
