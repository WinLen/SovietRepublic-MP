// SPDX-License-Identifier: GPL-3.0-only
// See build_sync.h for the overall design.
#include "build_sync.h"
#include "../../transport/network.h"
#include "../local_builds.h" // g_origUniversal, LocalBuilds_Begin/EndBuildingPlacement
#include "../terrain/terrain_sync.h"            // TerrainSync_Begin/EndForeignReplay, fence
#include "demolish_hook.h" // DemolishHook_CallOriginal
#include "placement_collision.h"
#include "../../session/game_speed.h"    // GameSpeed_OnRemote
#include "../../session/save_sync.h"               // SaveSync_OnResyncAnnounced
#include "../../session/mod_sync.h"                // ModSync_CheckBuildingTypeAllowed
#include "../../determinism/determinism.h"         // Determinism_SessionRunning
#include "../../session/money.h"         // Money_OnRemote
#include "../../session/settings_sync.h"           // SettingsSync_ClickedRecently
#include "../view_list_scope.h"
#include "../replay_menus.h"
#include "../../ui/debug_log.h"
#include "../../ui/sync_block.h"
#include "../../ui/lang.h"
#include "../../game/input_block.h"
#include "../../lockstep/brush_tools.h"
#include "../../session/two_states.h"
#include "../../core/safe_mem.h"
#include "../../core/engine_rva.h"
#include <vector>
#include <memory>
#include <unordered_map>
#include <algorithm>
#include <stdio.h>
#include <stdarg.h>
#include <math.h>

#pragma comment(lib, "User32.lib")

// ---------------------------------------------------------------------------
// Engine addresses and offsets
// ---------------------------------------------------------------------------

#ifndef UNIVERSAL_THIS_RVA
#define UNIVERSAL_THIS_RVA 0xA1EF20      // placement god-object (thisPtr)
#endif
#ifndef ACTIVE_C3D_CAMERA_PTR_RVA
#define ACTIVE_C3D_CAMERA_PTR_RVA 0xA34DD0u
#endif
#ifndef C3D_CAMERA_POS_OFFSET
#define C3D_CAMERA_POS_OFFSET 0x0080u
#endif
#ifndef TIMER_RVA
#define TIMER_RVA 0xA1EEF0u
#endif
#ifndef VEC_BUILDINGS_BEGIN_RVA
#define VEC_BUILDINGS_BEGIN_RVA 0xA30AD8 // city buildings vector
#define VEC_BUILDINGS_END_RVA 0xA30AE0
#endif
#ifndef VEC_CONSTRUCTIONS_BEGIN_RVA
#define VEC_CONSTRUCTIONS_BEGIN_RVA 0xA30BF8 // unfinished / demolition sites vector (thisPtr+0x11c28)
#define VEC_CONSTRUCTIONS_END_RVA 0xA30C00
#endif
#define OBJ_TYPE_OFFSET 0x318            // building type record
#define OBJ_PAY_RUB_OFFSET 0x608         // byte: finish construction with rubles
#define OBJ_PAY_USD_OFFSET 0x609         // byte: finish construction with dollars
#define SET_PAY_RVA 0x178E80             // FUN_140160550(this, building, rub, usd): sets both, then RESUME
#define OBJ_PROGRESS_OFFSET 0x604        // float: construction progress, 0..1
#define OBJ_STOPPED_OFFSET 0x879         // byte: construction stopped by the player
#define STOP_RVA 0x178EA0                // FUN_140160570(this, building, 1): the window's "stop" - sets
                                         // +0x879 and, unfinished and unpaid, cancels deliveries and workers
#define RESUME_RVA 0x179D70              // FUN_140161440(this, building): the window's "continue" - clears
                                         // +0x879 (unless FUN_1401a9d60 says it must stay)
#define PAY_SCAN_INTERVAL_MS 250
#define TYPE_CATEGORY_OFFSET 0x368       // int category in the type record

// thisPtr placement inputs.
#ifndef CURSOR_X_OFFSET
#define CURSOR_X_OFFSET 0xf9c
#endif
#ifndef CURSOR_Y_OFFSET
#define CURSOR_Y_OFFSET 0xfa0
#endif
#ifndef CURSOR_Z_OFFSET
#define CURSOR_Z_OFFSET 0xfa4
#endif
#define CURSOR_COPY_OFFSET 0xfa8         // mirrors the cursor x/y/z
#define CURSOR_YAW_OFFSET 0xfc4          // yaw in radians
#define MIRROR_TOGGLE_OFFSET 0x11e68     // byte: player's mirror toggle
#define PLACEMENT_RESULT_OFFSET 0x11ab0  // 3 ints: validation result of the last call
#ifndef TOOL_GUARD1_OFFSET
#define TOOL_GUARD1_OFFSET 0xfec         // any nonzero -> placement function returns at once
#define TOOL_GUARD2_OFFSET 0xfee
#define TOOL_GUARD3_OFFSET 0xff3
#endif
// Pointer to the menu entry the local player has selected (name string
// first, e.g. "road_onelane"; +0x2b5 a flag, +0x48 the type record), 0 when
// nothing is selected. FUN_1403c4850 (the road routing a building's access
// road goes through) reads +0x2b5 without a null check.
#define SELECTED_ENTRY_OFFSET 0xd4c8
// The open windows: a vector of window pointers at this+0xCAC0 (begin) /
// +0xCAC8 (end), walked by the window dispatcher FUN_1406e9b80. A building
// window's building is window+0x240 - FUN_1406f8cc0 (the building window)
// passes it to the stop / continue / pay calls.
#define OPEN_WINDOWS_BEGIN_OFFSET 0xCB60
#define OPEN_WINDOWS_END_OFFSET 0xCB68
#define WINDOW_BUILDING_OFFSET 0x240
#define OPEN_WINDOWS_MAX 64
#define REPLAY_ENTRY_SIZE 0x1000         // covers every field read off an entry

#define RETRY_DELAY_MS 500

// Building object: yaw as three consistent sin/cos pairs, and position.
#define OBJ_ROT_SIN_OFFSET 0x340
#define OBJ_ROT_COS_OFFSET 0x348
#define OBJ_ROT2_COS_OFFSET 0x360        // second pair: cos, sin
#define OBJ_ROT2_SIN_OFFSET 0x368
#define OBJ_ROT3_NSIN_OFFSET 0x380       // third pair: -sin, cos
#define OBJ_ROT3_COS_OFFSET 0x388
#define OBJ_POS_OFFSET 0x350

// ---------------------------------------------------------------------------
// Module state and helpers
// ---------------------------------------------------------------------------

static CRITICAL_SECTION g_queueLock;
static char g_replayEntry[REPLAY_ENTRY_SIZE]; // stand-in selected menu entry (game thread only)

void BuildSync_Bind(const TsmHost* host)
{
    TsmBind(host);
    InitializeCriticalSection(&g_queueLock);
}

// Logs to the file log and to the Debug window.
static void BuildSyncStatus(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    DebugLog_FormatStatus(Logf, "BUILD_SYNC", fmt, ap);
    va_end(ap);
}

static __int64 GetPlacementManagerThisPtr()
{
    return (__int64)((uintptr_t)g_exe + UNIVERSAL_THIS_RVA);
}

static bool IsWorldLoaded()
{
    return SafeIsWorldLoaded(g_exeBase);
}

// ---------------------------------------------------------------------------
// Connection
// ---------------------------------------------------------------------------

static volatile bool g_connected = false;
static volatile bool g_connecting = false;
// Set by Reset to abandon a pending accept/connect (polled every ~200ms).
static volatile bool g_cancelConnect = false;
static volatile bool g_isHost = false;
static SOCKET g_sock = INVALID_SOCKET;
static HANDLE g_recvThread = nullptr;
static HANDLE g_workerThread = nullptr;
static char g_targetIp[64] = BUILD_SYNC_TEST_HOST_IP;
// One message plus, for BUILD_SYNC_KIND_ACCESS_ROAD, the segment after it.
struct BuildWireItem {
    BuildSyncMsg msg;
    std::shared_ptr<RoadSyncSegment> road;
};
static std::vector<BuildWireItem> g_incoming; // receive thread -> game thread

static void CloseConnection()
{
    g_connected = false;
    NetworkCloseSocket(g_sock);
    g_sock = INVALID_SOCKET;
    NetworkJoinAndCloseThread(&g_recvThread);
}

static DWORD WINAPI ReceiveLoopThread(LPVOID)
{
    while (g_connected) {
        BuildSyncMsg msg = {};
        if (!NetworkRecvExact(g_sock, &msg, sizeof(msg))) {
            BuildSyncStatus("[BUILD_SYNC] connection lost");
            CloseConnection();
            break;
        }
        msg.typeName[sizeof(msg.typeName) - 1] = 0;

        // Noted right here, before this thread can see the connection close
        // that follows it, so the session never mistakes it for a drop.
        if (msg.kind == BUILD_SYNC_KIND_RESYNC) {
            Logf("republicmp  BUILD_SYNC: the host announced a re-sync");
            SaveSync_OnResyncAnnounced();
            continue;
        }

        BuildWireItem item;
        item.msg = msg;
        if (msg.kind == BUILD_SYNC_KIND_ACCESS_ROAD) {
            // Header, then exactly pointCount points (see road_sync.h).
            item.road = std::make_shared<RoadSyncSegment>();
            RoadSyncSegment* road = item.road.get();
            if (!NetworkRecvExact(g_sock, road, ROAD_SYNC_SEGMENT_HEADER_BYTES)) {
                BuildSyncStatus("[BUILD_SYNC] connection lost");
                CloseConnection();
                break;
            }
            if (!RoadSync_PointCountValid(road->pointCount)) {
                // Where the next message starts depends on the count - the
                // stream cannot go on.
                Logf("republicmp  BUILD_SYNC: access road with bad pointCount=%d - dropping the connection",
                     road->pointCount);
                BuildSyncStatus("[BUILD_SYNC] bad access road on the wire, dropping connection");
                CloseConnection();
                break;
            }
            if (road->pointCount > 0 &&
                !NetworkRecvExact(g_sock, road->points, RoadSync_PointBytes(road->pointCount))) {
                BuildSyncStatus("[BUILD_SYNC] connection lost");
                CloseConnection();
                break;
            }
        }

        EnterCriticalSection(&g_queueLock);
        g_incoming.push_back(item);
        LeaveCriticalSection(&g_queueLock);

        if (msg.kind == BUILD_SYNC_KIND_PAY)
            Logf("republicmp  BUILD_SYNC: received pay at (%.2f,%.2f,%.2f) rub=%d usd=%d", msg.x, msg.y, msg.z,
                 msg.speed, msg.speedSaved);
        if (msg.kind == BUILD_SYNC_KIND_PLACE || msg.kind == BUILD_SYNC_KIND_DEMOLISH)
            Logf("republicmp  BUILD_SYNC: received %s type=[%s] x=%.2f y=%.2f z=%.2f fence=%d",
                 msg.kind == BUILD_SYNC_KIND_DEMOLISH ? "demolish" : "placement",
                 msg.typeName, msg.x, msg.y, msg.z, msg.terrainFence);
    }
    return 0;
}

static void StartConnection(SOCKET sock)
{
    NetworkActivateChannelSocket(&g_sock, sock, &g_connected, ReceiveLoopThread, &g_recvThread);
    BuildSyncStatus("[BUILD_SYNC] connection established - build away");
}

static DWORD WINAPI HostAcceptWorkerThread(LPVOID)
{
    BuildSyncStatus("[BUILD_SYNC] HOST, waiting for a client on port %d...", BUILD_SYNC_PORT);
    if (!NetworkInit()) {
        BuildSyncStatus("[BUILD_SYNC] network init failed, aborting");
        g_connecting = false;
        return 0;
    }
    SOCKET sock = NetworkHostAcceptOne(BUILD_SYNC_PORT, 300000, 30000, &g_cancelConnect);
    if (sock == INVALID_SOCKET && g_cancelConnect) {
        BuildSyncStatus("[BUILD_SYNC] stopped waiting for the connection");
        g_connecting = false;
        return 0;
    }
    if (sock == INVALID_SOCKET) {
        BuildSyncStatus("[BUILD_SYNC] no client connected within 5 min, aborting - press Host##bs again to retry");
        g_connecting = false;
        return 0;
    }
    BuildSyncStatus("[BUILD_SYNC] client connected");
    StartConnection(sock);
    g_connecting = false;
    return 0;
}

static DWORD WINAPI ClientConnectWorkerThread(LPVOID)
{
    BuildSyncStatus("[BUILD_SYNC] CLIENT, connecting to host %s:%d...", g_targetIp, BUILD_SYNC_PORT);
    if (!NetworkInit()) {
        BuildSyncStatus("[BUILD_SYNC] network init failed, aborting");
        g_connecting = false;
        return 0;
    }
    SOCKET sock = NetworkConnect(g_targetIp, BUILD_SYNC_PORT, 15000, 30000, &g_cancelConnect);
    if (sock == INVALID_SOCKET && g_cancelConnect) {
        BuildSyncStatus("[BUILD_SYNC] stopped waiting for the connection");
        g_connecting = false;
        return 0;
    }
    if (sock == INVALID_SOCKET) {
        BuildSyncStatus("[BUILD_SYNC] couldn't connect - is the host listening (Host##bs)? Is the IP right? - press Connect##bs again to retry");
        g_connecting = false;
        return 0;
    }
    BuildSyncStatus("[BUILD_SYNC] connected to host");
    StartConnection(sock);
    g_connecting = false;
    return 0;
}

