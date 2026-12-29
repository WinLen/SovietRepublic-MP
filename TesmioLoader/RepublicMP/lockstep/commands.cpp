// SPDX-License-Identifier: GPL-3.0-only
// See commands.h.
#include "commands.h"
#include "../determinism/determinism.h"
#include "../determinism/sim_patches.h"
#include "../world_sync/networks/road_sync.h"
#include "../world_sync/buildings/build_sync.h"
#include "../world_sync/buildings/demolish_hook.h"
#include "../world_sync/replay_menus.h"
#include "../world_sync/local_builds.h"
#include "../world_sync/vehicles/vehicle_soft_sync.h"
#include "lockstep_net.h"
#include "../game/input_block.h"
#include "../session/settings_sync.h"
#include "../world_sync/terrain/terrain_hook.h"
#include "purchase.h"
#include "route_tools.h"
#include "game_calls.h"
#include "line_accept.h"
#include "world_refs.h"
#include "vehicle_switches.h"
#include "building_switches.h"
#include "brush_tools.h"
#include "hover_tools.h"
#include "junction_accept.h"
#include "cargo_settings.h"
#include "source_slots.h"
#include "rename.h"
#include "../session/coop_plugin_sync.h"
#include "../session/two_states.h"
#include "../ui/lang.h"
#include "../ui/sync_block.h"
#include "../core/diag_log.h"
#include "../core/engine_rva.h"
#include "../core/safe_mem.h"
#include <vector>
#include <string.h>
#include <math.h>

#ifndef BLD_IS_DEMOLITION_SITE_OFFSET
#define BLD_IS_DEMOLITION_SITE_OFFSET 0xEA8u
#endif
#ifndef BLD_COLLAPSE_ACTIVE_OFFSET
#define BLD_COLLAPSE_ACTIVE_OFFSET 0x761u
#endif
#ifndef BLD_DEMOLISH_TIMER_OFFSET
#define BLD_DEMOLISH_TIMER_OFFSET 0xEACu
#endif
#ifndef BLD_CANCEL_DEMOLISH_OFFSET
#define BLD_CANCEL_DEMOLISH_OFFSET 0xEB0u
#endif

void Commands_Bind(const TsmHost* host)
{
    TsmBind(host);
    Purchase_Bind(host);
    RouteTools_Bind(host);
    GameCalls_Bind(host);
    LineAccept_Bind(host);
    WorldRefs_Bind(host);
    VehicleSwitches_Bind(host);
    BuildingSwitches_Bind(host);
    BrushTools_Bind(host);
    HoverTools_Bind(host);
    JunctionAccept_Bind(host);
    CargoSettings_Bind(host);
    SourceSlots_Bind(host);
    Rename_Bind(host);
    VehicleSoftSync_Bind(host);
    CoopPluginSync_Bind(host);
}

struct CommandData {
    static constexpr size_t kInlineCap = 128u;
    TsmSmallByteBuf<kInlineCap, size_t> buf;

    void Assign(const void* src, size_t size)
    {
        if (size == 0 || !src) {
            buf.AssignTwo(nullptr, 0u);
            return;
        }
        buf.AssignTwo(src, size);
    }

    const BYTE* Data() const { return buf.Data(); }
    BYTE* MutableData() { return buf.MutableData(); }
    size_t Size() const { return buf.Size(); }
};

struct Command {
    int kind;
    uint8_t stateOwner;     // 1..2 (TwoStates republic owner; always 1 in Mode=0)
    uint8_t senderPlayerId; // 1..10 in session, 0 in offline probe
    unsigned long long afterTick;
    unsigned seq;
    CommandData data;
};

static INIT_ONCE g_commandsLockOnce = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_commandsLock;
static INIT_ONCE g_playerFlushLockOnce = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_playerFlushLock;
static std::vector<Command> g_outbox;    // captured, not yet given a boundary
static std::vector<Command> g_record;    // probe run 1: made, in order
static size_t g_replayAt = 0;            // probe run 2: next recorded command
static size_t g_replayed = 0;
static volatile bool g_capturing = false;
static bool ApplyGameRules(const void* data, size_t size);
static bool g_replaying = false;
static volatile LONG g_applying = 0;
static DWORD g_applyThread = 0;
static volatile LONG64 g_applyEpoch = 0;
static unsigned g_seq = 0;
static int g_session = COMMANDS_OFF; // in a session the player keeps the host's commands in g_record

static void Lock()
{
    TsmEnsureCriticalSection(&g_commandsLockOnce, &g_commandsLock);
    EnterCriticalSection(&g_commandsLock);
}

static void Unlock()
{
    LeaveCriticalSection(&g_commandsLock);
}

static bool IsSessionSyncBlocked()
{
    return g_session != COMMANDS_OFF && SyncBlock_IsActive();
}

bool Commands_Capturing()
{
    return g_capturing;
}

bool Commands_IsApplying()
{
    return g_applying != 0;
}

bool Commands_TakeLocal()
{
    return g_capturing && !IsSessionSyncBlocked() && g_applying == 0 && !Determinism_InStepFrame();
}

unsigned long long Commands_ApplyEpoch()
{
    return (unsigned long long)InterlockedCompareExchange64(&g_applyEpoch, 0, 0);
}

bool Commands_TakeUi()
{
    return g_capturing && !IsSessionSyncBlocked() && !(g_applying != 0 && GetCurrentThreadId() == g_applyThread);
}

static const char* const kCmdKindNames[] = {
    "?",                              // 0
    "segment",                        // LS_CMD_SEGMENT (1)
    "upgrade",                        // LS_CMD_UPGRADE (2)
    "network demolition",             // LS_CMD_NET_DEMOLISH (3)
    "placement",                      // LS_CMD_PLACE (4)
    "building demolition",            // LS_CMD_DEMOLISH (5)
    "building setting",               // LS_CMD_SETTING (6)
    "start of planned construction",  // LS_CMD_PLAN_START (7)
    "group tool",                     // LS_CMD_GROUP_TOOL (8)
    "factory connection direction",   // LS_CMD_DIRECTION (9)
    "terrain edits",                  // LS_CMD_TERRAIN (10)
    "money",                          // LS_CMD_MONEY (11)
    "purchase",                       // LS_CMD_PURCHASE (12)
    "route tool",                     // LS_CMD_ROUTE (13)
    "window button",                  // LS_CMD_GAME_CALL (14)
    "line accept",                    // LS_CMD_LINE_ACCEPT (15)
    "vehicle setting",                // LS_CMD_VEHICLE_SWITCH (16)
    "window setting",                 // LS_CMD_BUILDING_SWITCH (17)
    "brush",                          // LS_CMD_BRUSH (18)
    "road hover tool",                // LS_CMD_HOVER (19)
    "junction accept",                // LS_CMD_JUNCTION (20)
    "game rules",                     // LS_CMD_GAME_RULES (21)
    "cargo settings",                 // LS_CMD_CARGO_SETTINGS (22)
    "source slots",                   // LS_CMD_SOURCE_SLOTS (23)
    "rename",                         // LS_CMD_RENAME (24)
    "ledger row",                     // LS_CMD_LEDGER (25)
    "inter-state money transfer",     // LS_CMD_STATE_TRANSFER (26)
    "vehicle soft sync",              // LS_CMD_VEHICLE_SOFT_SYNC (27)
    "bank loan",                      // LS_CMD_LOAN (28)
    "city deletion",                  // LS_CMD_CITY_DELETE (29)
    "research program",               // LS_CMD_RESEARCH (30)
    "office queue reorder",           // LS_CMD_OFFICE_REORDER (31)
    "space action",                   // LS_CMD_SPACE_ACTION (32)
    "plugin command",                 // LS_CMD_PLUGIN_OPAQUE (33)
};

static const char* KindName(int kind)
{
    const int n = (int)(sizeof(kCmdKindNames) / sizeof(kCmdKindNames[0]));
    return (kind > 0 && kind < n) ? kCmdKindNames[kind] : "?";
}

// Terrain brushes, their cost, and background soft-sync batches come frequently: not logged one by one.
static bool Frequent(int kind)
{
    return kind == LS_CMD_TERRAIN || kind == LS_CMD_MONEY || kind == LS_CMD_BRUSH || kind == LS_CMD_LEDGER ||
           kind == LS_CMD_VEHICLE_SOFT_SYNC;
}

static void FlushPlayerOutbox()
{
    TsmScopedCsLock flushLock(&g_playerFlushLockOnce, &g_playerFlushLock);
    std::vector<Command> mine;
    Lock();
    if (g_session == COMMANDS_PLAYER && !g_replaying && !g_outbox.empty()) {
        mine.swap(g_outbox);
    }
    Unlock();
    for (const Command& c : mine) {
        LockstepNet_SendCommand(c.kind, 0, c.data.Data(), c.data.Size());
    }
}

static int EffectiveLocalPlayerId()
{
    const int netId = LockstepNet_LocalPlayerId();
    if (netId > 0) return netId;
    if (g_session == COMMANDS_HOST) return 1;
    if (g_session == COMMANDS_PLAYER) return 2;
    return 0;
}

static bool IsCommandRemoteForLocalPlayer(const Command& c)
{
    if (c.senderPlayerId == 0u) return false;
    return static_cast<int>(c.senderPlayerId) != EffectiveLocalPlayerId();
}

void Commands_Submit(int kind, const void* data, size_t size)
{
    if (!g_capturing || IsSessionSyncBlocked()) return;
    Command c;
    c.kind = kind;
    const int localPid = EffectiveLocalPlayerId();
    const bool isProbe = (g_session == COMMANDS_OFF && LockstepNet_LocalPlayerId() == 0);
    c.senderPlayerId = isProbe ? 0u : static_cast<uint8_t>((localPid > 0) ? localPid : 1);
    c.stateOwner = (TwoStates_IsActive() && TwoStates_LocalState() == 2) ? 2u : 1u;
    c.afterTick = 0;
    c.seq = 0;
    c.data.Assign(data, size);
    Lock();
    g_outbox.push_back(std::move(c));
    const bool flushNow = (g_session == COMMANDS_PLAYER && !g_replaying && LockstepNet_IsConnected());
    Unlock();
    if (!Frequent(kind)) Logf("republicmp  LOCKSTEP: %s captured - made at the next boundary", KindName(kind));
    if (flushNow) {
        FlushPlayerOutbox();
    }
}

// The republic's balances: world +0x588 rubles, +0x580 dollars (doubles).
#define MONEY_RUB_RVA (0xA1EF20 + 0x5B0)
#define MONEY_USD_RVA (0xA1EF20 + 0x5A8)
static double* Rubles() { return (double*)(g_exeBase + MONEY_RUB_RVA); }
static double* Dollars() { return (double*)(g_exeBase + MONEY_USD_RVA); }

static bool ApplyMoney(const LsMoneyDelta& d)
{
    *Rubles() += d.rubles;
    *Dollars() += d.dollars;
    return true;
}

static bool g_madeThisFrame = false;

static bool ApplySegmentCommand(const void* p, size_t n)
{
    if (n < ROAD_SYNC_MSG_HEADER_BYTES || n > sizeof(RoadSyncMsg)) return false;
    static RoadSyncMsg s_segMsg;
    memset(&s_segMsg, 0, sizeof(s_segMsg));
    memcpy(&s_segMsg, p, n);
    if (!RoadSync_PointCountValid(s_segMsg.seg.pointCount)) return false;
    if (n != sizeof(RoadSyncMsg) && n != ROAD_SYNC_MSG_HEADER_BYTES + RoadSync_PointBytes(s_segMsg.seg.pointCount))
        return false;
    return RoadSync_ApplyCommandSegment(s_segMsg);
}

static bool ApplyNetDemolishCommand(const void* p, size_t n)
{
    if (n == sizeof(RoadSyncDemolishMsg)) {
        const RoadSyncDemolishMsg& m = *(const RoadSyncDemolishMsg*)p;
        bool ok = RoadSync_ApplyCommandDemolish(m);
        LocalBuilds_DemolishMade(m);
        return ok;
    }
    if (n == sizeof(LsDemolishHoverMsg)) {
        const LsDemolishHoverMsg& h = *(const LsDemolishHoverMsg*)p;
        bool ok = RoadSync_ApplyCommandDemolishHover(h);
        LocalBuilds_DemolishMade(h.m, &h.hover);
        return ok;
    }
    return false;
}

