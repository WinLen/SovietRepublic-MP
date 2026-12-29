// SPDX-License-Identifier: GPL-3.0-only
// Build sync: network replication of building placements and demolitions.
//
// Sending side: world_sync/networks/local_builds.cpp's placement hook sends one
// BuildSyncMsg per building the local player creates. It carries the
// placement INPUTS of the creating call - cursor position (thisPtr+0xf6c..f74),
// yaw (thisPtr+0xf94) and param_5 - plus the resulting main object's position
// and rotation for verification.
//
// Receiving side: the same placement function (FUN_1402bade0) is called with
// the sender's inputs and mirror state, so the engine redoes snapping,
// auto-connections and helper objects itself. The main new object then gets
// the sender's exact rotation (the engine smooths yaw, so the input alone
// lands within ~1-3 degrees). The function silently does nothing while the
// tool guard bytes are set (blocking UI, window activation), so placements
// wait for them to clear and a refused placement is retried a few times.
//
// "Finish with rubles / dollars" on an existing construction site: every
// building has two pay flags (building+0x608 rubles, +0x609 dollars) that the
// construction-site window and placement-with-money set; FUN_140160550(this,
// building, rub, usd) writes them and runs FUN_140161440 on the building.
// The buildings list is scanned every PAY_SCAN_INTERVAL_MS; a change right
// after a local click - on or off - is sent (BUILD_SYNC_KIND_PAY) and the
// receiver calls FUN_140160550 on its building with the same flags. The
// window's "stop construction" (+0x879, FUN_140160570 / continue
// FUN_140161440) travels in the same message. Changes the game makes by
// itself (it clears the flags when construction ends) are not sent.
//
// Demolitions (world_sync/buildings/demolish_hook) travel on the same connection as
// BUILD_SYNC_KIND_DEMOLISH, so a demolition never overtakes the placement of
// the building it removes. The receiver finds its building by position and
// type category and runs the engine's demolish function with the sender's
// flags; a building that is already gone is skipped.
//
// Every message carries a terrain fence (see terrain_sync.h) and is applied
// only after the terrain edits made before it.
//
// Transport: one dedicated TCP connection (BUILD_SYNC_PORT), fixed-size
// messages, symmetric (either side sends). Placements made while
// disconnected are queued. Both machines must run the same build.
#pragma once

#include "tesmio_plugin.h"
#include "../../core/host_config.h"
#include "../networks/road_sync.h" // RoadSyncSegment (access roads)
#include "build_mode.h"
#include "../../lockstep/world_refs.h" // RouteRef
#include "../../session/sync_check.h" // SyncCheckWire
#include "../../session/weather.h" // WeatherWire
#include "../../session/settings_sync.h" // SettingWire

#define BUILD_SYNC_PORT 5557
#define BUILD_SYNC_TEST_HOST_IP REPUBLICMP_HOST_IP

#define BUILD_SYNC_KIND_PLACE 0
#define BUILD_SYNC_KIND_DEMOLISH 1
#define BUILD_SYNC_KIND_SPEED_SET 2     // host -> client: game speed (session/game_speed)
#define BUILD_SYNC_KIND_SPEED_REQUEST 3 // client -> host: the client changed the speed
#define BUILD_SYNC_KIND_SPEED_BOOST 4   // either way: sender's Hyper/Plaid boost (speed field)
#define BUILD_SYNC_KIND_TIME 5          // host -> client: game clock (speed=day, speedSaved=year, timeProgress)
#define BUILD_SYNC_KIND_ACCESS_ROAD 6   // a road the previous building laid itself; a RoadSyncSegment follows on the wire
#define BUILD_SYNC_KIND_PAY 7           // construction controls: finish with rubles/dollars, stop (speed=rub, speedSaved=usd, speedTurbo=stopped)
#define BUILD_SYNC_KIND_WEATHER 12      // host -> client: the weather block (session/weather)
#define BUILD_SYNC_KIND_MONEY 8         // host -> client: both balances (moneyRub, moneyUsd; session/money)
#define BUILD_SYNC_KIND_RESYNC 9        // host -> client: the host closes the channels for a re-sync (session/save_sync)
#define BUILD_SYNC_KIND_STATE 10        // client -> host: hourly state summary (session/sync_check)
#define BUILD_SYNC_KIND_SETTING 11      // either way: a building window setting (session/settings_sync)

// Bit flags carried in BuildSyncMsg::pickModes (sizeof(BuildSyncMsg) unchanged).
constexpr int BUILD_PLACE_PICK_MODE_A      = 0x01; // WORLD + WORLD_PICK_MODE_A_OFFSET (0xF6A0)
constexpr int BUILD_PLACE_PICK_MODE_B      = 0x02; // WORLD + WORLD_PICK_MODE_B_OFFSET (0xF738)
constexpr int BUILD_PLACE_PICK_NO_AUTOCONN = 0x04; // sender held INPUT_BIND_BUILDING_SLOW_ROTATE (Ctrl)