void BuildSync_StartHost()
{
    NetworkLaunchChannelWorker(true, nullptr, g_targetIp, sizeof(g_targetIp),
                               &g_connected, &g_connecting, &g_isHost, &g_cancelConnect,
                               HostAcceptWorkerThread, &g_workerThread);
}

void BuildSync_StartClient(const char* hostIp)
{
    NetworkLaunchChannelWorker(false, hostIp, g_targetIp, sizeof(g_targetIp),
                               &g_connected, &g_connecting, &g_isHost, &g_cancelConnect,
                               ClientConnectWorkerThread, &g_workerThread);
}

static __int64 g_lastDemolishedBuilding = 0;

__int64 BuildSync_GetLastDemolishedBuilding()
{
    return g_lastDemolishedBuilding;
}

void BuildSync_ClearLastDemolishedBuilding()
{
    g_lastDemolishedBuilding = 0;
}

void BuildSync_Reset()
{
    g_lastDemolishedBuilding = 0;
    DemolishHook_Reset();
    if (g_connecting) g_cancelConnect = true;
    if (g_connected) {
        BuildSyncStatus("[BUILD_SYNC] connection reset by user");
        CloseConnection();
    }
    NetworkJoinAndCloseThread(&g_workerThread);
}

bool BuildSync_IsConnected()  { return g_connected; }
bool BuildSync_IsConnecting() { return g_connecting; }
bool BuildSync_IsHostRole()   { return g_isHost; }
const char* BuildSync_GetTargetIp() { return g_targetIp; }

// ---------------------------------------------------------------------------
// Sending (game thread only - the only thread that writes to the socket)
// ---------------------------------------------------------------------------

static std::vector<BuildWireItem> g_outbound; // placements waiting for a connection

static volatile LONG g_applyingRemote = 0;

bool BuildSync_IsApplyingRemote()
{
    return g_applyingRemote != 0;
}

static void SendNow(const BuildWireItem& item)
{
    const BuildSyncMsg& msg = item.msg;
    if (msg.kind == BUILD_SYNC_KIND_ACCESS_ROAD) {
        const RoadSyncSegment* road = item.road.get();
        if (!road || !RoadSync_PointCountValid(road->pointCount) || !NetworkSendExact(g_sock, &msg, sizeof(msg)) ||
            !NetworkSendExact(g_sock, road, ROAD_SYNC_SEGMENT_HEADER_BYTES + RoadSync_PointBytes(road->pointCount))) {
            BuildSyncStatus("[BUILD_SYNC] send failed, dropping connection");
            CloseConnection();
        }
        return;
    }
    if (msg.kind == BUILD_SYNC_KIND_SPEED_SET || msg.kind == BUILD_SYNC_KIND_SPEED_REQUEST ||
        msg.kind == BUILD_SYNC_KIND_SPEED_BOOST || msg.kind == BUILD_SYNC_KIND_TIME ||
        msg.kind == BUILD_SYNC_KIND_MONEY || msg.kind == BUILD_SYNC_KIND_RESYNC ||
        msg.kind == BUILD_SYNC_KIND_SETTING || msg.kind == BUILD_SYNC_KIND_WEATHER ||
        msg.kind == BUILD_SYNC_KIND_STATE) {
        if (!NetworkSendExact(g_sock, &msg, sizeof(msg))) {
            BuildSyncStatus("[BUILD_SYNC] send failed, dropping connection");
            CloseConnection();
        }
        return;
    }
    if (msg.kind == BUILD_SYNC_KIND_DEMOLISH) {
        Logf("republicmp  BUILD_SYNC: sending demolish at (%.2f,%.2f,%.2f) category=%d fence=%d",
             msg.x, msg.y, msg.z, msg.demolishCategory, msg.terrainFence);
        if (!NetworkSendExact(g_sock, &msg, sizeof(msg))) {
            BuildSyncStatus("[BUILD_SYNC] send failed, dropping connection");
            CloseConnection();
        }
        return;
    }
    char mode[96];
    Logf("republicmp  BUILD_SYNC: sending type=[%s] obj=(%.2f,%.2f,%.2f) cursor=(%.2f,%.2f,%.2f) cursorRot=%.4f p5=0x%llx pay=%s",
         msg.typeName, msg.x, msg.y, msg.z, msg.cursorX, msg.cursorY, msg.cursorZ, msg.cursorRot, msg.param5,
         BuildMode_Describe(msg.mode, mode, sizeof(mode)));
    if (!NetworkSendExact(g_sock, &msg, sizeof(msg))) {
        BuildSyncStatus("[BUILD_SYNC] send failed, dropping connection");
        CloseConnection();
    }
}

static void SendOrQueue(const BuildSyncMsg& msg, std::shared_ptr<RoadSyncSegment> road = nullptr)
{
    BuildWireItem item;
    item.msg = msg;
    item.road = road;
    if (!g_connected || !g_outbound.empty()) {
        g_outbound.push_back(item);
        Logf("republicmp  BUILD_SYNC: queued %s [%s] (%zu waiting for connection)",
             msg.kind == BUILD_SYNC_KIND_DEMOLISH ? "demolish" : "placement", msg.typeName, g_outbound.size());
        return;
    }
    SendNow(item);
}

void BuildSync_SendPlacement(const BuildSyncMsg& in)
{
    BuildSyncMsg msg = in;
    msg.kind = BUILD_SYNC_KIND_PLACE;
    msg.terrainFence = TerrainSync_GetFenceSeq();
    msg.mode = BuildMode_Read(); // same frame as the placement
    SendOrQueue(msg);
}

template <typename FillFn>
static void SendConnectedControlMsg(int kind, const char* tag, FillFn fill)
{
    if (!g_connected) return;
    BuildSyncMsg msg = {};
    msg.kind = kind;
    strcpy_s(msg.typeName, tag);
    fill(msg);
    SendOrQueue(msg);
}

void BuildSync_SendSpeed(int kind, int speed, int speedSaved, int turbo)
{
    SendConnectedControlMsg(kind, "<speed>", [&](BuildSyncMsg& m) { m.speed = speed; m.speedSaved = speedSaved; m.speedTurbo = turbo; });
}

void BuildSync_SendTime(int day, int year, float progress)
{
    SendConnectedControlMsg(BUILD_SYNC_KIND_TIME, "<time>", [&](BuildSyncMsg& m) { m.speed = day; m.speedSaved = year; m.timeProgress = progress; });
}
  
void BuildSync_SendWeather(const WeatherWire& w)
{
    SendConnectedControlMsg(BUILD_SYNC_KIND_WEATHER, "<weather>", [&](BuildSyncMsg& msg) {
        msg.weather = w;
    });
}
  
void BuildSync_SendMoney(double rub, double usd)
{
    SendConnectedControlMsg(BUILD_SYNC_KIND_MONEY, "<money>", [&](BuildSyncMsg& msg) {
        msg.moneyRub = rub;
        msg.moneyUsd = usd;
    });
}

void BuildSync_SendResync()
{
    SendConnectedControlMsg(BUILD_SYNC_KIND_RESYNC, "<resync>", [](BuildSyncMsg&) {});
}

void BuildSync_SendSetting(const SettingWire& w)
{
    SendConnectedControlMsg(BUILD_SYNC_KIND_SETTING, "<setting>", [&](BuildSyncMsg& msg) {
        msg.setting = w;
    });
}

void BuildSync_SendState(const SyncCheckWire& w)
{
    SendConnectedControlMsg(BUILD_SYNC_KIND_STATE, "<state>", [&](BuildSyncMsg& msg) {
        msg.state = w;
    });
}

void BuildSync_SendAccessRoad(const RoadSyncSegment& seg)
{
    BuildSyncMsg msg = {};
    msg.kind = BUILD_SYNC_KIND_ACCESS_ROAD;
    msg.terrainFence = TerrainSync_GetFenceSeq();
    msg.mode = BuildMode_Read();
    strcpy_s(msg.typeName, "<access road>");
    msg.x = seg.startNode[0]; msg.y = seg.startNode[1]; msg.z = seg.startNode[2];
    SendOrQueue(msg, std::make_shared<RoadSyncSegment>(seg));
}

void BuildSync_SendDemolish(const BuildSyncMsg& in)
{
    BuildSyncMsg msg = in;
    msg.kind = BUILD_SYNC_KIND_DEMOLISH;
    msg.terrainFence = TerrainSync_GetFenceSeq();
    strcpy_s(msg.typeName, "<demolish>");
    SendOrQueue(msg);
}

static void FlushOutbound()
{
    while (g_connected && !g_outbound.empty()) {
        SendNow(g_outbound.front());
        if (!g_connected) break; // send failed - keep it for the next connection
        g_outbound.erase(g_outbound.begin());
    }
}

// ---------------------------------------------------------------------------
// Applying received placements (game thread only)
// ---------------------------------------------------------------------------

// The sender's main object and ours may differ by float noise only; one
// farther away is some other object and must not get the sender's rotation.
#define MAIN_OBJECT_MAX_DELTA 1.0f

// Buildings the replayed placement already connected to the road network
// itself (it lays its own access road, as on the sender). Their access road
// message is then not built again: when the local network differs a little
// (a road a few percent less built), the game's own road takes another
// route, the sender's one no longer matches it, and both were built - a
// duplicate road next to the building.
#define SELF_CONNECTED_KEEP 16
static float g_selfConnectedAt[SELF_CONNECTED_KEEP][3];
static int g_selfConnectedRoads[SELF_CONNECTED_KEEP];
static int g_selfConnectedCount = 0;

static void RememberSelfConnected(const float pos[3], int roadsAdded)
{
    int k = g_selfConnectedCount++ % SELF_CONNECTED_KEEP;
    memcpy(g_selfConnectedAt[k], pos, sizeof(g_selfConnectedAt[k]));
    g_selfConnectedRoads[k] = roadsAdded;
}

// Road segments the latest placement of the building at the port added
// here, or 0.
static int SelfConnectedRoads(const RoadSyncBuildingPort& port)
{
    if (!port.valid) return 0;
    int kept = g_selfConnectedCount < SELF_CONNECTED_KEEP ? g_selfConnectedCount : SELF_CONNECTED_KEEP;
    for (int n = 1; n <= kept; n++) { // newest first: a rebuilt spot uses its latest placement
        int i = (g_selfConnectedCount - n) % SELF_CONNECTED_KEEP;
        if (fabsf(g_selfConnectedAt[i][0] - port.bldPos[0]) < 0.5f && fabsf(g_selfConnectedAt[i][2] - port.bldPos[2]) < 0.5f &&
            fabsf(g_selfConnectedAt[i][1] - port.bldPos[1]) < 1.0f)
            return g_selfConnectedRoads[i];
    }
    return 0;
}

// The buildings before a replayed placement, sorted, so the new ones are
// found by identity - not as "the vector's tail", which a placement that
// also removes or reorders objects breaks (issue #16, a pub 22.5 m off).
static std::vector<void*> g_placeBefore;