typedef bool (*RawCmdHandlerFn)(const void*, size_t);

struct RawCmdHandlerEntry {
    int kind;
    RawCmdHandlerFn fn;
};

static bool ApplyResearchCommand(const void* p, size_t n)
{
    return n == sizeof(LsResearchCommand) && TwoStates_ApplyResearchCommand(*(const LsResearchCommand*)p);
}

static const RawCmdHandlerEntry kRawCmdHandlers[] = {
    { LS_CMD_SEGMENT, ApplySegmentCommand },
    { LS_CMD_NET_DEMOLISH, ApplyNetDemolishCommand },
    { LS_CMD_TERRAIN, TerrainHook_ApplyCommand },
    { LS_CMD_PURCHASE, Purchase_ApplyCommand },
    { LS_CMD_ROUTE, RouteTools_ApplyCommand },
    { LS_CMD_GAME_CALL, GameCalls_ApplyCommand },
    { LS_CMD_LINE_ACCEPT, LineAccept_ApplyCommand },
    { LS_CMD_VEHICLE_SWITCH, VehicleSwitches_ApplyCommand },
    { LS_CMD_BUILDING_SWITCH, BuildingSwitches_ApplyCommand },
    { LS_CMD_BRUSH, BrushTools_ApplyCommand },
    { LS_CMD_HOVER, HoverTools_ApplyCommand },
    { LS_CMD_JUNCTION, JunctionAccept_ApplyCommand },
    { LS_CMD_GAME_RULES, ApplyGameRules },
    { LS_CMD_CARGO_SETTINGS, CargoSettings_ApplyCommand },
    { LS_CMD_SOURCE_SLOTS, SourceSlots_ApplyCommand },
    { LS_CMD_RENAME, Rename_ApplyCommand },
    { LS_CMD_LEDGER, BrushTools_ApplyLedger },
    { LS_CMD_VEHICLE_SOFT_SYNC, VehicleSoftSync_ApplyCommand },
    { LS_CMD_CITY_DELETE, Rename_ApplyDeleteCommand },
    { LS_CMD_RESEARCH, ApplyResearchCommand },
    { LS_CMD_OFFICE_REORDER, GameCalls_ApplyOfficeReorderCommand },
    { LS_CMD_SPACE_ACTION, GameCalls_ApplySpaceActionCommand },
};

static bool DispatchCommandPayload(int kind, const void* p, size_t n, int senderPlayerId = 0, int stateOwner = 1)
{
    for (const RawCmdHandlerEntry& entry : kRawCmdHandlers) {
        if (entry.kind == kind) return entry.fn(p, n);
    }
    switch (kind) {
    case LS_CMD_UPGRADE:
        return n == sizeof(RoadSyncUpgradeMsg) && RoadSync_ApplyCommandUpgrade(*(const RoadSyncUpgradeMsg*)p);
    case LS_CMD_PLACE:
        return n == sizeof(BuildSyncMsg) && BuildSync_ApplyPlacementCommand(*(const BuildSyncMsg*)p);
    case LS_CMD_DEMOLISH:
        return n == sizeof(BuildSyncMsg) && BuildSync_ApplyDemolishCommand(*(const BuildSyncMsg*)p);
    case LS_CMD_SETTING:
        return n == sizeof(SettingWire) && SettingsSync_ApplyCommand(*(const SettingWire*)p);
    case LS_CMD_PLAN_START:
        return n == sizeof(RoadSyncPlanStartMsg) && RoadSync_ApplyCommandPlanStart(*(const RoadSyncPlanStartMsg*)p);
    case LS_CMD_GROUP_TOOL:
        return n == sizeof(RoadSyncGroupToolMsg) && RoadSync_ApplyCommandGroupTool(*(const RoadSyncGroupToolMsg*)p);
    case LS_CMD_DIRECTION:
        return n == sizeof(RoadSyncDirectionMsg) && RoadSync_ApplyCommandDirection(*(const RoadSyncDirectionMsg*)p);
    case LS_CMD_MONEY:
        return n == sizeof(LsMoneyDelta) && ApplyMoney(*(const LsMoneyDelta*)p);
    case LS_CMD_STATE_TRANSFER:
        return n == sizeof(LsStateTransfer) && TwoStates_ApplyTransferCommand(*(const LsStateTransfer*)p);
    case LS_CMD_LOAN:
        return n == sizeof(LsLoanCommand) && TwoStates_ApplyLoanCommand(*(const LsLoanCommand*)p);
    case LS_CMD_PLUGIN_OPAQUE:
        return CoopPluginSync_ApplyOpaqueCommand(p, n, senderPlayerId, stateOwner);
    default:
        return false;
    }
}

static bool CancelsLocalDrag(int kind)
{
    return kind == LS_CMD_SEGMENT || kind == LS_CMD_UPGRADE || kind == LS_CMD_NET_DEMOLISH ||
           kind == LS_CMD_PLACE || kind == LS_CMD_GROUP_TOOL || kind == LS_CMD_DIRECTION;
}

static bool MayQueueDeferredDeletes(int kind)
{
    switch (kind) {
    case LS_CMD_MONEY:
    case LS_CMD_SETTING:
    case LS_CMD_LEDGER:
    case LS_CMD_TERRAIN:
    case LS_CMD_BRUSH:
    case LS_CMD_GAME_RULES:
    case LS_CMD_STATE_TRANSFER:
    case LS_CMD_LOAN:
    case LS_CMD_RESEARCH:
    case LS_CMD_SOURCE_SLOTS:
    case LS_CMD_CARGO_SETTINGS:
    case LS_CMD_RENAME:
    case LS_CMD_DIRECTION:
    case LS_CMD_PLAN_START:
    case LS_CMD_OFFICE_REORDER:
    case LS_CMD_LINE_ACCEPT:
    case LS_CMD_JUNCTION:
    case LS_CMD_ROUTE:
    case LS_CMD_BUILDING_SWITCH:
        return false;
    default:
        return true;
    }
}

static size_t ReadStdVecSpanBytes(const BYTE* world, size_t offset)
{
    if (!world) return 0;
    uint64_t span[2] = {};
    if (!SafeMemcpyPod(span, world + offset, sizeof(span))) return 0;
    return (span[1] >= span[0]) ? (size_t)(span[1] - span[0]) : 0;
}

static size_t ReadPendingVehDeleteSpanBytes(const BYTE* world)
{
    return ReadStdVecSpanBytes(world, WORLD_PENDING_VEH_DEL_A_OFFSET) +
           ReadStdVecSpanBytes(world, WORLD_PENDING_VEH_DEL_B_OFFSET);
}

static void DrainCommandDemolishAndCancel(BYTE* world, int kind)
{
    if (!world) return;
    if (kind == LS_CMD_DEMOLISH) {
        const __int64 bld = BuildSync_GetLastDemolishedBuilding();
        if (bld != 0) {
            unsigned char isDemol = 0;
            unsigned char isCollapse = 0;
            float timer = 0.0f;
            if (SafeReadPod((const unsigned char*)(bld + BLD_IS_DEMOLITION_SITE_OFFSET), &isDemol) &&
                SafeReadPod((const unsigned char*)(bld + BLD_COLLAPSE_ACTIVE_OFFSET), &isCollapse) &&
                SafeReadPod((const float*)(bld + BLD_DEMOLISH_TIMER_OFFSET), &timer) &&
                isDemol != 0 && isCollapse == 0 && isfinite(timer) && timer > 12.0f) {
                const bool drained = SimPatches_DrainDemolishedBuildingsInCommand(world, bld);
                DiagLog_Printf("INFO",
                               "[DEMOLISH] immediate boundary drain bld=0x%llX timer=%.2f drained=%d",
                               (unsigned long long)bld, (double)timer, drained ? 1 : 0);
            }
        }
        return;
    }
    if (kind == LS_CMD_BUILDING_SWITCH) {
        const __int64 cancelBld = BuildingSwitches_TakeLastCancelDemolishTarget();
        if (cancelBld != 0) {
            unsigned char isDemol = 0;
            unsigned char cancelFlag = 0;
            if (SafeReadPod((const unsigned char*)(cancelBld + BLD_IS_DEMOLITION_SITE_OFFSET), &isDemol) &&
                SafeReadPod((const unsigned char*)(cancelBld + BLD_CANCEL_DEMOLISH_OFFSET), &cancelFlag) &&
                isDemol != 0 && cancelFlag != 0) {
                const bool drained = SimPatches_DrainDemolishedBuildingsInCommand(world, cancelBld);
                DiagLog_Printf("INFO",
                               "[DEMOLISH] cancel-demolish boundary drain bld=0x%llX drained=%d",
                               (unsigned long long)cancelBld, drained ? 1 : 0);
            }
        }
    }
}

// Makes one command through the replay of its kind. The payload layout is the
// wire layout of the replay multiplayer; a size that does not match refuses it.
static void Apply(const Command& c)
{
    const void* p = c.data.Data();
    size_t n = c.data.Size();
    if (c.kind == LS_CMD_VEHICLE_SOFT_SYNC) {
        TwoStates_RestoreUiMoneySwap();
        if (!VehicleSoftSync_ApplyCommand(p, n))
            Logf("republicmp  LOCKSTEP: #%u %s after tick %llu - not made", c.seq, KindName(c.kind), c.afterTick);
        Commands_RecordMoney();
        return;
    }
    if (c.kind == LS_CMD_GAME_CALL && GameCalls_IsDenominationCommand(p, n)) {
        TwoStates_RestoreUiMoneySwap();
        const bool isRemote = IsCommandRemoteForLocalPlayer(c);
        g_applyThread = GetCurrentThreadId();
        InterlockedIncrement(&g_applying);
        InterlockedIncrement64(&g_applyEpoch);
        InputBlock_BeginNeutral();
        ReplayUiScope menus;
        if (isRemote) Commands_BeginRemoteReplayScope();
        bool ok = DispatchCommandPayload(c.kind, p, n);
        if (isRemote) Commands_EndRemoteReplayScope();
        if (g_exeBase) TwoStates_CloseDenominationPopups(g_exeBase + WORLD_RVA);
        InputBlock_EndNeutral();
        InterlockedDecrement(&g_applying);
        g_madeThisFrame = true;
        Commands_RecordMoney();
        Logf("republicmp  LOCKSTEP: #%u %s after tick %llu - %s (denomination)",
             c.seq, KindName(c.kind), c.afterTick, ok ? "made" : "not made");
        return;
    }
    const int stateOwner = (c.stateOwner == 2u) ? 2 : 1;
    g_applyThread = GetCurrentThreadId();
    InterlockedIncrement(&g_applying);
    InterlockedIncrement64(&g_applyEpoch);
    TwoStates_BeginCommand(stateOwner);
    double rubBefore = *Rubles(), usdBefore = *Dollars();
    const bool isRemote = IsCommandRemoteForLocalPlayer(c);
    InputBlock_BeginNeutral();
    if (CancelsLocalDrag(c.kind) && !isRemote)
        RoadSync_CancelLocalDrag();
    ReplayUiScope menus;
    BYTE* world = g_exeBase ? (g_exeBase + WORLD_RVA) : nullptr;
    const bool checkDeferredDeletes = world && MayQueueDeferredDeletes(c.kind);
    const size_t pendingVehBefore = checkDeferredDeletes ? ReadPendingVehDeleteSpanBytes(world) : 0u;
    const size_t pendingCityBefore = checkDeferredDeletes ? ReadStdVecSpanBytes(world, WORLD_PENDING_CITY_DEL_OFFSET) : 0u;
    BuildSync_ClearLastDemolishedBuilding();
    (void)BuildingSwitches_TakeLastCancelDemolishTarget();
    if (isRemote) Commands_BeginRemoteReplayScope();
    bool ok = DispatchCommandPayload(c.kind, p, n, static_cast<int>(c.senderPlayerId), stateOwner);
    if (world) {
        if (ok) {
            DrainCommandDemolishAndCancel(world, c.kind);
        }
        if (checkDeferredDeletes) {
            const size_t pendingVehAfter = ReadPendingVehDeleteSpanBytes(world);
            const size_t pendingCityAfter = ReadStdVecSpanBytes(world, WORLD_PENDING_CITY_DEL_OFFSET);
            const bool drainVeh = pendingVehAfter > pendingVehBefore;
            const bool drainCity = pendingCityAfter > pendingCityBefore;
            if (drainVeh || drainCity) {
                SimPatches_DrainDeferredDeletesInCommand(world, drainVeh, drainCity);
            }
        }
    }
    BuildSync_ClearLastDemolishedBuilding();
    (void)BuildingSwitches_TakeLastCancelDemolishTarget();
    if (isRemote) Commands_EndRemoteReplayScope();
    InputBlock_EndNeutral();
    InterlockedDecrement(&g_applying);
    g_madeThisFrame = true;
    double paidRub = *Rubles() - rubBefore, paidUsd = *Dollars() - usdBefore;
    TwoStates_EndCommand(stateOwner);
    char money[128] = "";
    if (paidRub != 0.0 || paidUsd != 0.0)
        _snprintf_s(money, sizeof(money), _TRUNCATE, " (money %+.4f rubles %+.4f dollars)", paidRub, paidUsd);
    if (!Frequent(c.kind) || !ok || (money[0] && Determinism_GetMoneyTrace()))
        Logf("republicmp  LOCKSTEP: #%u %s after tick %llu - %s%s", c.seq, KindName(c.kind), c.afterTick,
             ok ? "made" : "not made", money);
}