struct BuildSyncMsg {
    int kind;                   // BUILD_SYNC_KIND_*
    int terrainFence;           // TerrainSync_GetFenceSeq() at send
    BuildMode mode;             // PLACE / ACCESS_ROAD / DEMOLISH: sender's rubles/dollars/realistic choice
    float x, y, z;              // PLACE: main object position (verification only); DEMOLISH: the building (obj+0x350)
    float rotSin, rotCos;       // main object yaw (obj+0x340 / obj+0x348)
    char typeName[64];          // building type, e.g. "residental_brick_1"
    float cursorX, cursorY, cursorZ; // placement cursor of the creating call
    float cursorRot;            // placement yaw input (radians)
    unsigned long long param5;  // the creating call's param_5
    int mirrored;               // building mirrored (thisPtr+0x11db1 after the call)
    // DEMOLISH only
    int demolishCategory;       // *(obj+0x318)+0x360, -1 = unknown
    unsigned long long demolishArgs[5]; // FUN_140168730's p3..p7, raw
    unsigned char demolishEb1;  // *(BYTE*)(building + 0xEB1) before call
    unsigned char demolishShift; // *(int*)(g_exeBase + 0x9D5A08) != 0
    unsigned char demolishCtrl;  // *(int*)(g_exeBase + 0x9D5A0C) != 0
    unsigned char fromDialog424; // callerRva == 0x7FD000 (dialog 0x424 confirmation)
    unsigned char autoSearchOffices; // *(BYTE*)(thisPtr + 0xC798)
    unsigned char assignFromTool; // callerRva == 0x1DAA78 || callerRva == 0x1DAFFE ("building_adddemolition")
    unsigned char assignPriority; // *(BYTE*)(g_exeBase + 0xA54BAD) (Ctrl held in demolition office tool)
    unsigned char assignIsDemolishOffice; // office category == 104
    int sliderValue;            // 0x0FF6A0(*(void**)(thisPtr + 0xC790))
    RouteRef assignOffice;      // Ref_Building(*(U64*)(thisPtr + 0xD298))
    float assignDist;           // *(float*)(thisPtr + 0xF5C0) for 0x1DAFFE, 0.0f for 0x1DAA78
    // SPEED only
    int speed;                  // thisPtr+0x5a4
    int speedSaved;             // thisPtr+0x5a8
    int speedTurbo;             // thisPtr+0x5ac
    float timeProgress;         // TIME: thisPtr+0x59c
    // STATE only
    SyncCheckWire state;
    // WEATHER only
    WeatherWire weather;
    // MONEY only
    double moneyRub;            // thisPtr+0x588
    double moneyUsd;            // thisPtr+0x580
    // SETTING only
    SettingWire setting;
    // PLACE: bitmask of BUILD_PLACE_PICK_MODE_A (bit 0), BUILD_PLACE_PICK_MODE_B (bit 1),
    // and BUILD_PLACE_PICK_NO_AUTOCONN (bit 2, Ctrl suppresses all 8 auto-connect blocks).
    int pickModes;
};

// Longest a received message waits for its terrain fence before it is
// applied anyway.
#define BUILD_SYNC_FENCE_TIMEOUT_MS 3000

// A remote placement the engine refuses (no new building) is retried on the
// following frames up to this many times before it is dropped.
#define BUILD_SYNC_MAX_APPLY_ATTEMPTS 3

void BuildSync_Bind(const TsmHost* host);

// Sends a local placement, or queues it while disconnected. Game thread only.
void BuildSync_SendPlacement(const BuildSyncMsg& msg);

// Sends an access road the last placed building laid itself (always right
// after that building's placement). Game thread only.
void BuildSync_SendAccessRoad(const RoadSyncSegment& seg);

// Sends a local demolition (world_sync/buildings/demolish_hook). Game thread only.
void BuildSync_SendDemolish(const BuildSyncMsg& msg);

// Sends a game-speed message (dropped while not connected - the host
// re-sends its speed when the sync starts). Game thread only.
void BuildSync_SendSpeed(int kind, int speed, int speedSaved, int turbo);

// Sends the host's game clock (session/game_speed). Game thread only.
void BuildSync_SendTime(int day, int year, float progress);

// Sends the host's weather (session/weather). Game thread only.
void BuildSync_SendWeather(const WeatherWire& w);
// Sends the host's money balances (session/money). Game thread only.
void BuildSync_SendMoney(double rub, double usd);

// Announces a re-sync to the client (session/save_sync). Game thread only.
void BuildSync_SendResync();

// Sends the player's hourly state summary (session/sync_check). Game thread only.
void BuildSync_SendState(const SyncCheckWire& w);