// The buildings vector's bounds; false if unreadable.
static bool ReadBuildingsVector(void*** begin, void*** end)
{
    __try {
        *begin = *(void***)((uintptr_t)g_exeBase + VEC_BUILDINGS_BEGIN_RVA);
        *end = *(void***)((uintptr_t)g_exeBase + VEC_BUILDINGS_END_RVA);
        return *begin && *end >= *begin;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void SnapshotBeforePlacement()
{
    g_placeBefore.clear();
    void** begin;
    void** end;
    if (ReadBuildingsVector(&begin, &end)) g_placeBefore.assign(begin, end);
    std::sort(g_placeBefore.begin(), g_placeBefore.end());
}

// Plain binary search: no STL iterators, which can't sit in a __try.
static bool WasBeforePlacement(void* obj)
{
    void* const* a = g_placeBefore.data();
    size_t lo = 0, hi = g_placeBefore.size();
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (a[mid] < obj) lo = mid + 1;
        else hi = mid;
    }
    return lo < g_placeBefore.size() && a[lo] == obj;
}

// The new object (not in the snapshot) nearest the sender's main object at
// (x, z); *newCount = how many new objects there are, *dist = its distance.
static void* PickMainNewObject(float x, float z, int* newCount, float* dist)
{
    void* best = nullptr;
    float bestD2 = 0.0f;
    *newCount = 0;
    __try {
        void** it = *(void***)((uintptr_t)g_exeBase + VEC_BUILDINGS_BEGIN_RVA);
        void** end = *(void***)((uintptr_t)g_exeBase + VEC_BUILDINGS_END_RVA);
        for (; it && it < end; ++it) {
            void* obj = *it;
            if (!obj || WasBeforePlacement(obj)) continue;
            ++*newCount;
            float dx = *(float*)((char*)obj + OBJ_POS_OFFSET) - x;
            float dz = *(float*)((char*)obj + OBJ_POS_OFFSET + 8) - z;
            float d2 = dx * dx + dz * dz;
            if (!best || d2 < bestD2) { best = obj; bestD2 = d2; }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        best = nullptr;
    }
    *dist = sqrtf(bestD2);
    return best;
}

// For the log: the new objects of a placement - category (-1: no type, as a
// construction site's), offset from the cursor and construction progress - so
// the two PCs' logs show which object one of them made and the other did not.
static void DescribeNewObjects(float x, float z, char* out, size_t outSize)
{
    out[0] = 0;
    size_t used = 0;
    int shown = 0;
    __try {
        void** it = *(void***)((uintptr_t)g_exeBase + VEC_BUILDINGS_BEGIN_RVA);
        void** end = *(void***)((uintptr_t)g_exeBase + VEC_BUILDINGS_END_RVA);
        for (; it && it < end && shown < 6; ++it) {
            char* obj = (char*)*it;
            if (!obj || WasBeforePlacement(obj)) continue;
            __int64 type = *(__int64*)(obj + OBJ_TYPE_OFFSET);
            int cat = type ? *(int*)(type + TYPE_CATEGORY_OFFSET) : -1;
            float dx = *(float*)(obj + OBJ_POS_OFFSET) - x;
            float dz = *(float*)(obj + OBJ_POS_OFFSET + 8) - z;
            int workdays = 0;
            SafeReadPod((const void*)(obj + BLD_WORKDAYS_OFFSET), &workdays);
            int n = _snprintf_s(out + used, outSize - used, _TRUNCATE, "%s[cat %d at %+.1f,%+.1f progress %.3f workdays %d]",
                                shown ? " " : "", cat, dx, dz, *(float*)(obj + 0x604), workdays);
            if (n < 0) break;
            used += (size_t)n;
            shown++;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// True while the placement function would return without doing anything.
static bool PlacementGuardBusy(__int64 thisPtr)
{
    return SafeIsToolGuardBusy((uintptr_t)thisPtr);
}

// Verified against SOVIET64.exe v1.2.0.9 LoadBuildingTypes (0x136080..0x136B58) and
// LoadSingleBuildingType (0x1267F0 -> push_back at 0x135FA0 / 0x21A079):
// exe+0xA30AF0 (WORLD+0x11BD0) is std::vector<BUILDING_TYPE> (stride 0xE98):
//   +0x000 char typeName[], +0xBE5/+0xBE6/+0xBE7/+0xBE8 loader flags, +0xBEC dlcId, +0xBF0 isCwc.
// Across all 5 callers of 0x1267F0 (0x13621A vanilla, 0x1363C4 CWC, 0x13655F DLC1..5,
// 0x1366EC Workshop, 0x136B43 buildingeditor/userbuildings), ONLY userbuildings sets
// +0xBE5=1, +0xBE6=1, +0xBE7=1, +0xBE8=0, +0xBEC=0, +0xBF0=0.
static constexpr uintptr_t kWorldBldTypesVecRva = 0xA30AF0u;
static constexpr size_t    kBldTypeStride = 0xE98u;
static constexpr size_t    kBldTypeFlagBE5Off = 0xBE5u;
static constexpr size_t    kBldTypeFlagBE6Off = 0xBE6u;
static constexpr size_t    kBldTypeFlagBE7Off = 0xBE7u;
static constexpr size_t    kBldTypeFlagBE8Off = 0xBE8u;
static constexpr size_t    kBldTypeDlcIdOff = 0xBECu;
static constexpr size_t    kBldTypeIsCwcOff = 0xBF0u;
static constexpr size_t    kMaxBldTypesScan = 16384u;

static bool IsEditorUserBuildingType(const unsigned char* exeBase, const char* typeName)
{
    if (!exeBase || !typeName || !typeName[0]) return false;
    const unsigned char* beginPtr = nullptr;
    const unsigned char* endPtr = nullptr;
    if (!SafeReadPod(exeBase + kWorldBldTypesVecRva, &beginPtr) ||
        !SafeReadPod(exeBase + kWorldBldTypesVecRva + 8u, &endPtr)) {
        return false;
    }
    if (!IsPointerLikeX64((uint64_t)(uintptr_t)beginPtr) ||
        !IsPointerLikeX64((uint64_t)(uintptr_t)endPtr) || endPtr <= beginPtr) {
        return false;
    }
    const size_t totalBytes = (size_t)(endPtr - beginPtr);
    if ((totalBytes % kBldTypeStride) != 0) return false;
    const size_t count = totalBytes / kBldTypeStride;
    if (count == 0 || count > kMaxBldTypesScan) return false;

    for (size_t i = 0; i < count; ++i) {
        const unsigned char* rec = beginPtr + i * kBldTypeStride;
        char recName[64] = {};
        if (!SafeReadAsciiDirect((const char*)rec, recName, sizeof(recName)) || !recName[0]) continue;
        if (_stricmp(recName, typeName) != 0) continue;

        uint8_t fBE5 = 0, fBE6 = 0, fBE7 = 0, fBE8 = 0, isCwc = 0;
        int32_t dlcId = 0;
        if (!SafeReadPod(rec + kBldTypeFlagBE5Off, &fBE5) ||
            !SafeReadPod(rec + kBldTypeFlagBE6Off, &fBE6) ||
            !SafeReadPod(rec + kBldTypeFlagBE7Off, &fBE7) ||
            !SafeReadPod(rec + kBldTypeFlagBE8Off, &fBE8) ||
            !SafeReadPod(rec + kBldTypeDlcIdOff, &dlcId) ||
            !SafeReadPod(rec + kBldTypeIsCwcOff, &isCwc)) {
            return false;
        }
        return fBE5 == 1u && fBE6 == 1u && fBE7 == 1u && fBE8 == 0u && dlcId == 0 && isCwc == 0u;
    }
    return false;
}

bool BuildSync_IsEditorUserBuildingType(const char* typeName)
{
    return IsEditorUserBuildingType(g_exeBase, typeName);
}

static bool CheckUserBuildingAllowedWithBase(const unsigned char* exeBase, const char* typeName, const char* logTag)
{
    const bool inCoop = (SaveSync_GetState() != SESSION_IDLE || Determinism_SessionRunning() ||
                         BuildSync_IsConnected() || TwoStates_IsActive());
    if (inCoop && IsEditorUserBuildingType(exeBase, typeName)) {
        Logf("republicmp  %s: placement type=[%s] - refused (local buildingeditor/userbuildings type)",
             logTag, (typeName && typeName[0]) ? typeName : "<empty>");
        static ULONGLONG s_lastUserBldToastMs = 0;
        const ULONGLONG now = GetTickCount64();
        if (now - s_lastUserBldToastMs >= 1500) {
            s_lastUserBldToastMs = now;
            TwoStates_AddToast(Tr("Постройка заблокирована: локальные здания редактора (userbuildings) не синхронизируются в кооперативе",
                                  "Construction blocked: local editor userbuildings are not shared in Co-op"), 3);
        }
        return false;
    }
    return true;
}

bool BuildSync_CheckUserBuildingAllowed(const char* typeName)
{
    return CheckUserBuildingAllowedWithBase(g_exeBase, typeName, "LOCAL_BUILD");
}

static bool IsRemoteBuildingPlacementModAllowed(const unsigned char* exeBase, const char* typeName)
{
    if (!ModSync_CheckBuildingTypeAllowed(typeName)) {
        Logf("republicmp  BUILD_SYNC: placement type=[%s] - refused (Workshop mod not allowed in session)",
             (typeName && typeName[0]) ? typeName : "<empty>");
        return false;
    }
    return CheckUserBuildingAllowedWithBase(exeBase, typeName, "BUILD_SYNC");
}

bool BuildSync_CheckPlacementModAllowedForTest(const unsigned char* exeBase, const char* typeName)
{
    return IsRemoteBuildingPlacementModAllowed(exeBase, typeName);
}

#define LMB_HELD_RVA 0xA9EF50         // byte: left mouse button held
#define LMB_JUST_PRESSED_RVA 0xA9EF51 // byte: pressed this frame

struct PlacementDeterminismGuard {
    bool active;
    bool hasActiveCameraPos;
    uintptr_t activeCameraPtr;
    float mouseRay[3];
    float cameraEye[3];
    float activeCameraPos[3];
    unsigned char timer[16];
    unsigned char keys[INPUT_STATE_WITH_BUTTONS_BYTES];
};

// Isolates per-PC static camera eye (0xA33DD0), active C3D_CAMERA* eye (*(exe+0xA34DD0)+0x80..0x88,
// float[3] read at 0x1403F53BD..0x3F53DE), C3D_TIMER (0xA1EEF0, 16 bytes read by PowerTime at
// 0x1405235B5), world mouse ray (+0xF90), and keyboard/mouse button state during g_origUniversal
// so auto-road/footpath picking and modifier/mirror key queries behave identically on all peers.
static void ApplyPlacementDeterminismGuard(uintptr_t exeBase, __int64 thisPtr,
                                           float cx, float cy, float cz,
                                           PlacementDeterminismGuard* saved)
{
    if (!saved || !exeBase || !thisPtr) return;
    memset(saved, 0, sizeof(*saved));
    float* ray = reinterpret_cast<float*>(thisPtr + WORLD_MOUSE_RAY_OFFSET);
    float* eye = reinterpret_cast<float*>(exeBase + CAMERA_EYE_RVA);
    unsigned char* timer = reinterpret_cast<unsigned char*>(exeBase + TIMER_RVA);
    unsigned char* keys = reinterpret_cast<unsigned char*>(exeBase + HUD_MOUSE_STATE_RVA);

    // Snapshot all pre-guard state before mutating anything (safe even when activeCameraPtr == exeBase + CAMERA_RVA).
    memcpy(saved->mouseRay, ray, sizeof(saved->mouseRay));
    memcpy(saved->cameraEye, eye, sizeof(saved->cameraEye));
    uintptr_t camPtr = 0;
    if (SafeReadPod(reinterpret_cast<const void*>(exeBase + ACTIVE_C3D_CAMERA_PTR_RVA), &camPtr) &&
        IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(camPtr), sizeof(void*)) &&
        SafeMemcpyPod(saved->activeCameraPos,
                      reinterpret_cast<const void*>(camPtr + C3D_CAMERA_POS_OFFSET),
                      sizeof(saved->activeCameraPos))) {
        saved->activeCameraPtr = camPtr;
        saved->hasActiveCameraPos = true;
    }
    memcpy(saved->timer, timer, sizeof(saved->timer));
    memcpy(saved->keys, keys, sizeof(saved->keys));

    const float detEye[3] = { cx, cy + 100.0f, cz };
    ray[0] = cx;
    ray[1] = cy;
    ray[2] = cz;
    memcpy(eye, detEye, sizeof(detEye));
    if (saved->hasActiveCameraPos) {
        (void)SafeMemcpyPod(reinterpret_cast<void*>(saved->activeCameraPtr + C3D_CAMERA_POS_OFFSET),
                            detEye, sizeof(detEye));
    }
    unsigned char normTimer[16] = {};
    BrushTools_FillFixedTimer(normTimer, 30.0f);
    memcpy(timer, normTimer, sizeof(normTimer));
    memset(keys, 0, sizeof(saved->keys));
    saved->active = true;
}

static void RestorePlacementDeterminismGuard(uintptr_t exeBase, __int64 thisPtr,
                                             const PlacementDeterminismGuard* saved)
{
    if (!saved || !saved->active || !exeBase || !thisPtr) return;
    memcpy(reinterpret_cast<void*>(exeBase + HUD_MOUSE_STATE_RVA), saved->keys, sizeof(saved->keys));
    memcpy(reinterpret_cast<void*>(exeBase + TIMER_RVA), saved->timer, sizeof(saved->timer));
    if (saved->hasActiveCameraPos &&
        IsCanonicalAlignedPtrX64(reinterpret_cast<const void*>(saved->activeCameraPtr), sizeof(void*))) {
        (void)SafeMemcpyPod(reinterpret_cast<void*>(saved->activeCameraPtr + C3D_CAMERA_POS_OFFSET),
                            saved->activeCameraPos, sizeof(saved->activeCameraPos));
    }
    memcpy(reinterpret_cast<void*>(exeBase + CAMERA_EYE_RVA), saved->cameraEye, sizeof(saved->cameraEye));
    memcpy(reinterpret_cast<void*>(thisPtr + WORLD_MOUSE_RAY_OFFSET), saved->mouseRay, sizeof(saved->mouseRay));
}

void BuildSync_TestPlacementDeterminismGuard(uintptr_t exeBase, __int64 thisPtr,
                                             float cx, float cy, float cz,
                                             float outDuringStaticEye[3],
                                             float outDuringActiveCamPos[3],
                                             bool* outHadActiveCam,
                                             unsigned char outDuringTimer[16])
{
    if (outHadActiveCam) *outHadActiveCam = false;
    PlacementDeterminismGuard guard = {};
    ApplyPlacementDeterminismGuard(exeBase, thisPtr, cx, cy, cz, &guard);
    if (guard.active) {
        if (outDuringStaticEye) {
            memcpy(outDuringStaticEye, reinterpret_cast<const void*>(exeBase + CAMERA_EYE_RVA), 3 * sizeof(float));
        }
        if (outHadActiveCam) {
            *outHadActiveCam = guard.hasActiveCameraPos;
        }
        if (outDuringActiveCamPos && guard.hasActiveCameraPos) {
            (void)SafeMemcpyPod(outDuringActiveCamPos,
                                reinterpret_cast<const void*>(guard.activeCameraPtr + C3D_CAMERA_POS_OFFSET),
                                3 * sizeof(float));
        }
        if (outDuringTimer) {
            memcpy(outDuringTimer, reinterpret_cast<const void*>(exeBase + TIMER_RVA), 16);
        }
    }
    RestorePlacementDeterminismGuard(exeBase, thisPtr, &guard);
}

// POD guard shared by both legacy ApplyOneRemotePlacement and Lockstep
// BuildSync_ApplyPlacementCommand (SEH __try/__finally safe).
struct PlacementReplayContext {
    bool active;
    uintptr_t exeBase;
    __int64 thisPtr;
    float savedCursor[3];
    float savedCopy[3];
    float savedYaw;
    unsigned char savedMirror;
    unsigned char savedMirrorEffective;
    int savedResult[3];
    __int64 savedSelected;
    unsigned char savedPickModes[2];
    __int64 savedHoverPortBuilding;
    int savedHoverPortIndex;
    int savedPresetCurveMode;
    BuildMode savedMode;
    PlacementDeterminismGuard detGuard;
    RoadSyncAllDragGuard dragGuard;
    bool clearMenus;
    unsigned char savedMenus[REPLAY_UI_FLAG_COUNT];
    bool saveMouseButtons;
    unsigned char savedHeld;
    unsigned char savedPressed;
};

static const unsigned char kPreviewRouteReleaseExpect[8] = {
    0x40, 0x56, 0x41, 0x54, 0x41, 0x57, 0x48, 0x83
};
static const unsigned char kAutoConnVecClearExpect[8] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74
};

static bool IsMockCodeTrampolineStub(const unsigned char* fn)
{
    unsigned char stub[12] = {};
    if (!fn || !SafeMemcpyPod(stub, fn, sizeof(stub))) return false;
    return stub[0] == 0xC3u || stub[0] == 0xE9u ||
           (stub[0] == 0x48u && stub[1] == 0xB8u && stub[10] == 0xFFu && stub[11] == 0xE0u);
}

static int ClearAutoConnCandidatesPreview(uintptr_t exeBase, __int64 thisPtr)
{
    if (!exeBase) return 0;
    const uintptr_t vecAddr = exeBase + AUTO_CONN_CANDIDATES_VEC_RVA;
    uintptr_t vecBegin = 0, vecEnd = 0;
    if (!SafeReadPod(reinterpret_cast<const void*>(vecAddr), &vecBegin) ||
        !SafeReadPod(reinterpret_cast<const void*>(vecAddr + 8u), &vecEnd) ||
        !vecBegin || vecEnd <= vecBegin || !IsPointerLikeX64(static_cast<uint64_t>(vecBegin))) {
        return 0;
    }
    const uintptr_t byteSpan = vecEnd - vecBegin;
    if ((byteSpan % AUTO_CONN_CANDIDATE_STRIDE) != 0u) return 0;
    const size_t count = static_cast<size_t>(byteSpan / AUTO_CONN_CANDIDATE_STRIDE);
    if (count == 0 || count > 1024u) return 0;

    typedef void (__fastcall* PreviewReleaseFn)(__int64 roadMgr, void* previewRoute);
    typedef void (__fastcall* AutoConnClearFn)(void* vec);
    const unsigned char* relBytes = reinterpret_cast<const unsigned char*>(exeBase + PREVIEW_ROUTE_RELEASE_RVA);
    const unsigned char* clrBytes = reinterpret_cast<const unsigned char*>(exeBase + AUTO_CONN_VEC_CLEAR_RVA);
    const bool canCallRel = SafeOriginalBytesMatch(relBytes, kPreviewRouteReleaseExpect, sizeof(kPreviewRouteReleaseExpect)) ||
                            IsMockCodeTrampolineStub(relBytes);
    const bool canCallClr = SafeOriginalBytesMatch(clrBytes, kAutoConnVecClearExpect, sizeof(kAutoConnVecClearExpect)) ||
                            IsMockCodeTrampolineStub(clrBytes);

    __int64 roadMgr = 0;
    if (thisPtr) {
        (void)SafeReadPod(reinterpret_cast<const void*>(thisPtr + WORLD_ROAD_MANAGER_OFFSET), &roadMgr);
    }

    int cleared = 0;
    __try {
        if (canCallRel && IsPointerLikeX64(static_cast<uint64_t>(roadMgr))) {
            PreviewReleaseFn releaseFn = reinterpret_cast<PreviewReleaseFn>(exeBase + PREVIEW_ROUTE_RELEASE_RVA);
            for (size_t i = 0; i < count; ++i) {
                void* preview = reinterpret_cast<void*>(vecBegin + i * AUTO_CONN_CANDIDATE_STRIDE + AUTO_CONN_CAND_PREVIEW_OFF);
                releaseFn(roadMgr, preview);
            }
        }
        if (canCallClr) {
            AutoConnClearFn clearFn = reinterpret_cast<AutoConnClearFn>(exeBase + AUTO_CONN_VEC_CLEAR_RVA);
            clearFn(reinterpret_cast<void*>(vecAddr));
        } else {
            *reinterpret_cast<uintptr_t*>(vecAddr + 8u) = vecBegin;
        }
        cleared = static_cast<int>(count);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        cleared = 0;
    }
    return cleared;
}

int BuildSync_ClearAutoConnCandidatesForTest(uintptr_t exeBase, __int64 thisPtr)
{
    return ClearAutoConnCandidatesPreview(exeBase, thisPtr);
}

static void BeginPlacementReplayContext(uintptr_t exeBase, __int64 thisPtr, const BuildSyncMsg& msg,
                                        const char* typeName, bool clearMenus, bool saveMouseButtons,
                                        PlacementReplayContext* ctx)
{
    memset(ctx, 0, sizeof(*ctx));
    ctx->exeBase = exeBase;
    ctx->thisPtr = thisPtr;
    ctx->clearMenus = clearMenus;
    ctx->saveMouseButtons = saveMouseButtons;
    (void)ClearAutoConnCandidatesPreview(exeBase, thisPtr);

    float* cursor = (float*)(thisPtr + CURSOR_X_OFFSET);
    float* cursorCopy = (float*)(thisPtr + CURSOR_COPY_OFFSET);
    float* yaw = (float*)(thisPtr + CURSOR_YAW_OFFSET);
    unsigned char* mirror = (unsigned char*)(thisPtr + MIRROR_TOGGLE_OFFSET);
    unsigned char* mirrorEff = (unsigned char*)(thisPtr + MIRROR_EFFECTIVE_OFFSET);
    __int64* selected = (__int64*)(thisPtr + SELECTED_ENTRY_OFFSET);
    unsigned char* pickA = (unsigned char*)(thisPtr + WORLD_PICK_MODE_A_OFFSET);
    unsigned char* pickB = (unsigned char*)(thisPtr + WORLD_PICK_MODE_B_OFFSET);

    memcpy(ctx->savedCursor, cursor, sizeof(ctx->savedCursor));
    memcpy(ctx->savedCopy, cursorCopy, sizeof(ctx->savedCopy));
    ctx->savedYaw = *yaw;
    ctx->savedMirror = *mirror;
    ctx->savedMirrorEffective = *mirrorEff;
    memcpy(ctx->savedResult, (const void*)(thisPtr + PLACEMENT_RESULT_OFFSET), sizeof(ctx->savedResult));
    ctx->savedSelected = *selected;
    ctx->savedPickModes[0] = *pickA;
    ctx->savedPickModes[1] = *pickB;
    ctx->savedHoverPortBuilding = *(__int64*)(exeBase + HOVER_PORT_BUILDING_RVA);
    ctx->savedHoverPortIndex = *(int*)(exeBase + HOVER_PORT_INDEX_RVA);
    ctx->savedPresetCurveMode = *(int*)(thisPtr + WORLD_PRESET_CURVE_MODE_OFFSET);
    ctx->savedMode = BuildMode_Read();
    if (saveMouseButtons) {
        ctx->savedHeld = *(unsigned char*)(exeBase + LMB_HELD_RVA);
        ctx->savedPressed = *(unsigned char*)(exeBase + LMB_JUST_PRESSED_RVA);
    }
    if (clearMenus) {
        unsigned char* menus = (unsigned char*)thisPtr;
        for (int i = 0; i < REPLAY_UI_FLAG_COUNT; i++) ctx->savedMenus[i] = menus[kReplayUiFlagOffsets[i]];
    }
    RoadSync_SaveAllManagersDragState(&ctx->dragGuard);
    ApplyPlacementDeterminismGuard(exeBase, thisPtr, msg.cursorX, msg.cursorY, msg.cursorZ, &ctx->detGuard);
    ctx->active = true;

    cursor[0] = cursorCopy[0] = msg.cursorX;
    cursor[1] = cursorCopy[1] = msg.cursorY;
    cursor[2] = cursorCopy[2] = msg.cursorZ;
    *yaw = msg.cursorRot;
    *mirror = msg.mirrored ? 1 : 0;
    *mirrorEff = msg.mirrored ? 1 : 0;
    *(int*)(thisPtr + WORLD_PRESET_CURVE_MODE_OFFSET) = -1;
    *(long long*)(thisPtr + SNAP_TARGET_PTR_OFFSET) = 0;
    *(unsigned char*)(thisPtr + SNAP_MODE_A_OFFSET) = 0;
    *(unsigned char*)(thisPtr + SNAP_MODE_B_OFFSET) = 0;
    if (saveMouseButtons) {
        *(unsigned char*)(exeBase + LMB_HELD_RVA) = 0;
        *(unsigned char*)(exeBase + LMB_JUST_PRESSED_RVA) = 0;
    }
    RoadSync_ClearHover();
    *(__int64*)(exeBase + HOVER_PORT_BUILDING_RVA) = 0;
    *(int*)(exeBase + HOVER_PORT_INDEX_RVA) = 0;
    *pickA = (msg.pickModes & BUILD_PLACE_PICK_MODE_A) ? 1 : 0;
    *pickB = (msg.pickModes & BUILD_PLACE_PICK_MODE_B) ? 1 : 0;
    BuildMode_Write(msg.mode);
    // Not strncpy_s: the debug CRT fills the rest of the buffer with
    // 0xFE, and the game follows +0x48 as a pointer when it is nonzero.
    memset(g_replayEntry, 0, sizeof(g_replayEntry));
    memcpy(g_replayEntry, typeName, strnlen(typeName, 63));
    *selected = (__int64)g_replayEntry;
    if (clearMenus) {
        unsigned char* menus = (unsigned char*)thisPtr;
        for (int i = 0; i < REPLAY_UI_FLAG_COUNT; i++) menus[kReplayUiFlagOffsets[i]] = 0;
    }
}

static void EndPlacementReplayContext(PlacementReplayContext* ctx)
{
    if (!ctx || !ctx->active) return;
    __int64 thisPtr = ctx->thisPtr;
    uintptr_t exeBase = ctx->exeBase;
    (void)ClearAutoConnCandidatesPreview(exeBase, thisPtr);
    memcpy((void*)(thisPtr + CURSOR_X_OFFSET), ctx->savedCursor, sizeof(ctx->savedCursor));
    memcpy((void*)(thisPtr + CURSOR_COPY_OFFSET), ctx->savedCopy, sizeof(ctx->savedCopy));
    *(float*)(thisPtr + CURSOR_YAW_OFFSET) = ctx->savedYaw;
    *(unsigned char*)(thisPtr + MIRROR_TOGGLE_OFFSET) = ctx->savedMirror;
    *(unsigned char*)(thisPtr + MIRROR_EFFECTIVE_OFFSET) = ctx->savedMirrorEffective;
    memcpy((void*)(thisPtr + PLACEMENT_RESULT_OFFSET), ctx->savedResult, sizeof(ctx->savedResult));
    *(__int64*)(thisPtr + SELECTED_ENTRY_OFFSET) = ctx->savedSelected;
    *(int*)(thisPtr + WORLD_PRESET_CURVE_MODE_OFFSET) = ctx->savedPresetCurveMode;
    if (ctx->saveMouseButtons) {
        *(unsigned char*)(exeBase + LMB_HELD_RVA) = ctx->savedHeld;
        *(unsigned char*)(exeBase + LMB_JUST_PRESSED_RVA) = ctx->savedPressed;
    }
    RoadSync_ClearHover();
    *(__int64*)(exeBase + HOVER_PORT_BUILDING_RVA) = ctx->savedHoverPortBuilding;
    *(int*)(exeBase + HOVER_PORT_INDEX_RVA) = ctx->savedHoverPortIndex;
    *(unsigned char*)(thisPtr + WORLD_PICK_MODE_A_OFFSET) = ctx->savedPickModes[0];
    *(unsigned char*)(thisPtr + WORLD_PICK_MODE_B_OFFSET) = ctx->savedPickModes[1];
    if (ctx->clearMenus) {
        unsigned char* menus = (unsigned char*)thisPtr;
        for (int i = 0; i < REPLAY_UI_FLAG_COUNT; i++) menus[kReplayUiFlagOffsets[i]] = ctx->savedMenus[i];
    }
    BuildMode_Write(ctx->savedMode);
    RestorePlacementDeterminismGuard(exeBase, thisPtr, &ctx->detGuard);
    RoadSync_RestoreAllManagersDragState(&ctx->dragGuard);
    ctx->active = false;
}

void BuildSync_TestPlacementReplayContextNormalizeEx(uintptr_t exeBase, __int64 thisPtr,
                                                     const BuildSyncMsg& msg, const char* typeName,
                                                     int* outDuringCampaign,
                                                     unsigned char* outDuringMirrorEff,
                                                     long long* outDuringSnapTarget,
                                                     __int64* outDuringHoverBld,
                                                     int* outDuringHoverIdx,
                                                     unsigned char* outDuringPickA,
                                                     unsigned char* outDuringPickB)
{
    PlacementReplayContext ctx = {};
    BeginPlacementReplayContext(exeBase, thisPtr, msg, typeName ? typeName : "", true, true, &ctx);
    if (outDuringCampaign) *outDuringCampaign = *(const int*)(thisPtr + WORLD_PRESET_CURVE_MODE_OFFSET);
    if (outDuringMirrorEff) *outDuringMirrorEff = *(const unsigned char*)(thisPtr + MIRROR_EFFECTIVE_OFFSET);
    if (outDuringSnapTarget) *outDuringSnapTarget = *(const long long*)(thisPtr + SNAP_TARGET_PTR_OFFSET);
    if (outDuringHoverBld) *outDuringHoverBld = *(const __int64*)(exeBase + HOVER_PORT_BUILDING_RVA);
    if (outDuringHoverIdx) *outDuringHoverIdx = *(const int*)(exeBase + HOVER_PORT_INDEX_RVA);
    if (outDuringPickA) *outDuringPickA = *(const unsigned char*)(thisPtr + WORLD_PICK_MODE_A_OFFSET);
    if (outDuringPickB) *outDuringPickB = *(const unsigned char*)(thisPtr + WORLD_PICK_MODE_B_OFFSET);
    EndPlacementReplayContext(&ctx);
}

void BuildSync_TestPlacementReplayContextNormalize(uintptr_t exeBase, __int64 thisPtr,
                                                   const BuildSyncMsg& msg, const char* typeName,
                                                   int* outDuringCampaign,
                                                   unsigned char* outDuringMirrorEff,
                                                   long long* outDuringSnapTarget)
{
    BuildSync_TestPlacementReplayContextNormalizeEx(exeBase, thisPtr, msg, typeName,
                                                    outDuringCampaign, outDuringMirrorEff, outDuringSnapTarget,
                                                    nullptr, nullptr, nullptr, nullptr);
}

static const char* FormatCollisionHitManagerName(const PlacementCollisionHitDiag& hit)
{
    if (hit.managerOffset == SECOND_RAIL_NETWORK_OFFSET) return "SECOND_RAIL";
    if (hit.managerOffset == WORLD_AIRTAXI_MGR_OFFSET || hit.category == -2) return "AIRTAXI";
    if (hit.category >= 0 && hit.category < ROAD_SYNC_CATEGORY_COUNT) {
        const RoadSyncCategoryInfo* info = RoadSync_GetCategoryInfo(hit.category);
        if (info && info->name) return info->name;
    }
    return "UNKNOWN";
}

static bool SampleLocalTerrainHeightForDiag(float x, float yHint, float z, float* outTerrainY)
{
    if (!outTerrainY) return false;
    if (TwoStates_SampleTerrainHeight(x, z, outTerrainY)) return true;
    const float probe[3] = { x, yHint, z };
    return TerrainHook_HeightAt(probe, outTerrainY);
}

static void FormatPlacementCollisionHitDiag(char* outBuf, size_t outSize)
{
    PlacementCollisionHitDiag hit = {};
    if (!PlacementCollision_GetLastHitDiag(&hit)) {
        snprintf(outBuf, outSize, "lastHit=none");
        return;
    }
    snprintf(outBuf, outSize,
             "lastHit=[mgr=%s off=0x%X segIdx=%d hits=%d direct=%d hookRva=0x%X callerRva=0x%X pos=(%.2f,%.2f,%.2f) clear=(%.2f,%.2f)]",
             FormatCollisionHitManagerName(hit), hit.managerOffset, hit.segIndex, hit.hitCount,
             hit.isDirectToolHit ? 1 : 0, hit.hookRva, hit.callerRva,
             hit.queryPos[0], hit.queryPos[1], hit.queryPos[2],
             hit.clearanceH, hit.clearanceV);
}

static void LogPlacementRefusalDiag(const char* contextTag, const char* typeName,
                                    const BuildSyncMsg& msg, const int result[3])
{
    float localTerrainY = 0.0f;
    char terrainBuf[80] = {};
    if (SampleLocalTerrainHeightForDiag(msg.cursorX, msg.cursorY, msg.cursorZ, &localTerrainY)) {
        snprintf(terrainBuf, sizeof(terrainBuf), "localTerrainY=%.3f dY=%+.3f",
                 localTerrainY, localTerrainY - msg.cursorY);
    } else {
        snprintf(terrainBuf, sizeof(terrainBuf), "localTerrainY=n/a");
    }
    char hitBuf[256] = {};
    FormatPlacementCollisionHitDiag(hitBuf, sizeof(hitBuf));
    const bool fenceReached = TerrainSync_FenceReached(msg.terrainFence);
    Logf("republicmp  BUILD_SYNC: %s refusal diag type=[%s] result=(%d,%d,%d) cursor=(%.2f,%.2f,%.2f) %s terrainFence=%d(reached=%d) %s",
         contextTag, typeName, result[0], result[1], result[2],
         msg.cursorX, msg.cursorY, msg.cursorZ,
         terrainBuf, msg.terrainFence, fenceReached ? 1 : 0, hitBuf);
}

static bool FinalizeRemotePlacement(__int64 thisPtr, const BuildSyncMsg& msg, const char* typeName,
                                    int roadsBefore, int pathsBefore)
{
    int newCount = 0;
    float delta = 0.0f;
    void* obj = PickMainNewObject(msg.x, msg.z, &newCount, &delta);
    if (!obj) {
        const int* result = (const int*)(thisPtr + PLACEMENT_RESULT_OFFSET);
        Logf("republicmp  BUILD_SYNC: placement refused by the engine type=[%s] result=(%d,%d,%d)",
             typeName, result[0], result[1], result[2]);
        LogPlacementRefusalDiag("remote replay", typeName, msg, result);
        return false;
    }
    if (delta > MAIN_OBJECT_MAX_DELTA) {
        // Something was built, but not where the sender's building
        // is: no rotation for it, and no retry - a retry would build
        // the helper objects again.
        Logf("republicmp  BUILD_SYNC: placed type=[%s] objects=%d, but the nearest new object is %.3fm from the sender's - NOT verified, rotation not written",
             typeName, newCount, delta);
        return true;
    }
    *(float*)((char*)obj + OBJ_ROT_SIN_OFFSET) = msg.rotSin;
    *(float*)((char*)obj + OBJ_ROT_COS_OFFSET) = msg.rotCos;
    *(float*)((char*)obj + OBJ_ROT2_COS_OFFSET) = msg.rotCos;
    *(float*)((char*)obj + OBJ_ROT2_SIN_OFFSET) = msg.rotSin;
    *(float*)((char*)obj + OBJ_ROT3_NSIN_OFFSET) = -msg.rotSin;
    *(float*)((char*)obj + OBJ_ROT3_COS_OFFSET) = msg.rotCos;
    int roadsAdded = RoadSync_SegmentCount(thisPtr, ROAD_SYNC_CATEGORY_ROAD) - roadsBefore;
    float pos[3] = { msg.x, msg.y, msg.z };
    RememberSelfConnected(pos, roadsAdded);
    Logf("republicmp  BUILD_SYNC: placed type=[%s] objects=%d, main object delta to sender %.3fm, road segments %+d, footpath segments %+d",
         typeName, newCount, delta, roadsAdded,
         RoadSync_SegmentCount(thisPtr, ROAD_SYNC_CATEGORY_PEDESTRIAN) - pathsBefore);
    return true;
}

// Replays one placement through the engine's placement function with the
// sender's inputs, then applies the sender's exact rotation to the main new
// object. Local cursor/yaw/mirror/pickModes/determinism state are restored even
// if the call throws. Returns true if a building was created.
static bool ApplyOneRemotePlacement(__int64 thisPtr, const BuildSyncMsg& msg, int attempt)
{
    if (!IsRemoteBuildingPlacementModAllowed(g_exeBase, msg.typeName)) {
        return false;
    }
    bool placed = false;
    __try {
        char typeName[64] = {};
        strncpy_s(typeName, msg.typeName, _TRUNCATE);
        PlacementReplayContext ctx = {};
        __try {
            SnapshotBeforePlacement();
            int roadsBefore = RoadSync_SegmentCount(thisPtr, ROAD_SYNC_CATEGORY_ROAD);
            int pathsBefore = RoadSync_SegmentCount(thisPtr, ROAD_SYNC_CATEGORY_PEDESTRIAN);
            BeginPlacementReplayContext((uintptr_t)g_exe, thisPtr, msg, typeName, false, false, &ctx);

            char theirsText[96], mineText[96];
            Logf("republicmp  BUILD_SYNC: applying type=[%s] cursor=(%.2f,%.2f,%.2f) cursorRot=%.4f mirrored=%d attempt %d/%d pay=%s (mine: %s)",
                 typeName, msg.cursorX, msg.cursorY, msg.cursorZ, msg.cursorRot, msg.mirrored,
                 attempt, BUILD_SYNC_MAX_APPLY_ATTEMPTS,
                 BuildMode_Describe(msg.mode, theirsText, sizeof(theirsText)),
                 BuildMode_Describe(ctx.savedMode, mineText, sizeof(mineText)));

            const int cmdOwner = TwoStates_GetCommandOwner();
            const int effOwner = TwoStates_IsActive()
                ? ((cmdOwner == 1 || cmdOwner == 2) ? cmdOwner : (TwoStates_LocalState() == 1 ? 2 : 1))
                : 0;
            const bool ctrlHeld = (msg.pickModes & BUILD_PLACE_PICK_NO_AUTOCONN) != 0;

            // The original (not the hook), so the placement is not sent back.
            // param_4/param_8 = 1 confirm the placement without a mouse click.
            // Terrain levelling under the building arrives over terrain sync.
            LocalBuilds_BeginBuildingPlacement();
            TerrainSync_BeginForeignReplay();
            InterlockedIncrement(&g_applyingRemote);
            InputBlock_BeginNeutral();
            InputBlock_BeginNeutralSlowRotate(ctrlHeld);
            RoadSync_BeginPlacementPlannedOwnerScope(effOwner);
            bool scoped = ViewListScope_BeginPlacement(msg.cursorX - PLACE_SCOPE_MARGIN, msg.cursorZ - PLACE_SCOPE_MARGIN,
                                                       msg.cursorX + PLACE_SCOPE_MARGIN, msg.cursorZ + PLACE_SCOPE_MARGIN,
                                                       effOwner);
            PlacementCollision_ResetLastHitDiag();
            PlacementCollision_BeginScope(true);
            __try {
                g_origUniversal(thisPtr, typeName, 0, 1, msg.param5, 0xffffffff, 0, 1);
            } __finally {
                PlacementCollision_EndScope(true);
                if (scoped) ViewListScope_End();
                (void)RoadSync_EndPlacementPlannedOwnerScope(effOwner);
                InputBlock_EndNeutralSlowRotate(ctrlHeld);
                InputBlock_EndNeutral();
                InterlockedDecrement(&g_applyingRemote);
                TerrainSync_EndForeignReplay();
                LocalBuilds_EndBuildingPlacement();
            }

            placed = FinalizeRemotePlacement(thisPtr, msg, typeName, roadsBefore, pathsBefore);
        } __finally {
            EndPlacementReplayContext(&ctx);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Logf("republicmp  BUILD_SYNC: <exception applying remote placement>");
    }
    return placed;
}

// The local building at `pos` (0.5 m in x/z, 1 m in y) with this type
// category (-1 = any), nearest first (preferring active non-demolishing
// buildings with +0xEA8 == 0 over demolishing ones); 0 if none.
static __int64 FindBuildingAt(float x, float y, float z, int category)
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
                const float* p = (const float*)(b + OBJ_POS_OFFSET);
                float dx = p[0] - x, dz = p[2] - z;
                if (fabsf(dx) >= 0.5f || fabsf(dz) >= 0.5f || fabsf(p[1] - y) >= 1.0f) continue;
                __int64 type = *(__int64*)(b + OBJ_TYPE_OFFSET);
                int cat = type ? *(int*)(type + TYPE_CATEGORY_OFFSET) : -1;
                if (category >= 0 && cat != category) continue;
                float d = dx * dx + dz * dz;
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

// ---------------------------------------------------------------------------
// Pay-to-finish flags (see build_sync.h)
// ---------------------------------------------------------------------------

static std::unordered_map<__int64, unsigned char> g_payFlags; // building -> rub | usd << 1, as last seen
static ULONGLONG g_lastPayScanMs = 0;

// The construction controls of a building's window, as flags:
#define PAY_RUB 1      // finish with rubles (+0x608)
#define PAY_USD 2      // finish with dollars (+0x609)
#define PAY_STOPPED 4  // construction stopped (+0x879)

// The flags of a building, or -1 if unreadable.
static int ReadPayFlags(__int64 b)
{
    __try {
        return (*(unsigned char*)(b + OBJ_PAY_RUB_OFFSET) ? PAY_RUB : 0) |
               (*(unsigned char*)(b + OBJ_PAY_USD_OFFSET) ? PAY_USD : 0) |
               (*(unsigned char*)(b + OBJ_STOPPED_OFFSET) ? PAY_STOPPED : 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

static bool ReadBuildingInfo(__int64 b, float pos[3], int* category)
{
    __try {
        const float* p = (const float*)(b + OBJ_POS_OFFSET);
        pos[0] = p[0]; pos[1] = p[1]; pos[2] = p[2];
        __int64 type = *(__int64*)(b + OBJ_TYPE_OFFSET);
        *category = type ? *(int*)(type + TYPE_CATEGORY_OFFSET) : -1;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static int SnapshotBuildings(__int64* out, int max)
{
    int n = 0;
    __try {
        const unsigned int kBeginRvas[2] = { VEC_BUILDINGS_BEGIN_RVA, VEC_CONSTRUCTIONS_BEGIN_RVA };
        const unsigned int kEndRvas[2]   = { VEC_BUILDINGS_END_RVA,   VEC_CONSTRUCTIONS_END_RVA };
        for (int v = 0; v < 2; ++v) {
            __int64* it = *(__int64**)((uintptr_t)g_exeBase + kBeginRvas[v]);
            __int64* end = *(__int64**)((uintptr_t)g_exeBase + kEndRvas[v]);
            for (; it && it < end && n < max; ++it)
                if (*it) out[n++] = *it;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return n;
}

static void SendPay(__int64 b, int flags);
static const char* PayName(int flags, char* out, size_t outSize);

// The buildings of the open windows (window+0x240 of every open window - for
// a window that is not a building's it is some other pointer, which never
// matches a building). Returns how many were written to out.
static int ReadOpenWindowBuildings(__int64* out, int max)
{
    int n = 0;
    __try {
        __int64 world = GetPlacementManagerThisPtr();
        __int64* it = *(__int64**)(world + OPEN_WINDOWS_BEGIN_OFFSET);
        __int64* end = *(__int64**)(world + OPEN_WINDOWS_END_OFFSET);
        for (; it && it < end && n < max; ++it) {
            __int64 window = *it;
            if (!window) continue;
            __int64 b = *(__int64*)(window + WINDOW_BUILDING_OFFSET);
            if (b) out[n++] = b;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return n;
}

// True for a finished building (progress >= 1).
static bool IsConstructionDone(__int64 b)
{
    __try {
        return *(float*)(b + OBJ_PROGRESS_OFFSET) >= 1.0f;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Sends every building whose construction controls changed since the last
// scan - switched on AND off: cancelling the money finish or stopping the
// construction used to stay local, so the other side kept building. A
// building seen for the first time is only recorded (a placement with money
// is already covered by the placement message). Only a change right after a
// local click in THIS building's window is sent: the game changes these
// itself too - a finished site clears its money flags, and a new site drawn
// with the road tool can come up stopped - and those used to go out as the
// player's stop / cancel (issue #17), which left the other side's copy
// stuck unfinished. A window's building is remembered for the click window,
// so closing the window right after the click still sends.
static bool CanLocalPlayerConfigureBuilding(__int64 b)
{
    if (!TwoStates_IsActive() || !b) return true;
    float pos[3];
    int cat = -1;
    if (!ReadBuildingInfo(b, pos, &cat)) return true;
    int owner = TwoStates_GetBuildingOwner(TwoStates_BuildingPosKey(pos[0], pos[2]), pos[0], pos[2]);
    return (owner == 0 || owner == TwoStates_LocalState());
}

static void ScanPayFlags()
{
    static std::unordered_map<__int64, ULONGLONG> s_windowSeenMs; // building -> last seen in an open window
    ULONGLONG nowMs = GetTickCount64();
    __int64 open[OPEN_WINDOWS_MAX];
    int openCount = ReadOpenWindowBuildings(open, OPEN_WINDOWS_MAX);
    for (int i = 0; i < openCount; i++) s_windowSeenMs[open[i]] = nowMs;
    for (auto it = s_windowSeenMs.begin(); it != s_windowSeenMs.end();)
        it = nowMs - it->second > SETTINGS_CLICK_WINDOW_MS ? s_windowSeenMs.erase(it) : std::next(it);

    bool byPlayer = SettingsSync_ClickedRecently();
    static std::vector<__int64> s_list;
    s_list.resize(65536);
    int n = SnapshotBuildings(s_list.data(), (int)s_list.size());

    std::unordered_map<__int64, unsigned char> next;
    next.reserve(n);
    for (int i = 0; i < n; i++) {
        __int64 b = s_list[i];
        int flags = ReadPayFlags(b);
        if (flags < 0) continue;
        auto old = g_payFlags.find(b);
        if (old != g_payFlags.end() && flags != old->second && byPlayer) {
            char was[48], now[48];
            if (!CanLocalPlayerConfigureBuilding(b)) {
                Logf("republicmp  BUILD_SYNC: pay flags %s -> %s on foreign building - blocked",
                     PayName(old->second, was, sizeof(was)), PayName(flags, now, sizeof(now)));
                TwoStates_AddToast(Tr("⛔ Настройки финансирования чужой стройки недоступны!",
                                      "⛔ Construction financing settings of foreign building are restricted!"), 2);
            } else if (!s_windowSeenMs.count(b)) {
                Logf("republicmp  BUILD_SYNC: pay flags %s -> %s of a building whose window is not open - not sent",
                     PayName(old->second, was, sizeof(was)), PayName(flags, now, sizeof(now)));
            } else if (IsConstructionDone(b) && (flags & ~old->second) == 0) {
                Logf("republicmp  BUILD_SYNC: pay flags %s -> %s of a finished building (the game's cleanup) - not sent",
                     PayName(old->second, was, sizeof(was)), PayName(flags, now, sizeof(now)));
            } else {
                SendPay(b, flags);
            }
        }
        next[b] = (unsigned char)flags;
    }
    g_payFlags.swap(next);
}

static bool CallSetPay(__int64 thisPtr, __int64 b, int flags)
{
    typedef void (*SetPayFn)(__int64 thisPtr, __int64 building, unsigned char rub, unsigned char usd);
    __try {
        ((SetPayFn)((uintptr_t)g_exeBase + SET_PAY_RVA))(thisPtr, b, (flags & 1) ? 1 : 0, (flags & 2) ? 1 : 0);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool CallStop(__int64 thisPtr, __int64 b, bool stop)
{
    typedef void (*StopFn)(__int64 thisPtr, __int64 building, unsigned char cancel);
    typedef void (*ResumeFn)(__int64 thisPtr, __int64 building);
    __try {
        if (stop) ((StopFn)((uintptr_t)g_exeBase + STOP_RVA))(thisPtr, b, 1);
        else ((ResumeFn)((uintptr_t)g_exeBase + RESUME_RVA))(thisPtr, b);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// "rubles", "dollars, stopped", "none", ...
static const char* PayName(int flags, char* out, size_t outSize)
{
    const char* pay = (flags & 3) == 3 ? "rubles+dollars"
                    : (flags & PAY_RUB) ? "rubles"
                    : (flags & PAY_USD) ? "dollars"
                                        : "none";
    _snprintf_s(out, outSize, _TRUNCATE, "%s%s", pay, (flags & PAY_STOPPED) ? ", stopped" : "");
    return out;
}

static void SendPay(__int64 b, int flags)
{
    float pos[3];
    int category = -1;
    if (!ReadBuildingInfo(b, pos, &category)) return;
    BuildSyncMsg msg = {};
    msg.kind = BUILD_SYNC_KIND_PAY;
    msg.terrainFence = TerrainSync_GetFenceSeq();
    strcpy_s(msg.typeName, "<pay>");
    msg.x = pos[0]; msg.y = pos[1]; msg.z = pos[2];
    msg.demolishCategory = category;
    msg.speed = (flags & PAY_RUB) ? 1 : 0;
    msg.speedSaved = (flags & PAY_USD) ? 1 : 0;
    msg.speedTurbo = (flags & PAY_STOPPED) ? 1 : 0;
    char name[48];
    Logf("republicmp  BUILD_SYNC: sending pay at (%.2f,%.2f,%.2f) category=%d - finish with %s",
         pos[0], pos[1], pos[2], category, PayName(flags, name, sizeof(name)));
    SendOrQueue(msg);
}

// Diagnostics for "no such building": the nearest local objects of that
// category within NEAREST_LOG_RADIUS, so one test shows where the receiver's
// object really is (path construction sites - category -1 - did not match).
#define NEAREST_LOG_RADIUS 300.0f
#define NEAREST_LOG_COUNT 3

static void LogNearestOfCategory(const float want[3], int category)
{
    static std::vector<__int64> s_list;
    s_list.resize(65536);
    int n = SnapshotBuildings(s_list.data(), (int)s_list.size());
    float bestD[NEAREST_LOG_COUNT];
    float bestP[NEAREST_LOG_COUNT][3];
    int found = 0;
    for (int i = 0; i < n; i++) {
        float pos[3];
        int cat;
        if (!ReadBuildingInfo(s_list[i], pos, &cat) || cat != category) continue;
        float dx = pos[0] - want[0], dz = pos[2] - want[2];
        float d = sqrtf(dx * dx + dz * dz);
        if (d > NEAREST_LOG_RADIUS) continue;
        int k;
        if (found < NEAREST_LOG_COUNT) {
            k = found++; // a free slot
        } else {
            if (d >= bestD[NEAREST_LOG_COUNT - 1]) continue; // not nearer than the farthest kept
            k = NEAREST_LOG_COUNT - 1;                       // replaces the farthest
        }
        // insertion into the list sorted by distance
        while (k > 0 && bestD[k - 1] > d) {
            bestD[k] = bestD[k - 1];
            memcpy(bestP[k], bestP[k - 1], sizeof(bestP[k]));
            k--;
        }
        bestD[k] = d;
        memcpy(bestP[k], pos, sizeof(bestP[k]));
    }
    if (!found) {
        Logf("republicmp  BUILD_SYNC:   no object of category %d within %.0fm here", category, NEAREST_LOG_RADIUS);
        return;
    }
    for (int i = 0; i < found; i++)
        Logf("republicmp  BUILD_SYNC:   nearest category %d here: (%.2f,%.2f,%.2f), %.1fm away", category,
             bestP[i][0], bestP[i][1], bestP[i][2], bestD[i]);
}

static int ResolveBuildingOwnerFast(const BYTE* b)
{
    if (!b) return 1;
    int owner = 1;
    __try {
        float x = *(const float*)(b + OBJ_POS_OFFSET);
        float z = *(const float*)(b + OBJ_POS_OFFSET + 8);
        owner = TwoStates_GetBuildingOwner(TwoStates_BuildingPosKey(x, z), x, z);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        owner = 1;
    }
    return (owner == 2) ? 2 : 1;
}

static void ApplyOneRemotePay(__int64 thisPtr, const BuildSyncMsg& msg)
{
    int flags = (msg.speed ? PAY_RUB : 0) | (msg.speedSaved ? PAY_USD : 0) | (msg.speedTurbo ? PAY_STOPPED : 0);
    __int64 b = FindBuildingAt(msg.x, msg.y, msg.z, msg.demolishCategory);
    if (!b) {
        Logf("republicmp  BUILD_SYNC: pay at (%.2f,%.2f,%.2f) category=%d - no such building here, skipped",
             msg.x, msg.y, msg.z, msg.demolishCategory);
        float want[3] = { msg.x, msg.y, msg.z };
        LogNearestOfCategory(want, msg.demolishCategory);
        return;
    }
    int owner = ResolveBuildingOwnerFast((const BYTE*)b);
    TwoStates_BeginCommand(owner);
    int before = ReadPayFlags(b);
    bool ok = true;
    if (before != flags) {
        // The same calls the window makes: the money buttons (which also
        // resume a stopped site), then stop or continue.
        TerrainSync_BeginForeignReplay();
        InterlockedIncrement(&g_applyingRemote);
        if (before < 0 || (before & 3) != (flags & 3)) ok = CallSetPay(thisPtr, b, flags);
        int now = ReadPayFlags(b);
        if (ok && now >= 0 && (now & PAY_STOPPED) != (flags & PAY_STOPPED))
            ok = CallStop(thisPtr, b, (flags & PAY_STOPPED) != 0);
        InterlockedDecrement(&g_applyingRemote);
        TerrainSync_EndForeignReplay();
    }
    TwoStates_EndCommand(owner);
    int after = ReadPayFlags(b);
    if (after >= 0) g_payFlags[b] = (unsigned char)after; // not a local change - do not send it back
    char want[48], was[48], got[48];
    Logf("republicmp  BUILD_SYNC: pay at (%.2f,%.2f,%.2f) category=%d - finish with %s: %s (flags %s -> %s)",
         msg.x, msg.y, msg.z, msg.demolishCategory, PayName(flags, want, sizeof(want)),
         !ok ? "THREW" : before == flags ? "already set" : after == flags ? "applied" : "applied, differs",
         before < 0 ? "?" : PayName(before, was, sizeof(was)), after < 0 ? "?" : PayName(after, got, sizeof(got)));
}

// Replays a remote demolition on the local building at the sender's
// position. Returns false only if the replay threw; a building that is not
// there (already gone) or already demolishing (!assignFromTool) counts as done.
static bool ApplyOneRemoteDemolish(__int64 thisPtr, const BuildSyncMsg& msg)
{
    g_lastDemolishedBuilding = 0;
    __int64 found = FindBuildingAt(msg.x, msg.y, msg.z, msg.demolishCategory);
    if (!found) {
        Logf("republicmp  BUILD_SYNC: demolish at (%.2f,%.2f,%.2f) category=%d - no such building here (already gone), skipped",
             msg.x, msg.y, msg.z, msg.demolishCategory);
        return true;
    }

    unsigned char alreadyDemolishing = 0;
    if (SafeReadPod((const unsigned char*)(found + BLD_IS_DEMOLITION_SITE_OFFSET), &alreadyDemolishing) &&
        alreadyDemolishing != 0 && !msg.assignFromTool) {
        Logf("republicmp  [DEMOLISH] idempotent_skip bld=0x%llX at (%.2f,%.2f,%.2f) category=%d (+0xEA8=%u)",
             (unsigned long long)found, msg.x, msg.y, msg.z, msg.demolishCategory, (unsigned)alreadyDemolishing);
        return true;
    }

    TerrainSync_BeginForeignReplay();
    InterlockedIncrement(&g_applyingRemote);
    const bool viewScoped = DemolishHook_BeginWholeMapViewListScope(thisPtr);
    bool ok = DemolishHook_CallOriginal(thisPtr, found, msg);
    if (viewScoped) DemolishHook_EndWholeMapViewListScope();
    InterlockedDecrement(&g_applyingRemote);
    TerrainSync_EndForeignReplay();

    // DemolishBuilding (0x181190) marks +0xEA8=1 (+0xEAC=12.1f for immediate-delete
    // blueprints/fields/no-stage objects, +0x761=1 for instant collapse, or realistic site);
    // removal happens in RefreshSynchronizedBuildings (0x150420).
    bool stillListed = false;
    __try {
        const unsigned int kBeginRvas[2] = { VEC_BUILDINGS_BEGIN_RVA, VEC_CONSTRUCTIONS_BEGIN_RVA };
        const unsigned int kEndRvas[2]   = { VEC_BUILDINGS_END_RVA,   VEC_CONSTRUCTIONS_END_RVA };
        for (int v = 0; v < 2 && !stillListed; ++v) {
            __int64* it = *(__int64**)((uintptr_t)g_exeBase + kBeginRvas[v]);
            __int64* end = *(__int64**)((uintptr_t)g_exeBase + kEndRvas[v]);
            for (; it && it < end; ++it)
                if (*it == found) { stillListed = true; break; }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    if (ok && stillListed) {
        g_lastDemolishedBuilding = found;
    }
    Logf("republicmp  BUILD_SYNC: demolish at (%.2f,%.2f,%.2f) category=%d args=[%llx,%llx,%llx,%llx,%llx] eb1=%u %s",
         msg.x, msg.y, msg.z, msg.demolishCategory,
         msg.demolishArgs[0] & 0xff, msg.demolishArgs[1] & 0xff, msg.demolishArgs[2] & 0xff,
         msg.demolishArgs[3] & 0xff, msg.demolishArgs[4] & 0xff,
         msg.demolishEb1,
         !ok ? "THREW" : stillListed ? "applied - marked for demolition/collapse" : "applied - building removed");
    return ok;
}

// ---------------------------------------------------------------------------
// Lockstep commands (see build_sync.h)
// ---------------------------------------------------------------------------
//
// The placement is the building tool's own click frame: 2bade0 as the tool
// calls it (param_4 = 0, param_8 = 0) with the button pressed this frame and
// the clicking PC's cursor, yaw and mirror. param_4 = 0 is what lays the
// building's access roads (the loop over the type's connection points at
// type+0x2f8, 2bb563), so each PC's engine routes the same roads itself;
// param_4 = 1 (the replay above) skips them. The no-click call with param_4 =
// 0, param_8 = 1 (4e4cb0's second branch) returned before validating
// anything (result -1,-1,0), as the click path reads the mouse. When the
// click frame builds nothing, the replay's call places the building without
// its roads - the same outcome on every PC either way. No rotation is written
// afterwards: every PC smooths the same yaw input alike.

static void RegisterNewPlacedBuildingOwners(int owner)
{
    if (!TwoStates_IsActive() || (owner != 1 && owner != 2) || !g_exeBase) return;
    void** it = nullptr;
    void** end = nullptr;
    if (!SafeReadPod(g_exeBase + VEC_BUILDINGS_BEGIN_RVA, &it) ||
        !SafeReadPod(g_exeBase + VEC_BUILDINGS_END_RVA, &end) ||
        !it || !end || end <= it || !IsPointerLikeX64((uint64_t)(uintptr_t)it)) {
        return;
    }
    const uintptr_t span = (uintptr_t)end - (uintptr_t)it;
    if ((span & (sizeof(void*) - 1u)) != 0u) return;
    const size_t count = span / sizeof(void*);
    if (count > 2000000u) return;
    for (size_t i = 0; i < count; ++i) {
        void* obj = nullptr;
        if (!SafeReadPod(it + i, &obj) || !obj || !IsPointerLikeX64((uint64_t)(uintptr_t)obj)) continue;
        if (WasBeforePlacement(obj)) continue;
        float pos[3] = {};
        if (!SafeMemcpyPod(pos, (const char*)obj + OBJ_POS_OFFSET, sizeof(pos))) continue;
        if (isfinite(pos[0]) && isfinite(pos[2])) {
            TwoStates_RegisterBuildingOwner(TwoStates_BuildingPosKey(pos[0], pos[2]), owner);
        }
    }
}

static const unsigned char kRecomputeLevellingExpect[8] = {
    0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55
};

static bool IsMockLevellingTrampolineStub(const unsigned char* fn)
{
    return IsMockCodeTrampolineStub(fn);
}

static bool ReadWorldLevellingQueueBounds(__int64 worldPtr, __int64*& outFirst, __int64*& outLast, size_t& outCount)
{
    outFirst = *(__int64**)(worldPtr + WORLD_LEVELLING_QUEUE_BEGIN_OFF);
    outLast = *(__int64**)(worldPtr + WORLD_LEVELLING_QUEUE_END_OFF);
    outCount = 0;
    if (!outFirst || !outLast || outLast <= outFirst) return false;
    if (!IsCanonicalAlignedPtrX64(outFirst, sizeof(__int64)) ||
        !IsCanonicalAlignedPtrX64(outLast, sizeof(__int64))) {
        return false;
    }
    const uintptr_t byteSpan = (uintptr_t)outLast - (uintptr_t)outFirst;
    if ((byteSpan & 7u) != 0u) return false;
    outCount = (size_t)(byteSpan >> 3);
    return outCount > 0 && outCount <= 65536u;
}

static bool IsSiteInWorldConstructions(__int64 worldPtr, __int64 targetBld)
{
    if (!targetBld) return false;
    __int64* cBeg = *(__int64**)(worldPtr + WORLD_CONSTRUCTIONS_OFFSET);
    __int64* cEnd = *(__int64**)(worldPtr + WORLD_CONSTRUCTIONS_OFFSET + 8);
    if (!cBeg && g_exeBase) {
        cBeg = *(__int64**)((uintptr_t)g_exeBase + VEC_CONSTRUCTIONS_BEGIN_RVA);
        cEnd = *(__int64**)((uintptr_t)g_exeBase + VEC_CONSTRUCTIONS_END_RVA);
    }
    if (!cBeg || !cEnd || cEnd <= cBeg) return false;
    const uintptr_t byteSpan = (uintptr_t)cEnd - (uintptr_t)cBeg;
    if ((byteSpan & 7u) != 0u) return false;
    const size_t n = (size_t)(byteSpan >> 3);
    if (n == 0 || n > 2000000u) return false;
    for (size_t i = 0; i < n; ++i) {
        if (cBeg[i] == targetBld) return true;
    }
    return false;
}

typedef void (__fastcall* LevellingTerrainMaskFn)(void* terrain);
typedef void (*RecomputeLevellingFn)(__int64, __int64, __int64, unsigned char, unsigned char);

static bool ResolveTerrainMaskBracket(void*& outTerrain,
                                      LevellingTerrainMaskFn& outOpenFn,
                                      LevellingTerrainMaskFn& outCloseFn)
{
    outTerrain = nullptr;
    outOpenFn = nullptr;
    outCloseFn = nullptr;
    if (!g_exeBase) return false;
    unsigned char* enginePtr = nullptr;
    if (!SafeReadPod(g_exeBase + ENGINE_RVA, &enginePtr) ||
        !enginePtr || !IsPointerLikeX64((uint64_t)(uintptr_t)enginePtr)) {
        return false;
    }
    if (!SafeReadPod(enginePtr + ENGINE_TERRAIN_OFFSET, &outTerrain) ||
        !outTerrain || !IsPointerLikeX64((uint64_t)(uintptr_t)outTerrain)) {
        outTerrain = nullptr;
        return false;
    }
    if (!SafeReadPod(g_exeBase + IMPORT_TERRAIN_MASK_OPEN_RVA, &outOpenFn) ||
        !SafeReadPod(g_exeBase + IMPORT_TERRAIN_MASK_CLOSE_RVA, &outCloseFn)) {
        outOpenFn = nullptr;
        outCloseFn = nullptr;
        return false;
    }
    return IsPointerLikeX64((uint64_t)(uintptr_t)outOpenFn) &&
           IsPointerLikeX64((uint64_t)(uintptr_t)outCloseFn);
}

void BuildSync_DrainPendingLevellingQueue(__int64 worldPtr)
{
    if (!g_exeBase || !IsPointerLikeX64((uint64_t)worldPtr)) return;
    if (!SafeOriginalBytesMatch(g_exeBase + RECOMPUTE_LEVELLING_RVA,
                                kRecomputeLevellingExpect,
                                sizeof(kRecomputeLevellingExpect)) &&
        !IsMockLevellingTrampolineStub(g_exeBase + RECOMPUTE_LEVELLING_RVA)) {
        return;
    }
    const RecomputeLevellingFn recomputeFn =
        reinterpret_cast<RecomputeLevellingFn>(g_exeBase + RECOMPUTE_LEVELLING_RVA);
    void* terrain = nullptr;
    LevellingTerrainMaskFn maskOpenFn = nullptr;
    LevellingTerrainMaskFn maskCloseFn = nullptr;
    const bool canBracketMask = ResolveTerrainMaskBracket(terrain, maskOpenFn, maskCloseFn);

    DiagLog_BeginSafeSeh();
    __try {
        __int64* qFirst = nullptr;
        __int64* qLast = nullptr;
        size_t qCount = 0;
        if (ReadWorldLevellingQueueBounds(worldPtr, qFirst, qLast, qCount)) {
            bool maskOpened = false;
            __try {
                if (canBracketMask) {
                    maskOpenFn(terrain);
                    maskOpened = true;
                }
                for (size_t idx = 0; idx < 65536u; ++idx) {
                    if (!ReadWorldLevellingQueueBounds(worldPtr, qFirst, qLast, qCount) || idx >= qCount) {
                        break;
                    }
                    const __int64 site = qFirst[idx];
                    if (IsSiteInWorldConstructions(worldPtr, site)) {
                        recomputeFn(worldPtr, site, 0, 0, 0);
                    }
                }
            } __finally {
                if (maskOpened) {
                    maskCloseFn(terrain);
                }
            }
            *(__int64**)(worldPtr + WORLD_LEVELLING_QUEUE_END_OFF) =
                *(__int64**)(worldPtr + WORLD_LEVELLING_QUEUE_BEGIN_OFF);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

void BuildSync_DrainPendingLevellingQueue()
{
    if (!g_exeBase) return;
    BuildSync_DrainPendingLevellingQueue(reinterpret_cast<__int64>(g_exeBase + UNIVERSAL_THIS_RVA));
}

struct NormalizedPlacementStepOut {
    int clickResult[3];
    int finalResult[3];
    int newCount;
    bool placed;
    bool withRoads;
};

static bool RunInNormalizedPlacementEnv(const BuildSyncMsg& msg, int effOwner, bool commitClick,
                                        NormalizedPlacementStepOut* out)
{
    memset(out, 0, sizeof(*out));
    out->clickResult[0] = out->finalResult[0] = 1;
    if (!g_origUniversal || !g_exe) return false;

    __int64 thisPtr = GetPlacementManagerThisPtr();
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        char typeName[64] = {};
        strncpy_s(typeName, msg.typeName, _TRUNCATE);
        const bool ctrlHeld = (msg.pickModes & BUILD_PLACE_PICK_NO_AUTOCONN) != 0;
        PlacementReplayContext ctx = {};
        __try {
            BeginPlacementReplayContext((uintptr_t)g_exe, thisPtr, msg, typeName, true, true, &ctx);
            if (commitClick) SnapshotBeforePlacement();
            InputBlock_BeginNeutral();
            InputBlock_BeginNeutralSlowRotate(ctrlHeld);
            RoadSync_BeginPlacementPlannedOwnerScope(effOwner);
            const bool scoped = ViewListScope_BeginPlacement(
                msg.cursorX - PLACE_SCOPE_MARGIN, msg.cursorZ - PLACE_SCOPE_MARGIN,
                msg.cursorX + PLACE_SCOPE_MARGIN, msg.cursorZ + PLACE_SCOPE_MARGIN,
                effOwner);
            if (!scoped && commitClick) {
                Logf("republicmp  BUILD_SYNC: WARNING ViewListScope_BeginPlacement failed for placement type=[%s]", typeName);
            }
            LocalBuilds_BeginBuildingPlacement();
            if (commitClick) InterlockedIncrement(&g_applyingRemote);
            PlacementCollision_ResetLastHitDiag();
            PlacementCollision_BeginScope(true);
            unsigned char* pressed = (unsigned char*)((uintptr_t)g_exe + LMB_JUST_PRESSED_RVA);
            const int* result = (const int*)(thisPtr + PLACEMENT_RESULT_OFFSET);
            float delta = 0.0f;
            __try {
                *pressed = commitClick ? 1 : 0;
                g_origUniversal(thisPtr, typeName, 0, 0, msg.param5, 0xffffffff, 0, 0);
                *pressed = 0;
                memcpy(out->clickResult, result, sizeof(out->clickResult));
                memcpy(out->finalResult, result, sizeof(out->finalResult));
                if (commitClick) {
                    out->placed = out->withRoads =
                        PickMainNewObject(msg.cursorX, msg.cursorZ, &out->newCount, &delta) != nullptr;
                    if (!out->placed && ctrlHeld) {
                        SnapshotBeforePlacement();
                        g_origUniversal(thisPtr, typeName, 0, 1, msg.param5, 0xffffffff, 0, 1);
                        memcpy(out->finalResult, result, sizeof(out->finalResult));
                        out->placed = PickMainNewObject(msg.cursorX, msg.cursorZ, &out->newCount, &delta) != nullptr;
                    }
                    if (!out->placed && ctrlHeld && result[0] == 10) {
                        SnapshotBeforePlacement();
                        *pressed = 1;
                        g_origUniversal(thisPtr, typeName, 1, 1, msg.param5, 0xffffffff, 1, 1);
                        *pressed = 0;
                        memcpy(out->finalResult, result, sizeof(out->finalResult));
                        out->placed = PickMainNewObject(msg.cursorX, msg.cursorZ, &out->newCount, &delta) != nullptr;
                    }
                }
                ok = true;
            } __finally {
                *pressed = 0;
                PlacementCollision_EndScope(true);
                if (commitClick) InterlockedDecrement(&g_applyingRemote);
                LocalBuilds_EndBuildingPlacement();
                if (scoped) ViewListScope_End();
                (void)RoadSync_EndPlacementPlannedOwnerScope(effOwner);
                InputBlock_EndNeutralSlowRotate(ctrlHeld);
                InputBlock_EndNeutral();
            }
            if (commitClick) {
                const int cmdOwner = TwoStates_GetCommandOwner();
                if (out->placed) {
                    RegisterNewPlacedBuildingOwners(cmdOwner != 0 ? cmdOwner : TwoStates_LocalState());
                    if (Determinism_IsActive()) {
                        BuildSync_DrainPendingLevellingQueue(thisPtr);
                    }
                } else {
                    LogPlacementRefusalDiag("command placement", typeName, msg,
                                            out->clickResult[0] != 0 ? out->clickResult : out->finalResult);
                }
                char modeText[96];
                char made[320];
                DescribeNewObjects(msg.cursorX, msg.cursorZ, made, sizeof(made));
                Logf("republicmp  BUILD_SYNC: command placement type=[%s] pay=%s cursor=(%.2f,%.2f,%.2f) noAutoConn=%d - %s (objects %d, click result %d,%d,%d, result %d,%d,%d) %s",
                     typeName, BuildMode_Describe(msg.mode, modeText, sizeof(modeText)),
                     msg.cursorX, msg.cursorY, msg.cursorZ, ctrlHeld ? 1 : 0,
                     out->withRoads ? "placed by the click frame"
                                    : out->placed ? "placed by the replay call, without access roads"
                                                  : "refused by the engine",
                     out->newCount,
                     out->clickResult[0], out->clickResult[1], out->clickResult[2],
                     out->finalResult[0], out->finalResult[1], out->finalResult[2], made);
            } else if (out->finalResult[0] != -1) {
                LogPlacementRefusalDiag("local press validation", typeName, msg, out->finalResult);
            }
        } __finally {
            EndPlacementReplayContext(&ctx);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Logf("republicmp  BUILD_SYNC: <exception making a placement command>");
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

bool BuildSync_ValidatePlacementInReplayContext(const BuildSyncMsg& msg, int outResult[3])
{
    const int effOwner = TwoStates_IsActive() ? TwoStates_LocalState() : 0;
    NormalizedPlacementStepOut step = {};
    const bool ok = RunInNormalizedPlacementEnv(msg, effOwner, false, &step);
    if (outResult) {
        memcpy(outResult, step.finalResult, sizeof(step.finalResult));
    }
    return ok && step.finalResult[0] == -1;
}

bool BuildSync_ApplyPlacementCommand(const BuildSyncMsg& msg)
{
    if (!IsRemoteBuildingPlacementModAllowed(g_exeBase, msg.typeName)) {
        return false;
    }
    const int cmdOwner = TwoStates_GetCommandOwner();
    if (TwoStates_IsActive() && cmdOwner != 0 &&
        !TwoStates_CanBuildAt(msg.cursorX, msg.cursorZ, cmdOwner)) {
        Logf("republicmp  BUILD_SYNC: command placement type=[%s] cursor=(%.2f,%.2f,%.2f) - refused (foreign territory owner=%d)",
             msg.typeName, msg.cursorX, msg.cursorY, msg.cursorZ, cmdOwner);
        return false;
    }
    if (msg.terrainFence > 0 && TerrainSync_IsConnected() && !TerrainSync_FenceReached(msg.terrainFence)) {
        TerrainSync_Tick();
    }
    const int effOwner = TwoStates_IsActive()
        ? ((cmdOwner == 1 || cmdOwner == 2) ? cmdOwner : TwoStates_LocalState())
        : 0;
    NormalizedPlacementStepOut step = {};
    (void)RunInNormalizedPlacementEnv(msg, effOwner, true, &step);
    return step.placed;
}

bool BuildSync_ApplyDemolishCommand(const BuildSyncMsg& msg)
{
    return ApplyOneRemoteDemolish(GetPlacementManagerThisPtr(), msg);
}

// A received placement/demolition waiting to be applied.
struct PendingPlacement {
    BuildSyncMsg msg;
    std::shared_ptr<RoadSyncSegment> road; // BUILD_SYNC_KIND_ACCESS_ROAD
    int attempts;               // failed attempts so far
    unsigned long long notBeforeMs; // GetTickCount64() of the next try
    unsigned long long fenceWaitStartMs; // 0 = not waiting for the terrain fence yet
};
static std::vector<PendingPlacement> g_pending;

// Buildings whose placement was given up (sender's main object position).
// Their access road comes right after them; built alone it is a path to
// nowhere that the sender doesn't have.
#define GAVE_UP_KEEP 16
static float g_gaveUpAt[GAVE_UP_KEEP][3];
static int g_gaveUpCount = 0;

static bool PortOnGivenUpBuilding(const RoadSyncBuildingPort& port)
{
    if (!port.valid) return false;
    for (int i = 0; i < g_gaveUpCount && i < GAVE_UP_KEEP; i++)
        if (fabsf(g_gaveUpAt[i][0] - port.bldPos[0]) < 0.5f && fabsf(g_gaveUpAt[i][2] - port.bldPos[2]) < 0.5f &&
            fabsf(g_gaveUpAt[i][1] - port.bldPos[1]) < 1.0f)
            return true;
    return false;
}
static bool g_warnedWorldNotLoaded = false;

void BuildSync_Tick()
{
    EnterCriticalSection(&g_queueLock);
    std::vector<BuildSyncMsg> speedMsgs;
    for (const BuildWireItem& in : g_incoming) {
        const BuildSyncMsg& msg = in.msg;
        // Speed is not world state - applied at once, never behind a
        // placement waiting for its terrain or a retry.
        if (msg.kind == BUILD_SYNC_KIND_SPEED_SET || msg.kind == BUILD_SYNC_KIND_SPEED_REQUEST ||
            msg.kind == BUILD_SYNC_KIND_SPEED_BOOST || msg.kind == BUILD_SYNC_KIND_TIME ||
            msg.kind == BUILD_SYNC_KIND_MONEY || msg.kind == BUILD_SYNC_KIND_SETTING ||
            msg.kind == BUILD_SYNC_KIND_WEATHER || msg.kind == BUILD_SYNC_KIND_STATE) {
            speedMsgs.push_back(msg);
            continue;
        }
        PendingPlacement p = { msg, in.road, 0, 0, 0 };
        g_pending.push_back(p);
    }
    g_incoming.clear();
    LeaveCriticalSection(&g_queueLock);

    for (const BuildSyncMsg& m : speedMsgs) {
        if (m.kind == BUILD_SYNC_KIND_TIME) GameSpeed_OnRemoteTime(m.speed, m.speedSaved, m.timeProgress);
        else if (m.kind == BUILD_SYNC_KIND_STATE) SyncCheck_OnRemote(m.state);
        else if (m.kind == BUILD_SYNC_KIND_WEATHER) Weather_OnRemote(m.weather);
        else if (m.kind == BUILD_SYNC_KIND_MONEY) Money_OnRemote(m.moneyRub, m.moneyUsd);
        else if (m.kind == BUILD_SYNC_KIND_SETTING) SettingsSync_OnRemote(m.setting);
        else GameSpeed_OnRemote(m.kind, m.speed, m.speedSaved, m.speedTurbo);
    }

    FlushOutbound();

    // Pay flags: only while connected and in the world (the sync screen and
    // a fresh load would otherwise look like changes).
    if (g_connected && !SyncBlock_IsActive() && IsWorldLoaded()) {
        ULONGLONG nowMs = GetTickCount64();
        if (nowMs - g_lastPayScanMs >= PAY_SCAN_INTERVAL_MS) {
            g_lastPayScanMs = nowMs;
            ScanPayFlags();
        }
    } else {
        g_payFlags.clear();
    }

    if (g_pending.empty()) return;

    if (!IsWorldLoaded()) {
        if (!g_warnedWorldNotLoaded) {
            Logf("republicmp  BUILD_SYNC: %zu remote placement(s) held until the world is loaded", g_pending.size());
            g_warnedWorldNotLoaded = true;
        }
        return;
    }
    g_warnedWorldNotLoaded = false;

    __int64 thisPtr = GetPlacementManagerThisPtr();

    // Applied in arrival order; a refused placement is retried after
    // RETRY_DELAY_MS, and later ones wait behind it so order is kept.
    unsigned long long now = GetTickCount64();
    // A window or menu open on this PC no longer holds the other player's
    // buildings (replay_menus.h); the join screen still does.
    if (SyncBlock_IsActive()) return;
    ReplayUiScope replayUi;
    static bool s_loggedWindow = false;
    if (replayUi.WasBlocked() != s_loggedWindow) {
        s_loggedWindow = replayUi.WasBlocked();
        if (s_loggedWindow) Logf("republicmp  BUILD_SYNC: a window is open here - replaying with menus closed");
    }
    while (!g_pending.empty()) {
        PendingPlacement& p = g_pending.front();
        if (now < p.notBeforeMs) break;
        if (!TerrainSync_FenceReached(p.msg.terrainFence)) {
            if (!p.fenceWaitStartMs) p.fenceWaitStartMs = now;
            if (now - p.fenceWaitStartMs < BUILD_SYNC_FENCE_TIMEOUT_MS) break;
            Logf("republicmp  BUILD_SYNC: terrain fence %d not reached after %dms - applying anyway",
                 p.msg.terrainFence, BUILD_SYNC_FENCE_TIMEOUT_MS);
        }
        // Construction controls do not go through the placement function, so
        // the game's UI blocking it (any open window - the construction
        // site's own included, which is exactly where a player watches
        // them) must not hold them: that delayed "stop" / "finish with
        // money" until the receiver closed the window.
        if (p.msg.kind == BUILD_SYNC_KIND_PAY) {
            ApplyOneRemotePay(thisPtr, p.msg);
            g_pending.erase(g_pending.begin());
            continue;
        }
        if (p.msg.kind == BUILD_SYNC_KIND_DEMOLISH) {
            ApplyOneRemoteDemolish(thisPtr, p.msg);
            g_pending.erase(g_pending.begin());
            continue;
        }
        // Everything else stays queued (in order) while the placement
        // function is blocked.
        if (PlacementGuardBusy(thisPtr)) break;
        if (p.msg.kind == BUILD_SYNC_KIND_ACCESS_ROAD) {
            // Not into a manager the local player is dragging with.
            if (LocalBuilds_IsToolDragActive()) break;
            if (p.road && (PortOnGivenUpBuilding(p.road->startPort) || PortOnGivenUpBuilding(p.road->endPort))) {
                Logf("republicmp  BUILD_SYNC: access road at (%.2f,%.2f,%.2f) skipped - its building was not placed here",
                     p.msg.x, p.msg.y, p.msg.z);
                g_pending.erase(g_pending.begin());
                continue;
            }
            int selfRoads = p.road ? SelfConnectedRoads(p.road->startPort) + SelfConnectedRoads(p.road->endPort) : 0;
            if (selfRoads > 0 && p.road->category == ROAD_SYNC_CATEGORY_ROAD) {
                Logf("republicmp  BUILD_SYNC: access road at (%.2f,%.2f,%.2f) skipped - the placement already laid %d road segment(s) for its building here%s",
                     p.msg.x, p.msg.y, p.msg.z, selfRoads,
                     RoadSync_SegmentExists(*p.road) ? " (same as the sender's)" : " (DIFFERENT route from the sender's)");
                g_pending.erase(g_pending.begin());
                continue;
            }
            BuildMode mine = BuildMode_Read();
            BuildMode_Write(p.msg.mode);
            int pathsBefore = RoadSync_SegmentCount(thisPtr, ROAD_SYNC_CATEGORY_PEDESTRIAN);
            bool ok = p.road && RoadSync_ApplySegmentForBuild(*p.road);
            int pathsAdded = RoadSync_SegmentCount(thisPtr, ROAD_SYNC_CATEGORY_PEDESTRIAN) - pathsBefore;
            BuildMode_Write(mine);
            char theirsText[96], mineText[96];
            const RoadSyncCategoryInfo* catInfo = p.road ? RoadSync_GetCategoryInfo(p.road->category) : nullptr;
            Logf("republicmp  BUILD_SYNC: access road %s at (%.2f,%.2f,%.2f) %s, footpath segments %+d, pay=%s (mine: %s)",
                 catInfo ? catInfo->name : "?",
                 p.msg.x, p.msg.y, p.msg.z, ok ? "built" : "REJECTED by the engine", pathsAdded,
                 BuildMode_Describe(p.msg.mode, theirsText, sizeof(theirsText)),
                 BuildMode_Describe(mine, mineText, sizeof(mineText)));
            g_pending.erase(g_pending.begin());
            continue;
        }
        if (ApplyOneRemotePlacement(thisPtr, p.msg, p.attempts + 1)) {
            g_pending.erase(g_pending.begin());
            continue;
        }
        if (++p.attempts >= BUILD_SYNC_MAX_APPLY_ATTEMPTS) {
            BuildSyncStatus("[BUILD_SYNC] gave up on [%s] at (%.1f, %.1f) after %d attempts",
                            p.msg.typeName, p.msg.cursorX, p.msg.cursorZ, p.attempts);
            float* at = g_gaveUpAt[g_gaveUpCount++ % GAVE_UP_KEEP];
            at[0] = p.msg.x; at[1] = p.msg.y; at[2] = p.msg.z;
            g_pending.erase(g_pending.begin());
            continue;
        }
        p.notBeforeMs = now + RETRY_DELAY_MS;
        break;
    }
}