bool Commands_Due(unsigned long long completed)
{
    Lock();
    bool any = false;
    if ((g_session == COMMANDS_PLAYER || g_replaying) && g_replayAt < g_record.size() && g_record[g_replayAt].afterTick <= completed)
        any = true;
    else if (!g_replaying && !g_outbox.empty() && !(g_session == COMMANDS_HOST && SyncBlock_IsActive()))
        any = true;
    Unlock();
    return any;
}

// Player: its own actions go to the host; what the host made after this
// tick is made here now (TCP brought it before the grant of the next tick).
static void PlayerBoundary(unsigned long long completed)
{
    FlushPlayerOutbox();
    std::vector<Command> due;
    Lock();
    while (g_replayAt < g_record.size() && g_record[g_replayAt].afterTick <= completed) {
        due.push_back(std::move(g_record[g_replayAt++]));
    }
    if (g_replayAt > 256) {
        g_record.erase(g_record.begin(), g_record.begin() + g_replayAt);
        g_replayAt = 0;
    }
    Unlock();
    for (const Command& c : due) {
        if (c.afterTick < completed)
            Logf("republicmp  LOCKSTEP: #%u was made by the host after tick %llu, here after %llu - the games will differ",
                 c.seq, c.afterTick, completed);
        Apply(c);
    }
}

void Commands_Boundary(unsigned long long completed)
{
    if (g_session == COMMANDS_PLAYER) {
        PlayerBoundary(completed);
        return;
    }
    if (g_replaying) {
        std::vector<Command> due;
        Lock();
        while (g_replayAt < g_record.size() && g_record[g_replayAt].afterTick <= completed) {
            due.push_back(g_record[g_replayAt++]);
            g_replayed++;
        }
        Unlock();
        for (const Command& c : due) {
            if (c.afterTick < completed)
                Logf("republicmp  LOCKSTEP: #%u was recorded after tick %llu, made after %llu - the runs cannot match",
                     c.seq, c.afterTick, completed);
            Apply(c);
        }
        return;
    }
    if (g_session == COMMANDS_HOST && SyncBlock_IsActive()) {
        return;
    }
    std::vector<Command> due;
    Lock();
    due.swap(g_outbox);
    Unlock();
    for (Command& c : due) {
        c.afterTick = completed;
        c.seq = ++g_seq;
        if (c.kind == LS_CMD_VEHICLE_SOFT_SYNC) {
            TwoStates_RestoreUiMoneySwap();
            VehicleSoftSync_RefreshCommandTreasury(c.data.MutableData(), c.data.Size());
        }
        Apply(c);
        const uint32_t packedKind =
            (static_cast<uint32_t>(c.kind) & 0xFFFFu) |
            (((c.stateOwner == 2u) ? 2u : 1u) << 16) |
            ((static_cast<uint32_t>(c.senderPlayerId) & 0xFFu) << 24);
        const int wireKind = static_cast<int>(packedKind);
        if (g_session == COMMANDS_HOST) LockstepNet_SendCommand(wireKind, c.afterTick, c.data.Data(), c.data.Size());
        else if (g_capturing) {
            Lock();
            g_record.push_back(std::move(c));
            Unlock();
        }
    }
}

// ---------------------------------------------------------------------------
// Changes found by comparing with a record
// ---------------------------------------------------------------------------

static bool g_haveFrameRecord = false;
static double g_frameRubles = 0, g_frameDollars = 0;
static bool g_inLateRecord = false;
static double g_lateRubles = 0, g_lateDollars = 0;
static double g_lateSimRubles = 0, g_lateSimDollars = 0;

// Balances changed since (rub, usd): the new ones become a command, the
// recorded ones are written back exactly (not by subtracting).
static void TakeMoney(double rub, double usd, const char* where)
{
    if (*(const int*)(g_exeBase + 0xA1EF20 + 0x5A0) != 0) {
        *Rubles() = 100000000.0;
        *Dollars() = 100000000.0;
        return;
    }
    double nowRub = *Rubles(), nowUsd = *Dollars();
    if (!isfinite(nowRub) || !isfinite(nowUsd) || !isfinite(rub) || !isfinite(usd)) {
        *Rubles() = rub;
        *Dollars() = usd;
        return;
    }
    if (nowRub == rub && nowUsd == usd) return;
    LsMoneyDelta d = { nowRub - rub, nowUsd - usd };
    *Rubles() = rub;
    *Dollars() = usd;
    static int s_logged = 0;
    if (s_logged < 40) {
        ++s_logged;
        Logf("republicmp  LOCKSTEP: money changed during %s on this PC (%+.4f rubles, %+.4f dollars) - made a command", where,
             d.rubles, d.dollars);
    }
    Commands_Submit(LS_CMD_MONEY, &d, sizeof(d));
}

// Selected tools whose actions are not commands yet act on one PC only; they
// are put away (world +d428 = 0, as the game's own cancel does). Prefixes of
// the build menu names; the carried route tools (route_tools.cpp) by full name.
static const char* const kCarriedTools[] = {
    "vehicle_addstop", "line_addstop", "line_addstop_copy", "line_addstop_copy2",
    "vehicle_godepo", "vehicle_godepo_batch",
    "vehicle_addstop_copy", "vehicle_replace", "vehicle_replace_auto", "vehicle_tovehicle", "vehicle_sendconstruction",
    "worker_relocate", "worker_relocate_educated", "worker_relocate_inmate",
    "bojka_red", "bojka_cancel",
    "join_hub_stop", "join_hub", "join_hub_all",
    "building_addstation", "building_addstation_dist",
    "building_copy_dist", "building_copy_waste", "building_copy_transfer",
    "terrain_go_there",
    "water_square",
    "second_road_airplane", "second_road_airplane_square",
    "second_road_basicroad", "second_road_basicroad_square",
    "second_road_l2", "second_road_l2_square",
    "second_road_l3", "second_road_l3_square",
    "second_road_l4", "second_road_l4_square",
    "second_road_cancel"
};
static const char* const kUncarriedTools[] = {
    "vehicle_", "worker_relocate", "building_addsource", "building_copysource", "line_addstop", "second_road", "water_square",
    "bojka", "join_hub", "terrain_go_there",
};
// The single-tree tools and the tree demolition brush (brush_tools.cpp): put away only when their routine differs.
static const char* const kTreeTools[] = { "tree_", "palma", "jungle_", "fjord_", "afgan_", "afghan_", "tallkriak", "leafkriak" };

bool Commands_IsToolCarriedForTest(const char* name)
{
    if (!name || !name[0]) return false;
    for (const char* carried : kCarriedTools) {
        if (strcmp(name, carried) == 0) return true;
    }
    return false;
}

bool Commands_IsAreaCloneToolBlockedForTest(const char* name)
{
    if (!name || !name[0]) return false;
    return strcmp(name, "area_copy") == 0 || strcmp(name, "area_paste") == 0;
}

static bool IsEditorBrushToolName(const char* name)
{
    if (!name || !name[0]) return false;
    if (strncmp(name, "paint_", 6) == 0) return true;
    if (strncmp(name, "erase_", 6) == 0 &&
        strcmp(name, "erase_airroad") != 0 &&
        strcmp(name, "erase_cableway") != 0)
        return true;
    const size_t len = strlen(name);
    if (len > 15 && strncmp(name, "terrain_", 8) == 0 && strcmp(name + len - 7, "_editor") == 0)
        return true;
    return strcmp(name, "building_near_road") == 0 ||
           strcmp(name, "random_selected_building") == 0;
}

bool Commands_IsEditorBrushToolBlockedForTest(const char* name)
{
    return IsEditorBrushToolName(name);
}

static void ShowBlockedToolToast(ULONGLONG* lastToast, const char* msg)
{
    ULONGLONG now = GetTickCount64();
    if (now - *lastToast > 2000) {
        *lastToast = now;
        TwoStates_AddToast(msg, 3);
    }
}

static bool IsTreeToolName(const char* name)
{
    if (!name || !name[0]) return false;
    for (const char* prefix : kTreeTools) {
        if (strncmp(name, prefix, strlen(prefix)) == 0) return true;
    }
    return false;
}

bool Commands_IsTreeToolForTest(const char* name)
{
    return IsTreeToolName(name);
}

bool Commands_HasBuildMenuTreeSpeciesForTest(const void* recordPtr)
{
    if (!recordPtr || !IsPointerLikeX64((uint64_t)(uintptr_t)recordPtr)) return false;
    uintptr_t spBeg = 0, spEnd = 0;
    const BYTE* rec = static_cast<const BYTE*>(recordPtr);
    if (!SafeReadPod(rec + BUILD_MENU_SPECIES_BEGIN_OFF, &spBeg) ||
        !SafeReadPod(rec + BUILD_MENU_SPECIES_END_OFF, &spEnd)) {
        return false;
    }
    if (!spBeg || spEnd <= spBeg || !IsPointerLikeX64((uint64_t)spBeg)) return false;
    const uintptr_t bytes = spEnd - spBeg;
    return (bytes % BUILD_MENU_SPECIES_STRIDE) == 0u &&
           (bytes / BUILD_MENU_SPECIES_STRIDE) <= 256u;
}

enum ToolReadyKind : unsigned char {
    TOOL_READY_NONE = 0,
    TOOL_READY_ROUTE,
    TOOL_READY_SOURCE,
    TOOL_READY_BRUSH3,
    TOOL_READY_BRUSH1
};

static bool IsToolReadyKindSatisfied(ToolReadyKind kind)
{
    switch (kind) {
    case TOOL_READY_NONE:   return true;
    case TOOL_READY_ROUTE:  return RouteTools_Ready();
    case TOOL_READY_SOURCE: return SourceSlots_Ready();
    case TOOL_READY_BRUSH3: return BrushTools_Ready(3);
    case TOOL_READY_BRUSH1: return BrushTools_Ready(1);
    default:                return false;
    }
}

static bool IsRecordInsideWorldBuildMenu(const void* recordPtr)
{
    if (!recordPtr || !g_exeBase) return false;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(recordPtr);
    if (!IsPointerLikeX64(static_cast<uint64_t>(addr))) return false;
    static constexpr uintptr_t kStride = static_cast<uintptr_t>(BUILD_MENU_RECORD_STRIDE);
    uintptr_t menuBeg = 0, menuEnd = 0;
    const BYTE* world = g_exeBase + WORLD_RVA;
    if (!SafeReadPod(world + WORLD_BUILD_MENU_BEGIN_OFFSET, &menuBeg) ||
        !SafeReadPod(world + WORLD_BUILD_MENU_END_OFFSET, &menuEnd)) {
        return false;
    }
    if (!menuBeg || menuEnd <= menuBeg || addr < menuBeg || addr > menuEnd - kStride) {
        return false;
    }
    return ((addr - menuBeg) % kStride) == 0u;
}