// Sends a changed building setting (session/settings_sync). Game thread only.
void BuildSync_SendSetting(const SettingWire& w);

// True while a remote placement or demolition is being replayed.
bool BuildSync_IsApplyingRemote();

// Lockstep commands (lockstep/commands): a placement or a demolition made on
// every PC at a tick boundary, the clicking PC included. Main thread. True
// when the engine made it.
bool BuildSync_ApplyPlacementCommand(const BuildSyncMsg& msg);
bool BuildSync_ApplyDemolishCommand(const BuildSyncMsg& msg);

// Runs a non-committing UniversalPlacement validation dry-run inside the exact
// normalized placement replay context (WORLD_PRESET_CURVE_MODE_OFFSET=-1,
// cleared AUTO_CONN_CANDIDATES_VEC_RVA, normalized ray/eye/view-list/shortlist)
// so local click acceptance matches BuildSync_ApplyPlacementCommand 1:1.
bool BuildSync_ValidatePlacementInReplayContext(const BuildSyncMsg& msg, int outResult[3] = nullptr);

// Deterministically drains WORLD+0x11CF0 (pending ground-levelling sites queue,
// normally deferred to render frames at 0x3335EC and skipped while holding Shift
// at 0x33361D) inside Lockstep command boundaries, bracketed by C3D_TERRAIN mask
// open/close so Construction Offices (autoSearch=1) observe identical +0xE58/+0xE60
// groundworks stages across all peers.
void BuildSync_DrainPendingLevellingQueue(__int64 worldPtr);
void BuildSync_DrainPendingLevellingQueue();

// Last building pointer acted on by ApplyOneRemoteDemolish / BuildSync_ApplyDemolishCommand
// (0 if skipped, absent, or already removed). Used by lockstep/commands to drain
// immediate building deletions at command boundaries even while paused.
__int64 BuildSync_GetLastDemolishedBuilding();
void BuildSync_ClearLastDemolishedBuilding();

// Per-frame (game thread, Present hook): sends queued placements and applies
// received ones once the world is loaded.
void BuildSync_Tick();

// Connection control (UI / save-sync flow).
void BuildSync_StartHost();
void BuildSync_StartClient(const char* hostIp = nullptr); // nullptr = keep last IP

// Closes an active connection. Cannot interrupt an in-flight accept/connect.
void BuildSync_Reset();

bool BuildSync_IsConnected();
bool BuildSync_IsConnecting();
bool BuildSync_IsHostRole();
const char* BuildSync_GetTargetIp();

// True when typeName belongs to a local buildingeditor (userbuildings) type
// in the loaded building-types table.
bool BuildSync_IsEditorUserBuildingType(const char* typeName);

// Co-op guard for local/remote building placement: returns false (with a
// 1500ms-debounced localized toast) when typeName is an editor userbuilding
// during an active co-op session; always true in singleplayer.
bool BuildSync_CheckUserBuildingAllowed(const char* typeName);

// Unit-test helper: releases preview routes (+0x20 via 0x568EF0) and clears
// AUTO_CONN_CANDIDATES_VEC_RVA (0x9E1588 via 0x46C270); returns cleared count.
int BuildSync_ClearAutoConnCandidatesForTest(uintptr_t exeBase, __int64 thisPtr);

// Unit-test helper: inspects normalized in-replay globals (PRESET_CURVE_MODE_RVA,
// MIRROR_EFFECTIVE_OFFSET, SNAP_TARGET_PTR_OFFSET, HOVER_PORT_*, WORLD_PICK_MODE_*)
// inside BeginPlacementReplayContext..EndPlacementReplayContext.
void BuildSync_TestPlacementReplayContextNormalizeEx(uintptr_t exeBase, __int64 thisPtr,
                                                     const BuildSyncMsg& msg, const char* typeName,
                                                     int* outDuringCampaign,
                                                     unsigned char* outDuringMirrorEff,
                                                     long long* outDuringSnapTarget,
                                                     __int64* outDuringHoverBld,
                                                     int* outDuringHoverIdx,
                                                     unsigned char* outDuringPickA,
                                                     unsigned char* outDuringPickB);

// Unit-test helper: exercises ApplyPlacementDeterminismGuard / RestorePlacementDeterminismGuard,
// capturing in-guard static CAMERA_EYE_RVA (0xA33DD0), active *(C3D_CAMERA**)(exeBase + 0xA34DD0)
// + 0x80..0x88 (float[3]), and TIMER_RVA (0xA1EEF0, 16 bytes) before restoring.
void BuildSync_TestPlacementDeterminismGuard(uintptr_t exeBase, __int64 thisPtr,
                                             float cx, float cy, float cz,
                                             float outDuringStaticEye[3],
                                             float outDuringActiveCamPos[3],
                                             bool* outHadActiveCam,
                                             unsigned char outDuringTimer[16]);