static bool ShouldPutAwayTool(const char* name, __int64* tool, ToolReadyKind* outReadyKind)
{
    if (!name || !tool || !outReadyKind) return false;
    *outReadyKind = TOOL_READY_NONE;
    if (strcmp(name, "area_copy") == 0 || strcmp(name, "area_paste") == 0) {
        *tool = 0;
        Logf("republicmp  LOCKSTEP: tool [%s] put away - cloning districts is disabled in co-op", name);
        static ULONGLONG s_lastToast = 0;
        ShowBlockedToolToast(&s_lastToast,
            Tr("⛔ Клонирование районов (копипаст) заблокировано в коопе для предотвращения рассинхрона!",
               "⛔ Area cloning (copy/paste) is disabled in co-op to prevent desync!"));
        return true;
    }
    if (IsEditorBrushToolName(name)) {
        *tool = 0;
        Logf("republicmp  LOCKSTEP: tool [%s] put away - editor brushes are disabled in co-op", name);
        static ULONGLONG s_lastEditorToast = 0;
        ShowBlockedToolToast(&s_lastEditorToast,
            Tr("⛔ Инструменты редактора карт заблокированы в коопе для предотвращения рассинхрона!",
               "⛔ Map editor brushes are disabled in co-op to prevent desync!"));
        return true;
    }
    for (const char* carried : kCarriedTools) {
        if (strcmp(name, carried) == 0) {
            if (strncmp(name, "second_road", 11) == 0 || strcmp(name, "water_square") == 0) {
                *outReadyKind = TOOL_READY_NONE;
                return false;
            }
            if (RouteTools_Ready()) {
                *outReadyKind = TOOL_READY_ROUTE;
                return false;
            }
        }
    }
    // Space tools ("orbital_attach", "catch_orbit") are allowed explicitly via kSites / Pad UI and match no prefix below.
    if ((strcmp(name, "building_addsource") == 0 || strcmp(name, "building_copysource") == 0) && SourceSlots_Ready()) {
        *outReadyKind = TOOL_READY_SOURCE;
        return false; // source_slots.cpp
    }
    __int64 rawToolPtr = 0;
    const void* curRecordPtr = SafeReadPod(tool, &rawToolPtr)
                                   ? reinterpret_cast<const void*>((uintptr_t)rawToolPtr)
                                   : nullptr;
    if (IsTreeToolName(name) ||
        (IsRecordInsideWorldBuildMenu(curRecordPtr) && Commands_HasBuildMenuTreeSpeciesForTest(curRecordPtr))) {
        if (!BrushTools_Ready(3)) {
            *tool = 0;
            Logf("republicmp  LOCKSTEP: tool [%s] put away - the game's routine for it differs", name);
            return true;
        }
        *outReadyKind = TOOL_READY_BRUSH3;
        return false;
    }
    if (strcmp(name, "terrain_demolish_trees") == 0) {
        if (!BrushTools_Ready(1)) {
            *tool = 0;
            Logf("republicmp  LOCKSTEP: tool [%s] put away - the game's routine for it differs", name);
            return true;
        }
        *outReadyKind = TOOL_READY_BRUSH1;
        return false;
    }
    for (const char* prefix : kUncarriedTools) {
        if (strncmp(name, prefix, strlen(prefix)) != 0) continue;
        *tool = 0;
        Logf("republicmp  LOCKSTEP: tool [%s] put away - its actions are not shared in lockstep yet", name);
        return true;
    }
    return false;
}

static void PutAwayUncarriedTool()
{
    if (!g_capturing || !g_exeBase) return;
    __int64* tool = (__int64*)(g_exeBase + 0xA1EF20 + 0xD4C8);
    static __int64 s_lastAllowedPtr = 0;
    static char s_lastAllowedName[64] = {};
    static ToolReadyKind s_lastAllowedReadyKind = TOOL_READY_NONE;

    __int64 curTool = 0;
    char name[64] = {};
    bool matchedMemo = false;
    __try {
        curTool = *tool;
        if (!curTool) return;
        const char* s = (const char*)curTool;
        if (!s[0]) return;
        if (curTool == s_lastAllowedPtr) {
            int i = 0;
            for (; i < 63 && s[i] && s[i] == s_lastAllowedName[i]; ++i) {}
            if (s[i] == '\0' && s_lastAllowedName[i] == '\0') {
                matchedMemo = true;
            }
        }
        if (!matchedMemo) {
            for (int i = 0; i < 63 && s[i]; i++) name[i] = s[i];
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
    if (matchedMemo) {
        if (IsToolReadyKindSatisfied(s_lastAllowedReadyKind)) return;
        memcpy(name, s_lastAllowedName, sizeof(name));
    }
    ToolReadyKind readyKind = TOOL_READY_NONE;
    if (!ShouldPutAwayTool(name, tool, &readyKind)) {
        s_lastAllowedPtr = curTool;
        memcpy(s_lastAllowedName, name, sizeof(s_lastAllowedName));
        s_lastAllowedReadyKind = readyKind;
    } else if (curTool == s_lastAllowedPtr) {
        s_lastAllowedPtr = 0;
        s_lastAllowedName[0] = '\0';
        s_lastAllowedReadyKind = TOOL_READY_NONE;
    }
}

void Commands_PutAwayUncarriedToolForTest()
{
    PutAwayUncarriedTool();
}

// The game rules (the game menu's settings page: realistic mode, traffic,
// research and the rest): the page edits a copy (world +c81c..+c852) and
// "Save settings", closing the window or the "Change settings?" popup apply it
// with 337170(world) (game_calls takes those three calls). In a session the
// copy travels as a command and every PC writes it and calls 337170, so the
// rules and their side effects (road lanes, citizens, buildings) change alike.
// The popup's save-and-reload for a critical rule (+14d3c..+14d3f, made by the
// next Late body) is not made in a session. The cheats switch (world +9: cheat
// page, cheat keys and window actions on one PC) stays off. (by SoylentGreed)
struct GameRulePair {
    unsigned copy, rule, bytes;
};
static const GameRulePair kGameRules[] = {
    { 0xC8BC, 0x5D8, 4 }, { 0xC8E4, 0x5DC, 4 }, { 0xC8E8, 0x5E0, 4 }, { 0xC8EC, 0x5E4, 4 }, { 0xC8C0, 0x5E8, 4 },
    { 0xC8C4, 0x5EC, 4 }, { 0xC8C8, 0x5F0, 4 }, { 0xC8CC, 0x5F4, 4 }, { 0xC8D0, 0x5F8, 4 }, { 0xC8D4, 0x5FC, 4 },
    { 0xC8D8, 0x600, 4 }, { 0xC8DC, 0x604, 4 }, { 0xC8E0, 0x608, 4 }, { 0xC8F0, 0x14509, 1 }, { 0xC8F1, 0x1450B, 1 },
    { 0xC8F2, 0x1450A, 1 },
};
#define RELOAD_FLAGS_OFFSET 0x14DF4 // 4 bytes: a critical rule's save and reload
#define GAME_RULES_APPLY_RVA 0x355DD0

#pragma pack(push, 1)
struct LsGameRules {
    BYTE copy[sizeof(kGameRules) / sizeof(kGameRules[0])][4];
};
#pragma pack(pop)

bool Commands_SanitizeCheatState(BYTE* world)
{
    if (!world) return false;
    bool changed = false;
    if (world[WORLD_CHEAT_MODE_OFFSET]) {
        world[WORLD_CHEAT_MODE_OFFSET] = 0;
        changed = true;
    }
    if (world[WORLD_DEV_MODE_OFFSET]) {
        world[WORLD_DEV_MODE_OFFSET] = 0;
        changed = true;
    }
    if (world[WORLD_FAST_RESEARCH_CHEAT_OFFSET]) {
        world[WORLD_FAST_RESEARCH_CHEAT_OFFSET] = 0;
        changed = true;
    }
    if (world[WORLD_FAST_CONSTRUCT_CHEAT_OFFSET]) {
        world[WORLD_FAST_CONSTRUCT_CHEAT_OFFSET] = 0;
        changed = true;
    }
    if (world[WORLD_MAP_EDITOR_MODE_OFFSET]) {
        world[WORLD_MAP_EDITOR_MODE_OFFSET] = 0;
        changed = true;
    }
    if (*(int32_t*)(world + 0xAE18) != 0 || *(float*)(world + 0xAE1C) != 0.0f) {
        *(int32_t*)(world + 0xAE18) = 0;
        *(float*)(world + 0xAE1C) = 0.0f;
        changed = true;
    }
    int32_t subPage = *(int32_t*)(world + WORLD_SYSTAB_SUBPAGE_OFFSET);
    if (subPage >= 5 && subPage <= 7) {
        const BYTE* tabPtr = nullptr;
        SafeReadPod((const BYTE* const*)(world + WORLD_SYSTAB_TAB_PTR_OFFSET), &tabPtr);
        if (tabPtr && SafeBytesMatch(tabPtr + 1, (const BYTE*)"system", 7)) {
            *(int32_t*)(world + WORLD_SYSTAB_SUBPAGE_OFFSET) = -1;
            changed = true;
        }
    }
    return changed;
}

void Commands_GuardSettings()
{
    static int s_logged = 0;
    if (!g_capturing) return;
    BYTE* world = g_exeBase + WORLD_RVA;
    bool reload = false, cheats = false;
    __try {
        cheats = Commands_SanitizeCheatState(world);
        if (*(unsigned*)(world + RELOAD_FLAGS_OFFSET)) {
            *(unsigned*)(world + RELOAD_FLAGS_OFFSET) = 0;
            reload = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
    if ((reload || cheats) && s_logged < 8) {
        ++s_logged;
        Logf("republicmp  LOCKSTEP: %s", reload ? "the game's save and reload after a critical rule is not made in a session"
                                                : "cheats stay off in a session");
    }
}

// game_calls, the interface's 337170 call: the page's copy as a command.
void Commands_CaptureGameRules()
{
    LsGameRules m = {};
    BYTE* world = g_exeBase + 0xA1EF20;
    __try {
        for (size_t i = 0; i < sizeof(kGameRules) / sizeof(kGameRules[0]); i++)
            memcpy(m.copy[i], world + kGameRules[i].copy, kGameRules[i].bytes);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Logf("republicmp  LOCKSTEP: the game rules could not be read - not changed");
        return;
    }
    Commands_Submit(LS_CMD_GAME_RULES, &m, sizeof(m));
}

static const BYTE kRebuildBldStoragesExpect[16] = { 0x48, 0x85, 0xD2, 0x0F, 0x84, 0x94, 0x01, 0x00, 0x00, 0x48, 0x89, 0x5C, 0x24, 0x20, 0x56, 0x48 };

typedef void (__fastcall* RebuildBldStoragesFn)(BYTE* world, BYTE* bld);
static RebuildBldStoragesFn g_testRebuildBldStoragesOverride = nullptr;

static RebuildBldStoragesFn ResolveRebuildBldStoragesFn()
{
    if (g_testRebuildBldStoragesOverride) {
        return g_testRebuildBldStoragesOverride;
    }
    if (g_exeBase && SafeBytesMatch(g_exeBase + FN_REBUILD_BLD_STORAGES_RVA,
                                    kRebuildBldStoragesExpect, sizeof(kRebuildBldStoragesExpect))) {
        return (RebuildBldStoragesFn)(g_exeBase + FN_REBUILD_BLD_STORAGES_RVA);
    }
    return nullptr;
}

static void RebuildBuildingStoragesBeforeGameRules(BYTE* world)
{
    if (!world) return;
    int32_t oldRule = 0;
    int32_t newRule = 0;
    if (!SafeReadPod(world + WORLD_RULE_COMPLEX_STORAGES_OFF, &oldRule) ||
        !SafeReadPod(world + WORLD_RULE_COPY_COMPLEX_STORAGES_OFF, &newRule)) {
        return;
    }
    if (oldRule == newRule || newRule <= 1) return;

    RebuildBldStoragesFn fn = ResolveRebuildBldStoragesFn();
    if (!fn) return;

    static_assert(WORLD_RVA + WORLD_BUILDINGS_OFFSET == VEC_BUILDINGS_BEGIN_RVA,
                  "WORLD_BUILDINGS_OFFSET must align with VEC_BUILDINGS_BEGIN_RVA");
    U64 v[2] = {};
    if (!SafeMemcpyPod(v, world + WORLD_BUILDINGS_OFFSET, sizeof(v))) return;
    if (!IsPointerLikeX64(v[0]) || v[1] < v[0] || ((v[1] - v[0]) & 7u) != 0) return;

    size_t count = (size_t)((v[1] - v[0]) / sizeof(BYTE*));
    if (count > 16384u) count = 16384u;

    const BYTE* const* blds = (const BYTE* const*)(uintptr_t)v[0];
    for (size_t i = 0; i < count; ++i) {
        BYTE* bld = nullptr;
        if (!SafeReadPod(blds + i, &bld) || !bld) continue;
        if (!IsPointerLikeX64((uint64_t)(uintptr_t)bld)) continue;
        BYTE planned = 0;
        if (SafeReadPod(bld + BLD_IS_PLANNED_OFF, &planned) && planned != 0) {
            fn(world, bld);
        }
    }
}

static bool ApplyGameRules(const void* data, size_t size)
{
    if (!data || size != sizeof(LsGameRules) || !g_exeBase) return false;
    const LsGameRules& m = *(const LsGameRules*)data;
    BYTE* world = g_exeBase + WORLD_RVA;
    __try {
        for (size_t i = 0; i < sizeof(kGameRules) / sizeof(kGameRules[0]); i++)
            memcpy(world + kGameRules[i].copy, m.copy[i], kGameRules[i].bytes);
        RebuildBuildingStoragesBeforeGameRules(world);
        if (g_exeBase && g_exeBase[GAME_RULES_APPLY_RVA] != 0) {
            ((void (*)(void*))(g_exeBase + GAME_RULES_APPLY_RVA))(world);
        }
        *(unsigned*)(world + RELOAD_FLAGS_OFFSET) = 0;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void Commands_SetRebuildBldStoragesOverrideForTest(void (*fn)(BYTE* world, BYTE* bld))
{
    g_testRebuildBldStoragesOverride = fn;
}

bool Commands_ApplyGameRulesForTest(const void* data, size_t size)
{
    return ApplyGameRules(data, size);
}

static bool SubmitSmokeGameRulesOverrides(bool setDemol, int newDemolRule,
                                          bool setReal, unsigned char newRealisticByte,
                                          int* outOldDemolRule, unsigned char* outOldRealisticByte)
{
    if (outOldDemolRule) *outOldDemolRule = 0;
    if (outOldRealisticByte) *outOldRealisticByte = 0u;
    if (!g_exeBase || !Commands_Capturing()) return false;
    const BYTE* world = g_exeBase + WORLD_RVA;
    int oldDemol = 0;
    unsigned char oldReal = 0u;
    if (!SafeReadPod(reinterpret_cast<const int*>(world + 0x5E0u), &oldDemol) ||
        !SafeReadPod(world + 0x1450Au, &oldReal)) {
        return false;
    }
    if (outOldDemolRule) *outOldDemolRule = oldDemol;
    if (outOldRealisticByte) *outOldRealisticByte = oldReal;

    LsGameRules m = {};
    for (size_t i = 0; i < sizeof(kGameRules) / sizeof(kGameRules[0]); ++i) {
        if (!SafeMemcpyPod(m.copy[i], world + kGameRules[i].rule, kGameRules[i].bytes)) {
            return false;
        }
        if (setDemol && kGameRules[i].rule == 0x5E0u) {
            memcpy(m.copy[i], &newDemolRule, sizeof(newDemolRule));
        } else if (setReal && kGameRules[i].rule == 0x1450Au) {
            m.copy[i][0] = newRealisticByte;
        }
    }
    Commands_Submit(LS_CMD_GAME_RULES, &m, sizeof(m));
    return true;
}

bool Commands_SubmitSmokeDemolitionModeRule(int newRuleVal, int* outOldRuleVal)
{
    return SubmitSmokeGameRulesOverrides(true, newRuleVal, false, 0u, outOldRuleVal, nullptr);
}

bool Commands_SubmitSmokeActionModeRules(int newDemolRule, unsigned char newRealisticByte,
                                         int* outOldDemolRule, unsigned char* outOldRealisticByte)
{
    return SubmitSmokeGameRulesOverrides(true, newDemolRule, true, newRealisticByte,
                                         outOldDemolRule, outOldRealisticByte);
}

void Commands_Collect()
{
    if (!g_capturing) return;
    Commands_GuardSettings();
    PutAwayUncarriedTool();
    TerrainHook_LockstepFlush();
    if (!g_haveFrameRecord) return;
    SettingsSync_LockstepDetect();
    TakeMoney(g_frameRubles, g_frameDollars, "the interface");
}

void Commands_AfterFrame(bool tickRan)
{
    if (!g_capturing) {
        g_haveFrameRecord = false;
        return;
    }
    // The settings record is only taken again when something could have
    // changed them for every PC: a tick, a command, or the first frame.
    if (tickRan || g_madeThisFrame || !g_haveFrameRecord) SettingsSync_LockstepBaseline();
    g_frameRubles = *Rubles();
    g_frameDollars = *Dollars();
    g_haveFrameRecord = true;
    g_madeThisFrame = false;
}

void Commands_RecordMoney()
{
    if (!g_capturing || !g_haveFrameRecord) return;
    g_frameRubles = *Rubles();
    g_frameDollars = *Dollars();
}

void Commands_CheckMoney(const char* where)
{
    if (!g_capturing || !g_haveFrameRecord) return;
    TakeMoney(g_frameRubles, g_frameDollars, where);
}

void Commands_LateBegin()
{
    g_inLateRecord = g_capturing;
    if (!g_inLateRecord) return;
    TwoStates_RestoreUiMoneySwap();
    Commands_CheckMoney("the held frame before Late");
    SettingsSync_LockstepBaseline();
    RoadSync_LockstepDirectionsBaseline();
    g_lateSimRubles = *Rubles();
    g_lateSimDollars = *Dollars();
    TwoStates_ToolMoneyBegin(&g_lateSimRubles, &g_lateSimDollars);
    g_lateRubles = *Rubles();
    g_lateDollars = *Dollars();
}

void Commands_LateEnd()
{
    if (!g_inLateRecord) return;
    g_inLateRecord = false;
    SettingsSync_LockstepDetect();
    RoadSync_LockstepDirectionsDetect();
    if (!BrushTools_IsActive()) {
        TakeMoney(g_lateRubles, g_lateDollars, "a held frame's Late (tools)");
    }
    BrushTools_ReleaseBorrowedExcavators();
    TwoStates_ToolMoneyEnd(g_lateSimRubles, g_lateSimDollars);
}

void Commands_SetSession(int role)
{
    g_haveFrameRecord = false;
    BrushTools_ResetStepPressForTest();
    VehicleSoftSync_Reset();
    SettingsSync_LockstepReset();
    BuildingSwitches_Reset();
    VehicleSwitches_Reset();
    DemolishHook_Reset();
    BuildSync_ClearLastDemolishedBuilding();
    GameCalls_ResetSessionState();
    Lock();
    g_outbox.clear();
    g_record.clear();
    g_replayAt = g_replayed = 0;
    g_replaying = false;
    g_seq = 0;
    g_session = role;
    g_capturing = role != COMMANDS_OFF;
    Unlock();
    if (role == COMMANDS_OFF) {
        g_testRebuildBldStoragesOverride = nullptr;
        while (Commands_IsApplyingRemote()) Commands_EndRemoteReplayScope();
    }
    Logf("republicmp  LOCKSTEP: commands %s", role == COMMANDS_HOST ? "ordered here (host)"
                                              : role == COMMANDS_PLAYER ? "ordered by the host" : "off");
}

int Commands_GetSession()
{
    return g_session;
}

void Commands_SubmitRemote(int rawKind, int fromPlayerId, const void* data, size_t size)
{
    if (g_session != COMMANDS_HOST || SyncBlock_IsActive()) return;
    const int cleanKind = rawKind & 0xFFFF;
    const int clampedPlayerId = (fromPlayerId >= 2 && fromPlayerId <= LOCKSTEP_MAX_PLAYERS) ? fromPlayerId : 2;
    const uint8_t stateOwner = (TwoStates_IsActive() && clampedPlayerId >= 2) ? 2u : 1u;
    Command c;
    c.kind = cleanKind;
    c.stateOwner = stateOwner;
    c.senderPlayerId = static_cast<uint8_t>(clampedPlayerId);
    c.afterTick = 0;
    c.seq = 0;
    c.data.Assign(data, size);
    if (cleanKind == LS_CMD_PLUGIN_OPAQUE &&
        !CoopPluginSync_SanitizeRemoteOpaqueCommand(c.data.MutableData(), c.data.Size(),
                                                    clampedPlayerId, static_cast<int>(stateOwner))) {
        return;
    }
    Lock();
    g_outbox.push_back(std::move(c));
    Unlock();
    if (!Frequent(cleanKind)) {
        Logf("republicmp  LOCKSTEP: %s from player #%d - made at the next boundary",
             KindName(cleanKind), clampedPlayerId);
    }
}

void Commands_SubmitRemote(int kind, const void* data, size_t size)
{
    Commands_SubmitRemote(kind, 2, data, size);
}

void Commands_Receive(int kind, unsigned long long afterTick, const void* data, size_t size)
{
    if (g_session != COMMANDS_PLAYER) return;
    const uint32_t ukind = static_cast<uint32_t>(kind);
    const uint8_t rawStateOwner = static_cast<uint8_t>((ukind >> 16) & 0xFFu);
    const uint8_t stateOwner = (rawStateOwner == 2u) ? 2u : 1u;
    uint8_t senderPlayerId = static_cast<uint8_t>((ukind >> 24) & 0xFFu);
    if (senderPlayerId == 0u && rawStateOwner != 0u) {
        senderPlayerId = stateOwner;
    }
    if (senderPlayerId > static_cast<uint8_t>(LOCKSTEP_MAX_PLAYERS)) {
        senderPlayerId = stateOwner;
    }
    Command c;
    c.kind = static_cast<int>(ukind & 0xFFFFu);
    c.stateOwner = stateOwner;
    c.senderPlayerId = senderPlayerId;
    c.afterTick = afterTick;
    c.data.Assign(data, size);
    Lock();
    c.seq = ++g_seq;
    g_record.push_back(std::move(c));
    Unlock();
}

void Commands_ProbeRun(int run, bool record)
{
    g_haveFrameRecord = false;
    Lock();
    g_outbox.clear();
    g_replaying = record && run == 1;
    g_capturing = record && run == 0;
    if (run == 0) {
        g_record.clear();
        g_seq = 0;
    }
    g_replayAt = 0;
    g_replayed = 0;
    Unlock();
    if (record)
        Logf("republicmp  LOCKSTEP: probe run %d - %s", run + 1,
             run == 0 ? "player actions become commands and are recorded"
                      : "the recorded commands are made again after the same ticks");
}

void Commands_ProbeEnd(size_t* recorded, size_t* replayed)
{
    Lock();
    g_capturing = false;
    g_replaying = false;
    if (recorded) *recorded = g_record.size();
    if (replayed) *replayed = g_replayed;
    g_outbox.clear();
    std::vector<Command>().swap(g_record);
    g_replayAt = g_replayed = 0;
    Unlock();
}

// ---------------------------------------------------------------------------
// Remote Command Sound, Warning Banner & Notification Popup Isolation
// ---------------------------------------------------------------------------

typedef bool (__fastcall* PlaySound2DFn)(void* mgr, const char* name, unsigned char loop, float vol, const char* tag);
typedef bool (__fastcall* PlaySound3DFn)(void* mgr, const char* name, const float* pos, unsigned char loop, float param5);
typedef long long (__fastcall* CreatePopupWindowFn)(long long world, int kind, long long ptr, int subkind, long long p5,
                                                    int popupType, int stringId, long long p8, long long p9);
typedef void (__fastcall* RebuildNotificationPopupsFn)(long long world);

static PlaySound2DFn               o_playSound2D = nullptr;
static PlaySound3DFn               o_playSound3D = nullptr;
static CreatePopupWindowFn         o_createPopupWindow = nullptr;
static RebuildNotificationPopupsFn o_rebuildNotificationPopups = nullptr;

static const BYTE kCreatePopupWindowExpect[16] = { 0x48, 0x8B, 0xC4, 0x44, 0x89, 0x48, 0x20, 0x89, 0x50, 0x10, 0x48, 0x89, 0x48, 0x08, 0x55, 0x56 };

static const BYTE kRebuildNotificationPopupsExpect[15] = { 0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x6C, 0x24, 0x20, 0x56, 0x48, 0x83, 0xEC, 0x20 };

struct BrushSoundSnapshotItem {
    uintptr_t recAddr;
    float     vol;
    uint8_t   active;
};

static constexpr int MAX_BRUSH_SOUND_SNAPSHOT = 64;

struct RemoteReplaySnapshot {
    bool                   valid;
    uint8_t                savedMuteByte;
    bool                   hasWarningText;
    BYTE                   savedWarningText[WORLD_WARNING_TEXT_BYTES];
    float                  savedWarningTimer;
    int32_t                savedPlacementError;
    bool                   hasOpenWindows;
    void*                  savedOpenWinBegin;
    void*                  savedOpenWinEnd;
    bool                   hasActiveOrbitView;
    int32_t                savedActiveOrbitView;
    int                    brushSoundCount;
    BrushSoundSnapshotItem brushSounds[MAX_BRUSH_SOUND_SNAPSHOT];
};

static volatile LONG        g_remoteReplayDepth = 0;
static RemoteReplaySnapshot g_remoteReplaySnap = {};

struct RemoteWindowSafetyProbeState {
    bool      armed;
    bool      activeInReplay;
    bool      triggered;
    bool      bldClosed;
    bool      vehCleared;
    bool      lineErased;
    bool      restored;
    uintptr_t targetBld;
    uintptr_t vehPtr;
    void*     origBegin;
    void*     origEnd;
    size_t    probeCount;
};

static RemoteWindowSafetyProbeState g_winSafetyProbe = {};
alignas(16) static uint8_t g_probeBldWnd[0x300] = {};
alignas(16) static uint8_t g_probeVehWnd[0x300] = {};
alignas(16) static uint8_t g_probeLineWnd[0x300] = {};
alignas(16) static uint8_t g_probeLineSub[0x240] = {};
static uintptr_t g_probeSubVecStorage[2] = {};
static std::vector<void*> g_probeWinPtrs;

void Commands_ArmRemoteWindowSafetyProbe(uintptr_t targetBld, uintptr_t vehPtr)
{
    memset(&g_winSafetyProbe, 0, sizeof(g_winSafetyProbe));
    g_winSafetyProbe.targetBld = targetBld;
    g_winSafetyProbe.vehPtr = vehPtr;
    g_winSafetyProbe.armed = (targetBld != 0);
}

bool Commands_ReadRemoteWindowSafetyResult(int* outTriggered, int* outBldClosed,
                                           int* outVehCleared, int* outLineErased, int* outRestored)
{
    if (outTriggered) *outTriggered = g_winSafetyProbe.triggered ? 1 : 0;
    if (outBldClosed) *outBldClosed = g_winSafetyProbe.bldClosed ? 1 : 0;
    if (outVehCleared) *outVehCleared = g_winSafetyProbe.vehCleared ? 1 : 0;
    if (outLineErased) *outLineErased = g_winSafetyProbe.lineErased ? 1 : 0;
    if (outRestored) *outRestored = g_winSafetyProbe.restored ? 1 : 0;
    return g_winSafetyProbe.triggered;
}

static void MountRemoteWindowSafetyProbeIfArmed()
{
    if (!g_exeBase || !g_winSafetyProbe.armed || g_winSafetyProbe.triggered) return;
    void* origBegin = nullptr;
    void* origEnd = nullptr;
    if (!SafeReadPod(g_exeBase + WORLD_OPEN_WINDOWS_BEGIN_RVA, &origBegin) ||
        !SafeReadPod(g_exeBase + WORLD_OPEN_WINDOWS_END_RVA, &origEnd)) {
        return;
    }
    const uintptr_t bAddr = reinterpret_cast<uintptr_t>(origBegin);
    const uintptr_t eAddr = reinterpret_cast<uintptr_t>(origEnd);
    if (origBegin && (eAddr < bAddr || ((eAddr - bAddr) % sizeof(void*)) != 0)) return;
    const size_t origCount = origBegin ? static_cast<size_t>((eAddr - bAddr) / sizeof(void*)) : 0u;
    if (origCount > 4096u) return;

    memset(g_probeBldWnd, 0, sizeof(g_probeBldWnd));
    memset(g_probeVehWnd, 0, sizeof(g_probeVehWnd));
    memset(g_probeLineWnd, 0, sizeof(g_probeLineWnd));
    memset(g_probeLineSub, 0, sizeof(g_probeLineSub));

    *reinterpret_cast<uintptr_t*>(g_probeBldWnd + WND_BUILDING_PTR_OFFSET) = g_winSafetyProbe.targetBld;
    *reinterpret_cast<int32_t*>(g_probeBldWnd + WND_KIND_OFFSET) = 0;

    *reinterpret_cast<uintptr_t*>(g_probeVehWnd + WND_BUILDING_PTR_OFFSET) = g_winSafetyProbe.vehPtr;
    *reinterpret_cast<int32_t*>(g_probeVehWnd + WND_KIND_OFFSET) = 1;
    *reinterpret_cast<int32_t*>(g_probeVehWnd + 0x34u) = 8;

    g_probeSubVecStorage[0] = g_winSafetyProbe.targetBld;
    g_probeSubVecStorage[1] = 0x12340000ULL;
    *reinterpret_cast<uintptr_t*>(g_probeLineSub + WND_SUB_BLDS_BEGIN_OFF) =
        reinterpret_cast<uintptr_t>(&g_probeSubVecStorage[0]);
    *reinterpret_cast<uintptr_t*>(g_probeLineSub + WND_SUB_BLDS_END_OFF) =
        reinterpret_cast<uintptr_t>(&g_probeSubVecStorage[2]);
    *reinterpret_cast<int32_t*>(g_probeLineWnd + WND_KIND_OFFSET) = 8;
    *reinterpret_cast<uintptr_t*>(g_probeLineWnd + WND_SUB_PTR_OFFSET) =
        reinterpret_cast<uintptr_t>(g_probeLineSub);

    g_probeWinPtrs.clear();
    g_probeWinPtrs.reserve(origCount + 3u);
    for (size_t i = 0; i < origCount; ++i) {
        void* p = nullptr;
        if (!SafeReadPod(reinterpret_cast<const void*>(bAddr + i * sizeof(void*)), &p)) break;
        g_probeWinPtrs.push_back(p);
    }
    g_probeWinPtrs.push_back(g_probeBldWnd);
    g_probeWinPtrs.push_back(g_probeVehWnd);
    g_probeWinPtrs.push_back(g_probeLineWnd);

    g_winSafetyProbe.origBegin = origBegin;
    g_winSafetyProbe.origEnd = origEnd;
    g_winSafetyProbe.probeCount = g_probeWinPtrs.size();
    g_winSafetyProbe.activeInReplay = true;
    void* probeBeg = g_probeWinPtrs.data();
    void* probeEnd = g_probeWinPtrs.data() + g_probeWinPtrs.size();
    SafeWritePod(g_exeBase + WORLD_OPEN_WINDOWS_BEGIN_RVA, probeBeg);
    SafeWritePod(g_exeBase + WORLD_OPEN_WINDOWS_END_RVA, probeEnd);
}

static void UnmountRemoteWindowSafetyProbeAfterRestore()
{
    if (!g_winSafetyProbe.activeInReplay || !g_exeBase) return;
    g_winSafetyProbe.activeInReplay = false;
    void* curBeg = nullptr;
    void* curEnd = nullptr;
    const bool readOk = SafeReadPod(g_exeBase + WORLD_OPEN_WINDOWS_BEGIN_RVA, &curBeg) &&
                        SafeReadPod(g_exeBase + WORLD_OPEN_WINDOWS_END_RVA, &curEnd);
    const bool restored = readOk && (curBeg == g_probeWinPtrs.data()) &&
                          (curEnd == g_probeWinPtrs.data() + g_probeWinPtrs.size());
    SafeWritePod(g_exeBase + WORLD_OPEN_WINDOWS_BEGIN_RVA, g_winSafetyProbe.origBegin);
    SafeWritePod(g_exeBase + WORLD_OPEN_WINDOWS_END_RVA, g_winSafetyProbe.origEnd);

    if (g_probeBldWnd[WND_SHOULD_CLOSE_OFFSET] == 1u) {
        const uintptr_t c0 = *reinterpret_cast<uintptr_t*>(g_probeVehWnd + WND_CACHE_PTR0_OFFSET);
        const uintptr_t c1 = *reinterpret_cast<uintptr_t*>(g_probeVehWnd + WND_CACHE_PTR1_OFFSET);
        const uintptr_t c2 = *reinterpret_cast<uintptr_t*>(g_probeVehWnd + WND_CACHE_PTR2_OFFSET);
        const uintptr_t subBeg = *reinterpret_cast<uintptr_t*>(g_probeLineSub + WND_SUB_BLDS_BEGIN_OFF);
        const uintptr_t subEnd = *reinterpret_cast<uintptr_t*>(g_probeLineSub + WND_SUB_BLDS_END_OFF);
        const bool erased = (subBeg == reinterpret_cast<uintptr_t>(&g_probeSubVecStorage[0])) &&
                            (subEnd == reinterpret_cast<uintptr_t>(&g_probeSubVecStorage[1])) &&
                            (g_probeSubVecStorage[0] == 0x12340000ULL);
        g_winSafetyProbe.triggered = true;
        g_winSafetyProbe.bldClosed = true;
        g_winSafetyProbe.vehCleared = (c0 == 0 && c1 == 0 && c2 == 0);
        g_winSafetyProbe.lineErased = erased;
        g_winSafetyProbe.restored = restored;
        g_winSafetyProbe.armed = false;
    }
}

static void SaveRemoteReplaySnapshot()
{
    if (!g_exeBase) {
        g_remoteReplaySnap.valid = false;
        return;
    }
    MountRemoteWindowSafetyProbeIfArmed();
    BYTE* world = g_exeBase + WORLD_RVA;
    g_remoteReplaySnap.savedMuteByte = 0;
    SafeReadPod(g_exeBase + SOUND_MUTE_BYTE_RVA, &g_remoteReplaySnap.savedMuteByte);
    uint8_t muteVal = 1;
    SafeWritePod(g_exeBase + SOUND_MUTE_BYTE_RVA, muteVal);

    g_remoteReplaySnap.hasWarningText =
        SafeMemcpyPod(g_remoteReplaySnap.savedWarningText, world + WORLD_WARNING_TEXT_OFFSET, WORLD_WARNING_TEXT_BYTES);
    g_remoteReplaySnap.savedWarningTimer = 0.0f;
    g_remoteReplaySnap.savedPlacementError = 0;
    SafeReadPod(world + WORLD_WARNING_TIMER_OFFSET, &g_remoteReplaySnap.savedWarningTimer);
    SafeReadPod(world + WORLD_PLACEMENT_ERROR_OFFSET, &g_remoteReplaySnap.savedPlacementError);

    g_remoteReplaySnap.brushSoundCount = 0;
    uintptr_t bsBegin = 0, bsEnd = 0;
    if (SafeReadPod(world + WORLD_BRUSH_SOUNDS_BEGIN_OFFSET, &bsBegin) &&
        SafeReadPod(world + WORLD_BRUSH_SOUNDS_END_OFFSET, &bsEnd) &&
        bsBegin != 0 && bsEnd > bsBegin && ((bsEnd - bsBegin) % BRUSH_SOUND_REC_SIZE) == 0) {
        for (uintptr_t p = bsBegin; p < bsEnd && g_remoteReplaySnap.brushSoundCount < MAX_BRUSH_SOUND_SNAPSHOT; p += BRUSH_SOUND_REC_SIZE) {
            float vol = 0.0f;
            uint8_t act = 0;
            if (SafeReadPod((const void*)(p + BRUSH_SOUND_VOL_OFFSET), &vol) &&
                SafeReadPod((const void*)(p + BRUSH_SOUND_ACTIVE_OFFSET), &act)) {
                BrushSoundSnapshotItem& item = g_remoteReplaySnap.brushSounds[g_remoteReplaySnap.brushSoundCount++];
                item.recAddr = p;
                item.vol     = vol;
                item.active  = act;
            }
        }
    }

    g_remoteReplaySnap.hasOpenWindows =
        SafeReadPod(g_exeBase + WORLD_OPEN_WINDOWS_BEGIN_RVA, &g_remoteReplaySnap.savedOpenWinBegin) &&
        SafeReadPod(g_exeBase + WORLD_OPEN_WINDOWS_END_RVA, &g_remoteReplaySnap.savedOpenWinEnd);
    if (g_remoteReplaySnap.hasOpenWindows) {
        SafeWritePod(g_exeBase + WORLD_OPEN_WINDOWS_END_RVA, g_remoteReplaySnap.savedOpenWinBegin);
    }
    g_remoteReplaySnap.savedActiveOrbitView = -1;
    g_remoteReplaySnap.hasActiveOrbitView =
        SafeReadPod(world + WORLD_ACTIVE_ORBIT_VIEW_OFFSET, &g_remoteReplaySnap.savedActiveOrbitView);
    g_remoteReplaySnap.valid = true;
}

static void SanitizeRestoredOpenWindowsAfterRemoteReplay(void* winBegin, void* winEnd);

static void RestoreRemoteReplaySnapshot()
{
    if (!g_remoteReplaySnap.valid || !g_exeBase) return;
    BYTE* world = g_exeBase + WORLD_RVA;

    if (g_remoteReplaySnap.hasActiveOrbitView) {
        SafeWritePod(world + WORLD_ACTIVE_ORBIT_VIEW_OFFSET, g_remoteReplaySnap.savedActiveOrbitView);
    }

    if (g_remoteReplaySnap.hasOpenWindows) {
        void* curBegin = nullptr;
        if (SafeReadPod(g_exeBase + WORLD_OPEN_WINDOWS_BEGIN_RVA, &curBegin) &&
            curBegin == g_remoteReplaySnap.savedOpenWinBegin) {
            SafeWritePod(g_exeBase + WORLD_OPEN_WINDOWS_END_RVA, g_remoteReplaySnap.savedOpenWinEnd);
            SanitizeRestoredOpenWindowsAfterRemoteReplay(
                g_remoteReplaySnap.savedOpenWinBegin, g_remoteReplaySnap.savedOpenWinEnd);
        }
    }

    uintptr_t bsBegin = 0, bsEnd = 0;
    if (SafeReadPod(world + WORLD_BRUSH_SOUNDS_BEGIN_OFFSET, &bsBegin) &&
        SafeReadPod(world + WORLD_BRUSH_SOUNDS_END_OFFSET, &bsEnd) &&
        bsBegin != 0 && bsEnd > bsBegin) {
        for (int i = 0; i < g_remoteReplaySnap.brushSoundCount; ++i) {
            const BrushSoundSnapshotItem& item = g_remoteReplaySnap.brushSounds[i];
            if (item.recAddr >= bsBegin && item.recAddr + BRUSH_SOUND_REC_SIZE <= bsEnd) {
                SafeWritePod((void*)(item.recAddr + BRUSH_SOUND_VOL_OFFSET), item.vol);
                SafeWritePod((void*)(item.recAddr + BRUSH_SOUND_ACTIVE_OFFSET), item.active);
            }
        }
    }

    if (g_remoteReplaySnap.hasWarningText) {
        SafeMemcpyPod(world + WORLD_WARNING_TEXT_OFFSET, g_remoteReplaySnap.savedWarningText, WORLD_WARNING_TEXT_BYTES);
        SafeWritePod(world + WORLD_WARNING_TIMER_OFFSET, g_remoteReplaySnap.savedWarningTimer);
        SafeWritePod(world + WORLD_PLACEMENT_ERROR_OFFSET, g_remoteReplaySnap.savedPlacementError);
    }

    SafeWritePod(g_exeBase + SOUND_MUTE_BYTE_RVA, g_remoteReplaySnap.savedMuteByte);
    UnmountRemoteWindowSafetyProbeAfterRestore();
    g_remoteReplaySnap.valid = false;
}

bool Commands_IsApplyingRemote()
{
    return InterlockedCompareExchange(&g_remoteReplayDepth, 0, 0) > 0;
}

void Commands_BeginRemoteReplayScope()
{
    if (InterlockedIncrement(&g_remoteReplayDepth) == 1) {
        SaveRemoteReplaySnapshot();
    }
}

void Commands_EndRemoteReplayScope()
{
    LONG cur = InterlockedCompareExchange(&g_remoteReplayDepth, 0, 0);
    if (cur <= 0) return;
    if (InterlockedDecrement(&g_remoteReplayDepth) == 0) {
        RestoreRemoteReplaySnapshot();
    }
}

static void (*g_wndClearCachesTestFn)(void*, void*) = nullptr;

void Commands_SetWndClearCachesForTest(void (*fn)(void* world, void* wnd))
{
    g_wndClearCachesTestFn = fn;
}

static void SafeClearVehicleWindowCaches(uintptr_t wnd)
{
    typedef void (__fastcall* FnWndClearCaches)(void*, void*);
    static const uint8_t kWndClearExpect[9] = { 0x48, 0x85, 0xD2, 0x0F, 0x84, 0x4A, 0x03, 0x00, 0x00 };
    void* world = g_exeBase ? static_cast<void*>(g_exeBase + WORLD_RVA) : nullptr;
    void* wndPtr = reinterpret_cast<void*>(wnd);
    if (g_wndClearCachesTestFn) {
        DiagLog_BeginSafeSeh();
        __try {
            g_wndClearCachesTestFn(world, wndPtr);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        DiagLog_EndSafeSeh();
    } else if (g_exeBase && SafeBytesMatch(g_exeBase + RVA_WND_CLEAR_CACHES, kWndClearExpect, sizeof(kWndClearExpect))) {
        const FnWndClearCaches fn = reinterpret_cast<FnWndClearCaches>(g_exeBase + RVA_WND_CLEAR_CACHES);
        DiagLog_BeginSafeSeh();
        __try {
            fn(world, wndPtr);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        DiagLog_EndSafeSeh();
    }
    const uintptr_t zero = 0;
    (void)SafeWritePod(reinterpret_cast<void*>(wnd + WND_CACHE_PTR0_OFFSET), zero);
    (void)SafeWritePod(reinterpret_cast<void*>(wnd + WND_CACHE_PTR1_OFFSET), zero);
    (void)SafeWritePod(reinterpret_cast<void*>(wnd + WND_CACHE_PTR2_OFFSET), zero);
}

static bool ResolveOpenWindowVectorRange(uintptr_t* outBegin, uintptr_t* outEnd)
{
    *outBegin = 0;
    *outEnd = 0;
    if (Commands_IsApplyingRemote() && g_remoteReplaySnap.valid && g_remoteReplaySnap.hasOpenWindows) {
        *outBegin = reinterpret_cast<uintptr_t>(g_remoteReplaySnap.savedOpenWinBegin);
        *outEnd = reinterpret_cast<uintptr_t>(g_remoteReplaySnap.savedOpenWinEnd);
        return true;
    }
    if (!g_exeBase) return false;
    return SafeReadPod(g_exeBase + WORLD_OPEN_WINDOWS_BEGIN_RVA, outBegin) &&
           SafeReadPod(g_exeBase + WORLD_OPEN_WINDOWS_END_RVA, outEnd);
}

static bool ValidateOpenWindowPtrRange(uintptr_t begin, uintptr_t end, size_t* outCount)
{
    *outCount = 0;
    if (!begin || end <= begin || ((end - begin) % sizeof(uintptr_t)) != 0) return false;
    const size_t count = static_cast<size_t>((end - begin) / sizeof(uintptr_t));
    if (count == 0 || count > 4096u || !IsPointerLikeX64(static_cast<uint64_t>(begin))) return false;
    *outCount = count;
    return true;
}

template <typename Fn>
static void ForEachOpenWindowInRange(uintptr_t begin, uintptr_t end, Fn&& fn)
{
    size_t count = 0;
    if (!ValidateOpenWindowPtrRange(begin, end, &count)) return;
    for (size_t i = 0; i < count; ++i) {
        uintptr_t wnd = 0;
        if (!SafeReadPod(reinterpret_cast<const void*>(begin + i * sizeof(uintptr_t)), &wnd)) break;
        if (!wnd || !IsPointerLikeX64(static_cast<uint64_t>(wnd))) continue;
        fn(wnd);
    }
}

template <typename Fn>
static void ForEachResolvedOpenWindow(Fn&& fn)
{
    uintptr_t begin = 0, end = 0;
    if (!ResolveOpenWindowVectorRange(&begin, &end)) return;
    ForEachOpenWindowInRange(begin, end, fn);
}

void Commands_MarkOpenWindowsShouldClose(uintptr_t target)
{
    if (!target) return;
    const uint8_t shouldClose = 1;
    ForEachResolvedOpenWindow([&](uintptr_t wnd) {
        uintptr_t wndTarget = 0;
        if (SafeReadPod(reinterpret_cast<const void*>(wnd + WND_BUILDING_PTR_OFFSET), &wndTarget) &&
            wndTarget == target) {
            (void)SafeWritePod(reinterpret_cast<void*>(wnd + WND_SHOULD_CLOSE_OFFSET), shouldClose);
        }
    });
}

static void ClearWindowPtrSlotIfMatches(uintptr_t wnd, unsigned offset, uintptr_t matchPtr, bool forceClear)
{
    void* slot = reinterpret_cast<void*>(wnd + offset);
    uintptr_t cur = 0;
    if (forceClear || (SafeReadPod(slot, &cur) && cur == matchPtr)) {
        const uintptr_t zero = 0;
        (void)SafeWritePod(slot, zero);
    }
}

static void SanitizeWindowOnVehicleDestroyed(uintptr_t wnd, uintptr_t veh)
{
    uintptr_t target = 0;
    const bool hasTarget = SafeReadPod(reinterpret_cast<const void*>(wnd + WND_BUILDING_PTR_OFFSET), &target);
    if (hasTarget && target == veh) {
        const uint8_t shouldClose = 1;
        (void)SafeWritePod(reinterpret_cast<void*>(wnd + WND_SHOULD_CLOSE_OFFSET), shouldClose);
    }

    int32_t kind = 0;
    const bool hasKind = SafeReadPod(reinterpret_cast<const void*>(wnd + WND_KIND_OFFSET), &kind);
    const bool clearAllVehCaches = hasTarget && hasKind && (kind == 1) && (target == veh);
    if (hasKind && kind != 8) {
        ClearWindowPtrSlotIfMatches(wnd, WND_FOLLOW_CAM_TARGET_OFFSET, veh, clearAllVehCaches);
    }

    ClearWindowPtrSlotIfMatches(wnd, WND_CACHE_PTR0_OFFSET, veh, clearAllVehCaches);
    ClearWindowPtrSlotIfMatches(wnd, WND_CACHE_PTR1_OFFSET, veh, clearAllVehCaches);
    ClearWindowPtrSlotIfMatches(wnd, WND_CACHE_PTR2_OFFSET, veh, clearAllVehCaches);
}

void Commands_NotifyVehicleDestroyed(uintptr_t veh)
{
    if (!veh) return;
    ForEachResolvedOpenWindow([veh](uintptr_t wnd) {
        SanitizeWindowOnVehicleDestroyed(wnd, veh);
    });
}

void Commands_NotifyLineDestroyed(uintptr_t line)
{
    Commands_MarkOpenWindowsShouldClose(line);
}

static bool IsNonLineEntityInspectorKind(int32_t kind)
{
    constexpr uint32_t kMask =
        (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 5) | (1u << 10);
    const uint32_t u = static_cast<uint32_t>(kind);
    return (u <= 10u) && (((1u << u) & kMask) != 0u);
}

static bool IsAllocatedPtrStdVector(const void* vecHeader)
{
    uintptr_t bounds[2] = { 0, 0 };
    if (!vecHeader || !SafeMemcpyPod(bounds, vecHeader, sizeof(bounds))) return false;
    return bounds[0] != 0 && bounds[1] >= bounds[0] &&
           ((bounds[1] - bounds[0]) % sizeof(uintptr_t)) == 0 &&
           IsPointerLikeX64(static_cast<uint64_t>(bounds[0]));
}

struct RestoredWindowWorldLists {
    uintptr_t   unfilteredVehBounds[2];
    const void* vehVecHdr;
    const void* expLineHdr;
    const void* impLineHdr;
    bool        canCheckVehicles;
    bool        canCheckLines;
};

static void BuildRestoredWindowWorldLists(RestoredWindowWorldLists* out)
{
    *out = {};
    if (!g_exeBase) return;

    if (TwoStates_GetUnfilteredWorldVecRange(
            WORLD_VEHICLES_OFFSET, &out->unfilteredVehBounds[0], &out->unfilteredVehBounds[1])) {
        out->vehVecHdr = out->unfilteredVehBounds;
    } else {
        out->vehVecHdr = g_exeBase + VEC_VEHICLES_BEGIN_RVA;
    }
    out->canCheckVehicles = IsAllocatedPtrStdVector(out->vehVecHdr);

    uintptr_t linesMgr = 0;
    if (!SafeReadPod(g_exeBase + WORLD_RVA + WORLD_LINES_OFFSET, &linesMgr) ||
        !linesMgr || !IsPointerLikeX64(static_cast<uint64_t>(linesMgr))) {
        return;
    }
    const void* candExp = reinterpret_cast<const void*>(linesMgr + LINES_MGR_EXPLICIT_BEGIN_OFF);
    const void* candImp = reinterpret_cast<const void*>(linesMgr + LINES_MGR_IMPLICIT_BEGIN_OFF);
    if (IsAllocatedPtrStdVector(candExp)) out->expLineHdr = candExp;
    if (IsAllocatedPtrStdVector(candImp)) out->impLineHdr = candImp;
    out->canCheckLines = (out->expLineHdr != nullptr) || (out->impLineHdr != nullptr);
}

static void SanitizeOneRestoredOpenWindow(uintptr_t wnd, const RestoredWindowWorldLists& lists)
{
    uint8_t shouldClose = 0;
    int32_t dlgId = 0;
    uintptr_t target = 0;
    int32_t kind = -1;
    if (!SafeReadPod(reinterpret_cast<const void*>(wnd + WND_SHOULD_CLOSE_OFFSET), &shouldClose) ||
        shouldClose != 0 ||
        !SafeReadPod(reinterpret_cast<const void*>(wnd + WND_DIALOG_ID_OFFSET), &dlgId) ||
        !SafeReadPod(reinterpret_cast<const void*>(wnd + WND_BUILDING_PTR_OFFSET), &target) ||
        !SafeReadPod(reinterpret_cast<const void*>(wnd + WND_KIND_OFFSET), &kind)) {
        return;
    }

    if (dlgId == 0 && !IsPointerLikeX64(static_cast<uint64_t>(target)) && IsNonLineEntityInspectorKind(kind)) {
        const uint8_t closeFlag = 1;
        (void)SafeWritePod(reinterpret_cast<void*>(wnd + WND_SHOULD_CLOSE_OFFSET), closeFlag);
        if (kind == 1) {
            ClearWindowPtrSlotIfMatches(wnd, WND_FOLLOW_CAM_TARGET_OFFSET, 0, true);
            ClearWindowPtrSlotIfMatches(wnd, WND_CACHE_PTR0_OFFSET, 0, true);
            ClearWindowPtrSlotIfMatches(wnd, WND_CACHE_PTR1_OFFSET, 0, true);
            ClearWindowPtrSlotIfMatches(wnd, WND_CACHE_PTR2_OFFSET, 0, true);
        }
    }

    if (target == 0) return;
    const void* targetPtr = reinterpret_cast<const void*>(target);
    if (kind == 1 && lists.canCheckVehicles && !TwoStates_PtrInStdVector(lists.vehVecHdr, targetPtr)) {
        Commands_NotifyVehicleDestroyed(target);
        return;
    }
    if (kind == 8 && lists.canCheckLines) {
        const bool inExp = (lists.expLineHdr != nullptr) && TwoStates_PtrInStdVector(lists.expLineHdr, targetPtr);
        const bool inImp = (lists.impLineHdr != nullptr) && TwoStates_PtrInStdVector(lists.impLineHdr, targetPtr);
        if (!inExp && !inImp) {
            Commands_NotifyLineDestroyed(target);
        }
    }
}

static void SanitizeRestoredOpenWindowsAfterRemoteReplay(void* winBegin, void* winEnd)
{
    if (winBegin == winEnd) return;
    const uintptr_t begin = reinterpret_cast<uintptr_t>(winBegin);
    const uintptr_t end = reinterpret_cast<uintptr_t>(winEnd);
    size_t count = 0;
    if (!ValidateOpenWindowPtrRange(begin, end, &count)) return;

    RestoredWindowWorldLists lists = {};
    BuildRestoredWindowWorldLists(&lists);
    ForEachOpenWindowInRange(begin, end, [&](uintptr_t wnd) {
        SanitizeOneRestoredOpenWindow(wnd, lists);
    });
}

void Commands_NotifyBuildingDestroyed(uintptr_t bld)
{
    if (!bld || !Commands_IsApplyingRemote() ||
        !g_remoteReplaySnap.valid || !g_remoteReplaySnap.hasOpenWindows) {
        return;
    }
    const uintptr_t begin = reinterpret_cast<uintptr_t>(g_remoteReplaySnap.savedOpenWinBegin);
    const uintptr_t end   = reinterpret_cast<uintptr_t>(g_remoteReplaySnap.savedOpenWinEnd);
    const uint8_t shouldClose = 1;
    ForEachOpenWindowInRange(begin, end, [&](uintptr_t wnd) {
        uintptr_t wndBld = 0;
        if (SafeReadPod(reinterpret_cast<const void*>(wnd + WND_BUILDING_PTR_OFFSET), &wndBld) &&
            wndBld == bld) {
            (void)SafeWritePod(reinterpret_cast<void*>(wnd + WND_SHOULD_CLOSE_OFFSET), shouldClose);
        }

        int32_t wndKind = 0;
        if (!SafeReadPod(reinterpret_cast<const void*>(wnd + WND_KIND_OFFSET), &wndKind)) return;
        if (wndKind == 1) {
            SafeClearVehicleWindowCaches(wnd);
        } else if (wndKind == 8) {
            uintptr_t sub = 0;
            if (SafeReadPod(reinterpret_cast<const void*>(wnd + WND_SUB_PTR_OFFSET), &sub) &&
                sub && IsPointerLikeX64(static_cast<uint64_t>(sub))) {
                (void)SafeErasePtrFromVector(reinterpret_cast<void*>(sub + WND_SUB_BLDS_BEGIN_OFF), bld, 4096u);
            }
        }
    });
}

bool Commands_OnPlaySound2D(void* mgr, const char* name, unsigned char loop, float vol, const char* tag)
{
    if (Commands_IsApplyingRemote()) return false;
    return o_playSound2D ? o_playSound2D(mgr, name, loop, vol, tag) : true;
}

bool Commands_OnPlaySound3D(void* mgr, const char* name, const float* pos, unsigned char loop, float param5)
{
    if (Commands_IsApplyingRemote()) {
        if (!pos || !g_exeBase) return false;
        float src[3] = {};
        float eye[3] = {};
        if (!SafeMemcpyPod(src, pos, sizeof(src)) ||
            !SafeMemcpyPod(eye, g_exeBase + CAMERA_EYE_RVA, sizeof(eye))) {
            return false;
        }
        float dx = src[0] - eye[0];
        float dy = src[1] - eye[1];
        float dz = src[2] - eye[2];
        float distSq = dx * dx + dy * dy + dz * dz;
        if (!isfinite(distSq) || distSq > (REMOTE_3D_SOUND_MAX_DIST * REMOTE_3D_SOUND_MAX_DIST)) {
            return false;
        }
    }
    return o_playSound3D ? o_playSound3D(mgr, name, pos, loop, param5) : true;
}

static bool IsForeignTerritoryNotification(uintptr_t msgPtr)
{
    if (!msgPtr || !TwoStates_IsActive()) return false;
    float x = 0.0f, z = 0.0f;
    if (!SafeReadPod((const void*)(msgPtr + NOTIF_MSG_POS_X_OFFSET), &x) ||
        !SafeReadPod((const void*)(msgPtr + NOTIF_MSG_POS_Z_OFFSET), &z)) {
        return false;
    }
    if (!isfinite(x) || !isfinite(z)) return false;
    if (fabsf(x) <= 1.0f && fabsf(z) <= 1.0f) return false;
    return TwoStates_GetStateAtWorldPos(x, z) != TwoStates_LocalState();
}

long long Commands_OnCreatePopupWindow(long long world, int kind, long long ptr, int subkind, long long p5,
                                       int popupType, int stringId, long long p8, long long p9)
{
    if (Commands_IsApplyingRemote()) return 0;
    if (TwoStates_IsActive() && kind == 4 && subkind == 4 && popupType == WINDOW_POPUP_TYPE_SPACE_PAYOUT) {
        const int spaceOwner = TwoStates_GetSpaceActiveOwner();
        if (spaceOwner != 0 && spaceOwner != TwoStates_LocalState()) return 0;
    }
    if (kind == 2 && subkind == 5 && IsForeignTerritoryNotification((uintptr_t)ptr)) {
        return 0;
    }
    return o_createPopupWindow ? o_createPopupWindow(world, kind, ptr, subkind, p5, popupType, stringId, p8, p9) : 1;
}

void Commands_OnRebuildNotificationPopups(long long world)
{
    if (o_rebuildNotificationPopups) {
        o_rebuildNotificationPopups(world);
    }
    if (!world || !TwoStates_IsActive()) return;
    uintptr_t* begin = nullptr;
    uintptr_t* end = nullptr;
    if (!SafeReadPod((const void*)((uintptr_t)world + WORLD_NOTIF_POPUPS_BEGIN_OFFSET), &begin) ||
        !SafeReadPod((const void*)((uintptr_t)world + WORLD_NOTIF_POPUPS_END_OFFSET), &end) ||
        !begin || end <= begin || (end - begin) > 4096) {
        return;
    }
    uintptr_t* writeIt = begin;
    for (uintptr_t* readIt = begin; readIt < end; ++readIt) {
        uintptr_t msgPtr = 0;
        if (!SafeReadPod(readIt, &msgPtr)) continue;
        if (IsForeignTerritoryNotification(msgPtr)) continue;
        if (writeIt != readIt) {
            SafeWritePod(writeIt, msgPtr);
        }
        ++writeIt;
    }
    if (writeIt != end) {
        SafeWritePod((void*)((uintptr_t)world + WORLD_NOTIF_POPUPS_END_OFFSET), writeIt);
    }
}

bool Commands_InstallHooks()
{
    if (!H || !g_exe || !g_exeBase) return false;
    bool snd2d = PatchIat(g_exe, DLL_ENGINE, "?PlaySound2D@C3D_SOUNDMANAGER@@QEAA_NPEAD_NM0@Z",
                          (void*)&Commands_OnPlaySound2D, (void**)&o_playSound2D, "republicmp play sound 2d");
    bool snd3d = PatchIat(g_exe, DLL_ENGINE, "?PlaySound3D@C3D_SOUNDMANAGER@@QEAA_NPEADVC3DVECTOR3@@_NM@Z",
                          (void*)&Commands_OnPlaySound3D, (void**)&o_playSound3D, "republicmp play sound 3d");
    bool popup = InstallInlineHook(g_exeBase + WARNING_POPUP_CREATE_RVA, (void*)&Commands_OnCreatePopupWindow,
                                   (void**)&o_createPopupWindow, kCreatePopupWindowExpect,
                                   sizeof(kCreatePopupWindowExpect), "republicmp warning popup create");
    bool notif = InstallInlineHook(g_exeBase + NOTIFICATION_REBUILD_POPUPS_RVA, (void*)&Commands_OnRebuildNotificationPopups,
                                   (void**)&o_rebuildNotificationPopups, kRebuildNotificationPopupsExpect,
                                   sizeof(kRebuildNotificationPopupsExpect), "republicmp notification rebuild popups");
    Logf("republicmp  COMMANDS: hooks installed (sound2D=%d, sound3D=%d, warningPopup=%d, notifPopups=%d)",
         snd2d ? 1 : 0, snd3d ? 1 : 0, popup ? 1 : 0, notif ? 1 : 0);
    return snd2d && snd3d && popup && notif;
}
