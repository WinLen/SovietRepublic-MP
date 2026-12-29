// SPDX-License-Identifier: GPL-3.0-only
// See brush_tools.h. Follows SoylentGreed's terrain tool route (RepublicLAN,
// read against the disassembly of 1.1.1.9).
#include "brush_tools.h"
#include "commands.h"
#include "world_refs.h"
#include "../core/engine_rva.h"
#include "../core/safe_mem.h"
#include "../determinism/sim_patches.h"
#include "../session/two_states.h"
#include "../session/save_sync.h"
#include "../ui/native_menu.h"
#include "../ui/lang.h"
#include "../world_sync/buildings/build_sync.h"
#include "../world_sync/terrain/terrain_hook.h"
#include "../world_sync/view_list_scope.h"
#include <limits.h>
#include <math.h>
#include <string.h>

typedef unsigned __int64 U64;

#ifndef TIMER_RVA
#define TIMER_RVA 0xA1EEF0u     // the game timer the tools' PowerTime reads (16 bytes)
#endif
#define DOWN_RVA 0xA9EF50
#define PRESS_RVA 0xA9EF51
#define INPUT_RVA 0xA9EC50      // C3D_INPUT
#define SELECTED_OFFSET 0xD4C8
#define MENU_OFFSET WORLD_BUILD_MENU_BEGIN_OFFSET // the build menu's records: begin, end
#define MENU_STRIDE BUILD_MENU_RECORD_STRIDE      // name at +0
#define NAME_BYTES 32
static const unsigned kMenus[3] = { 0xFEC, 0xFEE, 0xFF3 };

// World words of a sample and of the tool's state.
#define CURSOR_OFFSET 0xF9C
#define BRUSH_OFFSET 0xFC8
#define HELD_OFFSET 0xD35C
#define COST_OFFSET 0xD410
#define SETTING374_OFFSET 0xD414
#define SETTING338_OFFSET 0xD3D8
#define TARGET_OFFSET 0xD4F8    // the level height
#define TIMERS_OFFSET 0xD4FC    // ten sound timers
#define TREE_OFFSET WORLD_TREE_BRUSH_ACCUM_OFFSET // the tree tool's accumulator

#define KINDS 4
#define TREE_KIND 3
static const unsigned kRoutines[KINDS] = { 0x3C7AD0, 0x3CCFE0, 0x3EBDD0, 0x317A50 };
static const unsigned char kEntries[KINDS][16] = {
    { 0x48, 0x8b, 0xc4, 0x55, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8d, 0xa8, 0xd8 },
    { 0x40, 0x53, 0x48, 0x83, 0xec, 0x50, 0x80, 0xb9, 0xec, 0x0f, 0x00, 0x00, 0x00, 0x48, 0x8b, 0xd9 },
    { 0x48, 0x8b, 0xc4, 0x55, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8d, 0xa8, 0x58 },
    { 0x48, 0x8b, 0xc4, 0x55, 0x53, 0x56, 0x57, 0x41, 0x56, 0x48, 0x8d, 0xa8, 0xd8, 0xfe, 0xff, 0xff },
};
static const char* const kKindText[KINDS] = { "terrain", "tree demolition", "topsoil", "tree" };

// 3a8a70's reads of C3D_INPUT (call [import], 6 bytes): 0 GetMouseLeftPressAOff, 1 GetMouseLeftPress.
struct InputSite {
    unsigned site, getter;
};
static const InputSite kInputSites[3] = { { 0x3C98B0, 0 }, { 0x3C9AB8, 1 }, { 0x3C9B09, 1 } };
static const unsigned kInputSlots[2] = { 0x8B1950, 0x8B1958 };

// 3a8a70's, 2bade0's and 4fcaf0's construction ledger rows (call 2fdb00, 5 bytes): the stroke's
// cost in dollars (world +11330) and in rubles (+11360), written when it pays.
#define LEDGER_RVA 0x31C090
#define RESOURCE_BY_NAME_RVA 0x2C6380 // (world, name) -> resource definition
static const unsigned kLedgerCalls[6] = { 0x3C9C2D, 0x3C9D43, 0x2E83C4, 0x2E84B2, 0x53D834, 0x53D931 };

#pragma pack(push, 1)
struct BrushState {
    float held, cost, timers[10], tree;
};
struct BrushSample {
    float cursor[3], brush, target, setting374;
    int setting338;
    unsigned char timer[16];
    unsigned char press, pressOff, pad[2];
    BrushState state;
};
struct BrushMsg {
    unsigned origin;          // the clicking PC (its own press prompt)
    unsigned serial, sequence; // the stroke and this sample's place in it
    int kind, mode;
    int record;               // the tool: its place in the build menu
    char name[NAME_BYTES];    // and its name, a check
    BrushSample sample;
};
// A construction ledger row the stroke wrote on its own PC (see RelayLedger).
struct LedgerMsg {
    unsigned ledger;          // world offset: 0x113C8 dollars, 0x113F8 rubles
    char resource[64];        // the row's resource definition, by name
    float value8;             // the row's floats
    unsigned valueC;
    float a4, a6;             // 2fdb00's other arguments
    unsigned a5, a7;
};
#pragma pack(pop)

typedef U64 (*ToolFn)(U64 world, U64 a2);
typedef U64 (*LedgerFn)(U64 world, U64 row, U64 ledger, float a4, U64 a5, float a6, U64 a7);
typedef U64 (*ResourceByNameFn)(U64 world, const char* name);
typedef bool (*GetterFn)(void* input);

static int g_ready[KINDS] = { -1, -1, -1, -1 };
static bool g_inputsRelayed = false;
static GetterFn g_getters[2];
static unsigned g_origin = 0;

void BrushTools_Bind(const TsmHost* host)
{
    TsmBind(host);
    g_origin = (unsigned)(GetTickCount64() * 2246822519u) ^ (GetCurrentProcessId() << 8) ^ 0x42525348u;
    if (!g_origin) g_origin = 1;
}

static BYTE* World() { return g_exeBase + WORLD_RVA; }

bool BrushTools_Ready(int kind)
{
    if (kind < 0 || kind >= KINDS) return false;
    if (g_ready[kind] < 0) {
        g_ready[kind] = memcmp(g_exeBase + kRoutines[kind], kEntries[kind], 16) == 0 ? 1 : 0;
        if (kind == 0 && !g_inputsRelayed) g_ready[kind] = 0;
        if (!g_ready[kind]) Logf("republicmp  BRUSH: the %s tool's routine differs - its edits stay as before", kKindText[kind]);
    }
    return g_ready[kind] == 1;
}

// ---------------------------------------------------------------------------
// The press answers: forced on a replay, this PC's own otherwise
// ---------------------------------------------------------------------------

static DWORD g_forcedThread = 0;
static bool g_forced[2];

static bool Answer(int getter, void* input)
{
    if (g_forcedThread && g_forcedThread == GetCurrentThreadId()) return g_forced[getter];
    return g_getters[getter] ? g_getters[getter](input) : false;
}

static bool RelayPressOff(void* input) { return Answer(0, input); }
static bool RelayPress(void* input) { return Answer(1, input); }

unsigned BrushTools_GetOriginForTest()
{
    return g_origin;
}

bool BrushTools_QueryForcedInputForTest(int getter)
{
    if (getter < 0 || getter >= 2) return false;
    if (g_forcedThread && g_forcedThread == GetCurrentThreadId()) return g_forced[getter];
    return false;
}

// A stroke pays its cost on this PC's own run of the tool, the one with the
// button hidden (to the tool the button was let go): the money it takes becomes
// a command (lockstep/commands), and the row it writes into the construction
// ledger - which the construction sites' payments read - stayed on this PC
// alone: every site paid a little more there, the money split. The row is a
// command too, written on every PC; the replays (button down) write none.
static U64 RelayLedger(U64 world, U64 row, U64 ledger, float a4, U64 a5, float a6, U64 a7)
{
    LedgerFn original = (LedgerFn)(g_exeBase + LEDGER_RVA);
    if (!Commands_TakeLocal()) return original(world, row, ledger, a4, a5, a6, a7);
    LedgerMsg m = {};
    __try {
        m.ledger = (unsigned)(ledger - world);
        U64 resource = *(U64*)row;
        if ((m.ledger != 0x113D0 && m.ledger != 0x11400) || !resource) return original(world, row, ledger, a4, a5, a6, a7);
        strncpy_s(m.resource, (const char*)resource, _TRUNCATE);
        m.value8 = *(float*)(row + 8);
        m.valueC = *(unsigned*)(row + 12);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return original(world, row, ledger, a4, a5, a6, a7);
    }
    m.a4 = a4;
    m.a5 = (unsigned)(unsigned char)a5;
    m.a6 = a6;
    m.a7 = (unsigned)(unsigned char)a7;
    Commands_Submit(LS_CMD_LEDGER, &m, sizeof(m));
    return 0;
}

bool BrushTools_ApplyLedger(const void* data, size_t size)
{
    if (size != sizeof(LedgerMsg)) return false;
    LedgerMsg m;
    memcpy(&m, data, sizeof(m));
    m.resource[sizeof(m.resource) - 1] = 0;
    if (m.ledger != 0x113D0 && m.ledger != 0x11400) return false;
    U64 world = (U64)World();
    __try {
        U64 resource = ((ResourceByNameFn)(g_exeBase + RESOURCE_BY_NAME_RVA))(world, m.resource);
        if (!resource) {
            Logf("republicmp  BRUSH: no resource [%s] here - the ledger row is not written", m.resource);
            return false;
        }
        unsigned char row[16];
        memcpy(row, &resource, 8);
        memcpy(row + 8, &m.value8, 4);
        memcpy(row + 12, &m.valueC, 4);
        ((LedgerFn)(g_exeBase + LEDGER_RVA))(world, (U64)row, world + m.ledger, m.a4, m.a5, m.a6, m.a7);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Logf("republicmp  BRUSH: writing a ledger row faulted");
        return false;
    }
    return true;
}

#define DEMOLISH_TREES_SITE_RVA 0x3CCF16
#define DEMOLISH_PAINT_SITE_RVA 0x3CCF72
#define KIND_DEMOLISH_GROUND 4

#define BRUSH_PAD_VALID          0x01u
#define BRUSH_PAD_AUTOPAY_RUB    0x02u
#define BRUSH_PAD_AUTOPAY_USD    0x04u
#define BRUSH_PAD_FREE_LANDSCAPE 0x08u

static const unsigned char kReleaseExcavatorsPrologue[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x48, 0x8B, 0x81, 0x78, 0xD3, 0x00
};
static const unsigned char kClearTreesPrologue[16] = {
    0x48, 0x8B, 0xC4, 0x44, 0x88, 0x48, 0x20, 0x48, 0x89, 0x48, 0x08, 0x55, 0x48, 0x8D, 0x68, 0xE8
};
static const unsigned char kPaintGroundPrologue[16] = {
    0x4C, 0x8B, 0xDC, 0x49, 0x89, 0x5B, 0x10, 0x57, 0x48, 0x81, 0xEC, 0xF0, 0x00, 0x00, 0x00, 0x83
};

typedef void (*ClearTreesFn)(U64 world, const float* pos, float radius, unsigned char flag);
typedef void (*PaintGroundFn)(U64 world, const float* pos, int channel, float innerRadius,
                              float outerRadius, int alpha, float density, float scale);
typedef void (*ReleaseExcavatorsFn)(U64 world);

static bool HasBorrowedExcavatorsRaw(const BYTE* w)
{
    if (!w) return false;
    const U64 ptsBeg = *(const U64*)(w + WORLD_EXCAV_POINTS_BEGIN_OFFSET);
    const U64 ptsEnd = *(const U64*)(w + WORLD_EXCAV_POINTS_END_OFFSET);
    const U64 excBeg = *(const U64*)(w + WORLD_BORROWED_EXCAV_BEGIN_OFF);
    const U64 excEnd = *(const U64*)(w + WORLD_BORROWED_EXCAV_END_OFF);
    return excBeg != excEnd || ptsBeg != ptsEnd ||
           *(const int*)(w + SETTING338_OFFSET) != 0 ||
           *(const float*)(w + SETTING374_OFFSET) != 0.0f;
}

static void ReleaseBorrowedExcavatorsRaw(BYTE* w)
{
    if (!w || !HasBorrowedExcavatorsRaw(w)) return;
    if (!TerrainHook_IsCallableEngineRva(RELEASE_EXCAVATORS_RVA, kReleaseExcavatorsPrologue)) return;
    ((ReleaseExcavatorsFn)(g_exeBase + RELEASE_EXCAVATORS_RVA))((U64)w);
}

void BrushTools_ReleaseBorrowedExcavators()
{
    if (!g_exeBase) return;
    __try {
        ReleaseBorrowedExcavatorsRaw(World());
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

static void RelayDemolishTreesGround(U64 world, const float* pos, float radius, unsigned char flag)
{
    if (SaveSync_IsWaitingLobbyActive() || (NativeMenu_IsHostOnNextLoad() && SaveSync_IsWorldLoaded())) {
        SaveSync_NotifyWaitingLobbyActionBlocked();
        return;
    }
    if (!Commands_TakeLocal()) {
        ((ClearTreesFn)(g_exeBase + CLEAR_GROUND_OBJECTS_RVA))(world, pos, radius, flag);
        return;
    }
    __try {
        if (!TwoStates_CheckDemolishAllowed(pos[0], pos[2], Tr("снос деревьев/объектов", "tree/object clearing"))) return;
        BrushMsg m = {};
        m.origin = g_origin;
        m.kind = KIND_DEMOLISH_GROUND;
        memcpy(m.sample.cursor, pos, 12);
        m.sample.brush = radius;
        Commands_Submit(LS_CMD_BRUSH, &m, sizeof(m));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

static void RelayDemolishPaintGround(U64 world, const float* pos, int channel, float innerRadius,
                                     float outerRadius, int alpha, float density, float scale)
{
    if (SaveSync_IsWaitingLobbyActive() || (NativeMenu_IsHostOnNextLoad() && SaveSync_IsWorldLoaded())) {
        return;
    }
    if (!Commands_TakeLocal()) {
        ((PaintGroundFn)(g_exeBase + PAINT_GROUND_RVA))(world, pos, channel, innerRadius,
                                                         outerRadius, alpha, density, scale);
    }
}

bool BrushTools_Install()
{
    for (const InputSite& s : kInputSites) {
        BYTE* at = g_exeBase + s.site;
        int rel = 0;
        memcpy(&rel, at + 2, 4);
        if (at[0] != 0xFF || at[1] != 0x15 || s.site + 6 + rel != kInputSlots[s.getter]) {
            Logf("republicmp  BRUSH: the terrain tool's press read at 0x%X differs - terrain brushes stay as before", s.site);
            return false;
        }
    }
    for (unsigned site : kLedgerCalls) {
        BYTE* at = g_exeBase + site;
        int rel = 0;
        memcpy(&rel, at + 1, 4);
        if (at[0] != 0xE8 || site + 5 + rel != LEDGER_RVA) {
            Logf("republicmp  BRUSH: the terrain tool's ledger call at 0x%X differs - terrain brushes stay as before", site);
            return false;
        }
    }
    for (int g = 0; g < 2; g++) {
        g_getters[g] = *(GetterFn*)(g_exeBase + kInputSlots[g]);
        if (!g_getters[g]) return false;
    }
    BYTE* relay = AllocNear(g_exeBase, 4096);
    if (!relay) return false;
    void* targets[5] = {
        (void*)&RelayPressOff,
        (void*)&RelayPress,
        (void*)&RelayLedger,
        (void*)&RelayDemolishTreesGround,
        (void*)&RelayDemolishPaintGround
    };
    DWORD old;
    VirtualProtect(relay, 80, PAGE_EXECUTE_READWRITE, &old);
    for (int g = 0; g < 5; g++) {
        BYTE* r = relay + g * 16;
        r[0] = 0xFF; r[1] = 0x25; r[2] = r[3] = r[4] = r[5] = 0;
        memcpy(r + 6, &targets[g], 8);
    }
    VirtualProtect(relay, 80, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), relay, 80);
    for (unsigned site : kLedgerCalls) {
        BYTE* at = g_exeBase + site;
        long long to = (long long)(relay + 2 * 16) - (long long)(at + 5);
        if (to < INT_MIN || to > INT_MAX) return false;
        unsigned char code[5] = { 0xE8, 0, 0, 0, 0 };
        int rel32 = (int)to;
        memcpy(code + 1, &rel32, 4);
        DWORD prot;
        VirtualProtect(at, 5, PAGE_EXECUTE_READWRITE, &prot);
        memcpy(at, code, 5);
        VirtualProtect(at, 5, prot, &prot);
        FlushInstructionCache(GetCurrentProcess(), at, 5);
    }
    const unsigned int kDemGroundSites[2][2] = {
        { DEMOLISH_TREES_SITE_RVA, CLEAR_GROUND_OBJECTS_RVA },
        { DEMOLISH_PAINT_SITE_RVA, PAINT_GROUND_RVA }
    };
    for (int d = 0; d < 2; d++) {
        BYTE* at = g_exeBase + kDemGroundSites[d][0];
        int rel = 0;
        memcpy(&rel, at + 1, 4);
        if (at[0] == 0xE8 && kDemGroundSites[d][0] + 5 + rel == kDemGroundSites[d][1]) {
            long long to = (long long)(relay + (3 + d) * 16) - (long long)(at + 5);
            if (to >= INT_MIN && to <= INT_MAX) {
                unsigned char code[5] = { 0xE8, 0, 0, 0, 0 };
                int rel32 = (int)to;
                memcpy(code + 1, &rel32, 4);
                DWORD prot;
                VirtualProtect(at, 5, PAGE_EXECUTE_READWRITE, &prot);
                memcpy(at, code, 5);
                VirtualProtect(at, 5, prot, &prot);
                FlushInstructionCache(GetCurrentProcess(), at, 5);
            }
        }
    }
    for (const InputSite& s : kInputSites) {
        BYTE* at = g_exeBase + s.site;
        long long to = (long long)(relay + s.getter * 16) - (long long)(at + 5);
        if (to < INT_MIN || to > INT_MAX) return false;
        unsigned char code[6] = { 0xE8, 0, 0, 0, 0, 0x90 };
        int rel32 = (int)to;
        memcpy(code + 1, &rel32, 4);
        DWORD prot;
        VirtualProtect(at, 6, PAGE_EXECUTE_READWRITE, &prot);
        memcpy(at, code, 6);
        VirtualProtect(at, 6, prot, &prot);
        FlushInstructionCache(GetCurrentProcess(), at, 6);
    }
    g_inputsRelayed = true;
    g_ready[0] = -1;
    return true;
}

// ---------------------------------------------------------------------------
// Samples
// ---------------------------------------------------------------------------

static void ReadState(BYTE* world, BrushState& s)
{
    s.held = *(float*)(world + HELD_OFFSET);
    s.cost = *(float*)(world + COST_OFFSET);
    memcpy(s.timers, world + TIMERS_OFFSET, sizeof(s.timers));
    s.tree = *(float*)(world + TREE_OFFSET);
}

static void WriteState(BYTE* world, const BrushState& s)
{
    *(float*)(world + HELD_OFFSET) = s.held;
    *(float*)(world + COST_OFFSET) = s.cost;
    memcpy(world + TIMERS_OFFSET, s.timers, sizeof(s.timers));
    *(float*)(world + TREE_OFFSET) = s.tree;
}

void BrushTools_FillFixedTimer(unsigned char timerBytes[16], float fixedFps)
{
    if (!timerBytes) return;
    const float fps = (fixedFps > 0.0f) ? fixedFps : 30.0f;
    unsigned words[4] = {};
    memcpy(&words[0], &fps, sizeof(float)); // +0x00: sim FPS (PowerTime r9b == 0)
    memcpy(&words[1], &fps, sizeof(float)); // +0x04: UI FPS  (PowerTime r9b != 0)
    words[2] = (unsigned)(int)fps;
    words[3] = 1u;                          // +0x0C paused = 1, +0x0D menu = 0
    memcpy(timerBytes, words, sizeof(words));
}

static void ReadSample(BYTE* world, BrushSample& s)
{
    memcpy(s.cursor, world + CURSOR_OFFSET, 12);
    s.brush = *(float*)(world + BRUSH_OFFSET);
    s.target = *(float*)(world + TARGET_OFFSET);
    s.setting374 = *(float*)(world + SETTING374_OFFSET);
    s.setting338 = *(int*)(world + SETTING338_OFFSET);
    BrushTools_FillFixedTimer(s.timer, 30.0f);
    ReadState(world, s.state);
}

static void WriteSampleWithoutTimer(BYTE* world, const BrushSample& s, const BrushState& state)
{
    memcpy(world + CURSOR_OFFSET, s.cursor, 12);
    *(float*)(world + BRUSH_OFFSET) = s.brush;
    *(float*)(world + TARGET_OFFSET) = s.target;
    *(float*)(world + SETTING374_OFFSET) = s.setting374;
    *(int*)(world + SETTING338_OFFSET) = s.setting338;
    WriteState(world, state);
}

static void WriteSample(BYTE* world, const BrushSample& s, const BrushState& state)
{
    WriteSampleWithoutTimer(world, s, state);
    memcpy(g_exeBase + TIMER_RVA, s.timer, 16);
}

static int RecordPlace(U64 record, char name[NAME_BYTES])
{
    BYTE* world = World();
    U64 begin = *(U64*)(world + MENU_OFFSET), end = *(U64*)(world + MENU_OFFSET + 8);
    if (!record || !begin || end < begin || record < begin || record >= end || (record - begin) % MENU_STRIDE) return -1;
    memcpy(name, (const void*)record, NAME_BYTES);
    name[NAME_BYTES - 1] = 0;
    return (int)((record - begin) / MENU_STRIDE);
}

static U64 RecordAt(int place, const char* name)
{
    return Ref_FindBuildMenuRecord((U64)World(), place, name, NAME_BYTES);
}

// ---------------------------------------------------------------------------
// The clicking PC
// ---------------------------------------------------------------------------

struct Stroke {
    bool active;
    unsigned serial, sequence;
    int kind, mode, record;
    float target;
};
struct DeferredStepClick {
    bool hasSnapshot;
    bool hasTarget;
    float cursor[3];
    float brush;
    float target;
    U64 selectedRecord;
};
// Per clicking PC: the stroke the replays are on and the state they left.
struct StrokeIn {
    unsigned origin, serial, next;
    BrushState state;
};
static Stroke g_stroke = {};
static StrokeIn g_in[4] = {};
static unsigned g_serials = 0;
static ULONGLONG g_lastSampleTime = 0;
static float g_lastSamplePos[2] = { -1e9f, -1e9f };
static ULONGLONG g_testCurrentTimeMs = 0;
static bool g_deferredStepPress[KINDS] = {};
static DeferredStepClick g_deferredStepClick[KINDS] = {};

void BrushTools_ResetStepPressForTest()
{
    memset(g_deferredStepPress, 0, sizeof(g_deferredStepPress));
    memset(g_deferredStepClick, 0, sizeof(g_deferredStepClick));
    memset(g_in, 0, sizeof(g_in));
    g_stroke = {};
    g_lastSampleTime = 0;
    g_lastSamplePos[0] = -1e9f;
    g_lastSamplePos[1] = -1e9f;
}

void BrushTools_SetTestTimeMs(unsigned long long t)
{
    g_testCurrentTimeMs = t;
}

static bool AnyDeferredStepPress()
{
    for (int i = 0; i < KINDS; ++i) {
        if (g_deferredStepPress[i]) return true;
    }
    return false;
}

static void ClearActiveLocalStroke()
{
    g_stroke.active = false;
    g_lastSampleTime = 0;
    g_lastSamplePos[0] = -1e9f;
    g_lastSamplePos[1] = -1e9f;
}

float BrushTools_GetLockedTargetForTest()
{
    return g_stroke.target;
}

bool BrushTools_IsActive()
{
    if (!g_stroke.active) return false;
    if (g_exeBase) {
        const BYTE down = g_exeBase[DOWN_RVA];
        const BYTE press = g_exeBase[PRESS_RVA];
        U64 selected = 0;
        const bool selOk = SafeReadPod(World() + SELECTED_OFFSET, &selected);
        if ((down == 0 && press == 0 && !AnyDeferredStepPress()) || (selOk && selected == 0)) {
            ClearActiveLocalStroke();
            return false;
        }
    }
    return true;
}

static ULONGLONG BrushCurrentTimeMs()
{
    return g_testCurrentTimeMs != 0 ? g_testCurrentTimeMs : GetTickCount64();
}

static float ComputeTreeBrushWorldRadius(float brushUi)
{
    const float t = (brushUi - 1.0f) * 0.125f;
    const float r = t * t * 50.0f + 1.0f;
    return (isfinite(r) && r >= 1.0f) ? r : 1.0f;
}

static float ComputeBrushViewScopeMargin(int kind, float brushUi)
{
    if (kind == TREE_KIND) {
        return ComputeTreeBrushWorldRadius(brushUi) + 64.0f;
    }
    const float b = (isfinite(brushUi) && brushUi > 0.0f && brushUi <= 512.0f) ? brushUi : 10.0f;
    return fmaxf(64.0f, b * 8.0f + 64.0f);
}

float BrushTools_ComputeViewScopeMarginForTest(int kind, float brushUi)
{
    return ComputeBrushViewScopeMargin(kind, brushUi);
}

static float ComputeRealtimeBrushSampleFps(ULONGLONG prevMs, ULONGLONG nowMs)
{
    if (prevMs == 0 || nowMs <= prevMs) return 30.0f;
    ULONGLONG dtMs = nowMs - prevMs;
    if (dtMs < 16ULL) dtMs = 16ULL;
    if (dtMs > 200ULL) dtMs = 200ULL;
    return 1000.0f / (float)dtMs;
}

static bool BrushShouldThrottle(int kind, bool first, BYTE keptPress, const BrushMsg& m, ULONGLONG nowMs)
{
    if (first || keptPress) return false;
    if (nowMs < g_lastSampleTime) return true;
    const ULONGLONG elapsedMs = nowMs - g_lastSampleTime;
    if (kind == TREE_KIND) {
        // 0x317A50 plants on continuation frames every 65ms (including stationary hold to fill forest density).
        return elapsedMs < 66ULL;
    }
    const float dx = m.sample.cursor[0] - g_lastSamplePos[0];
    const float dz = m.sample.cursor[2] - g_lastSamplePos[1];
    const bool spaceGate = (dx * dx + dz * dz >= 0.25f);
    const ULONGLONG moveGateMs = (kind == 1) ? 55ULL : 33ULL;
    return elapsedMs < moveGateMs || (!spaceGate && elapsedMs < 100ULL);
}

static void CaptureDeferredStepClick(int kind, const BYTE* w)
{
    if (kind < 0 || kind >= KINDS || !w) return;
    DeferredStepClick& snap = g_deferredStepClick[kind];
    snap.hasSnapshot = SafeMemcpyPod(snap.cursor, w + CURSOR_OFFSET, 12) &&
                       SafeReadPod(w + BRUSH_OFFSET, &snap.brush) &&
                       SafeReadPod(w + SELECTED_OFFSET, &snap.selectedRecord) &&
                       snap.selectedRecord != 0;
}

static bool Sample(int kind, U64 world, int mode, BrushMsg& m, BYTE down, BYTE press,
                   const DeferredStepClick* releasedTapSnap)
{
    BYTE* w = (BYTE*)world;
    memset(&m, 0, sizeof(m));
    __try {
        U64 selectedRec = *(U64*)(w + SELECTED_OFFSET);
        if (!selectedRec && releasedTapSnap && releasedTapSnap->hasSnapshot) {
            selectedRec = releasedTapSnap->selectedRecord;
        }
        m.record = RecordPlace(selectedRec, m.name);
        if (m.record < 0) return false;
        ReadSample(w, m.sample);
        if (down == 0 && releasedTapSnap && releasedTapSnap->hasSnapshot) {
            memcpy(m.sample.cursor, releasedTapSnap->cursor, 12);
            m.sample.brush = releasedTapSnap->brush;
        }
        m.sample.pad[0] = (unsigned char)(BRUSH_PAD_VALID |
                                          (*(int*)(w + 0xB20) != 0 ? BRUSH_PAD_AUTOPAY_RUB : 0u) |
                                          (*(int*)(w + 0xB24) != 0 ? BRUSH_PAD_AUTOPAY_USD : 0u) |
                                          (w[WORLD_FREE_LANDSCAPE_OFFSET] != 0 ? BRUSH_PAD_FREE_LANDSCAPE : 0u));
        void* input = g_exeBase + INPUT_RVA;
        if (kind == 0) {
            // Read GetMouseLeftPress (g_getters[1]) BEFORE GetMouseLeftPressAOff (g_getters[0]),
            // because GetMouseLeftPressAOff clears [input+0x301] = 0. Also propagate `press`
            // (which includes g_deferredStepPress latched on a simulation step frame).
            const bool hwPress = g_getters[1] && g_getters[1](input);
            const bool hwPressOff = g_getters[0] && g_getters[0](input);
            m.sample.press = (hwPress || press != 0) ? 1 : 0;
            m.sample.pressOff = (hwPressOff || (press != 0 && w[0xFF7] == 0)) ? 1 : 0;
        } else if (kind == TREE_KIND) {
            m.sample.press = press ? 1 : 0; // the tree tool reads the byte itself
        }
        (void)mode;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static U64 MaskAndInvokeBrushTool(ToolFn tool, U64 world, U64 a2, BYTE* down, BYTE* press,
                                  bool preserveLockedTarget)
{
    BYTE* w = (BYTE*)world;
    const float lockedTarget = g_stroke.target;
    if (preserveLockedTarget) {
        *(float*)(w + TARGET_OFFSET) = lockedTarget;
    }
    const BYTE keptDown = *down;
    const BYTE keptPress = *press;
    *down = 0;
    *press = 0;
    const U64 r = tool(world, a2);
    *down = keptDown;
    *press = keptPress;
    if (preserveLockedTarget) {
        *(float*)(w + TARGET_OFFSET) = lockedTarget;
    }
    return r;
}

static bool CheckBrushTerritoryAllowed(int kind, const float cursor[3])
{
    if (kind == 1) {
        return TwoStates_CheckDemolishAllowed(cursor[0], cursor[2],
                                              Tr("снос деревьев/объектов", "tree/object clearing"));
    }
    return TwoStates_CheckBuildAllowed(cursor[0], cursor[2],
                                       Tr("изменение рельефа/деревьев", "terraforming/planting trees"));
}

static void PrimeSampleTimingAndTrigger(int kind, bool first, BYTE effectivePress,
                                        ULONGLONG prevTimeMs, ULONGLONG nowMs, BrushMsg& m)
{
    if (kind == TREE_KIND) {
        if (first || effectivePress) {
            m.sample.press = 1;
        } else {
            BrushTools_FillFixedTimer(m.sample.timer, ComputeRealtimeBrushSampleFps(prevTimeMs, nowMs));
        }
    } else if (kind == 1) {
        if (first || effectivePress) {
            // 0x3CCFE0 ignores PRESS_RVA and requires held + PowerTime > 0.05f before firing 0x3CD180.
            m.sample.state.held = 0.055f;
        } else {
            BrushTools_FillFixedTimer(m.sample.timer, ComputeRealtimeBrushSampleFps(prevTimeMs, nowMs));
        }
    }
}

static bool TryHandleLobbyOrStepBrushGate(int kind, ToolFn tool, U64 world, U64 a2,
                                          BYTE* down, BYTE* press, bool acting, bool menus,
                                          bool sameActiveStroke, U64* outRet)
{
    BYTE* w = (BYTE*)world;
    if (acting && !menus &&
        (SaveSync_IsWaitingLobbyActive() || (NativeMenu_IsHostOnNextLoad() && SaveSync_IsWorldLoaded()))) {
        ClearActiveLocalStroke();
        g_deferredStepPress[kind] = false;
        g_deferredStepClick[kind] = {};
        SaveSync_NotifyWaitingLobbyActionBlocked();
        *outRet = MaskAndInvokeBrushTool(tool, world, a2, down, press, false);
        return true;
    }
    if (!Commands_Capturing()) {
        g_deferredStepPress[kind] = false;
        g_deferredStepClick[kind] = {};
        return false;
    }
    if (!Commands_IsApplying() && !Commands_TakeLocal()) {
        // Simulation step frame: never let local input mutate world state (saplings/terrain) outside lockstep.
        if ((acting || g_deferredStepPress[kind]) && !menus && BrushTools_Ready(kind)) {
            const bool latchedNewPress = (*press != 0);
            if (latchedNewPress) {
                g_deferredStepPress[kind] = true;
                CaptureDeferredStepClick(kind, w);
            }
            *outRet = MaskAndInvokeBrushTool(tool, world, a2, down, press, sameActiveStroke && !*press);
            if (latchedNewPress && g_deferredStepClick[kind].hasSnapshot) {
                float stepTarget = 0.0f;
                g_deferredStepClick[kind].hasTarget =
                    SafeReadPod(w + TARGET_OFFSET, &stepTarget) && isfinite(stepTarget);
                g_deferredStepClick[kind].target = stepTarget;
            }
        } else {
            *outRet = tool(world, a2);
        }
        return true;
    }
    return false;
}

static U64 Run(int kind, U64 world, U64 a2)
{
    ToolFn tool = (ToolFn)(g_exeBase + kRoutines[kind]);
    BYTE* w = (BYTE*)world;
    BYTE* down = g_exeBase + DOWN_RVA;
    BYTE* press = g_exeBase + PRESS_RVA;
    const int mode = kind == 0 ? (int)(unsigned)a2 : 0;
    const bool sameActiveStroke = g_stroke.active && g_stroke.kind == kind && g_stroke.mode == mode;
    const bool menus = w[kMenus[0]] || w[kMenus[1]] || w[kMenus[2]];
    const bool acting = *down || ((kind == TREE_KIND || kind == 1) && *press);

    U64 gatedRet = 0;
    if (TryHandleLobbyOrStepBrushGate(kind, tool, world, a2, down, press, acting, menus, sameActiveStroke, &gatedRet)) {
        return gatedRet;
    }

    const bool deferredPress = !menus && g_deferredStepPress[kind];
    const DeferredStepClick latchedTap = deferredPress ? g_deferredStepClick[kind] : DeferredStepClick{};
    if (!menus) {
        g_deferredStepPress[kind] = false;
        g_deferredStepClick[kind] = {};
    }
    const bool effectiveActing = acting || deferredPress;
    if (!effectiveActing || menus || !Commands_TakeLocal() || !BrushTools_Ready(kind)) {
        if (!effectiveActing) {
            ClearActiveLocalStroke(); // the stroke ends with the button
        }
        return tool(world, a2);
    }
    const BYTE effectivePress = (*press || deferredPress) ? 1 : 0;
    const bool continuingStroke = sameActiveStroke && !effectivePress;
    if (continuingStroke) {
        *(float*)(w + TARGET_OFFSET) = g_stroke.target;
    }
    BrushMsg m;
    bool ok = Sample(kind, world, mode, m, *down, effectivePress, deferredPress ? &latchedTap : nullptr);
    const bool keepLockedTarget = ok && continuingStroke && g_stroke.record == m.record;
    U64 r = MaskAndInvokeBrushTool(tool, world, a2, down, press, keepLockedTarget);
    if (!ok) {
        Logf("republicmp  BRUSH: the selected tool is not a build menu record - nothing is done");
        return r;
    }
    if (!CheckBrushTerritoryAllowed(kind, m.sample.cursor)) {
        ClearActiveLocalStroke();
        return r;
    }
    if (g_stroke.active && (g_stroke.kind != kind || g_stroke.mode != mode || g_stroke.record != m.record)) {
        g_stroke.active = false;
    }
    const bool first = !g_stroke.active;
    if (first || effectivePress) {
        if (*down == 0 && deferredPress && latchedTap.hasSnapshot && latchedTap.hasTarget) {
            g_stroke.target = latchedTap.target;
        } else {
            g_stroke.target = *(float*)(w + TARGET_OFFSET);
        }
    }
    *(float*)(w + TARGET_OFFSET) = g_stroke.target;
    m.sample.target = g_stroke.target;
    const ULONGLONG nowMs = BrushCurrentTimeMs();
    if (BrushShouldThrottle(kind, first, effectivePress, m, nowMs)) {
        return r;
    }
    PrimeSampleTimingAndTrigger(kind, first, effectivePress, g_lastSampleTime, nowMs, m);
    if (first) {
        g_stroke.active = true;
        g_stroke.serial = ++g_serials;
        g_stroke.sequence = 0;
        g_stroke.kind = kind;
        g_stroke.mode = mode;
        g_stroke.record = m.record;
    }
    m.origin = g_origin;
    m.serial = g_stroke.serial;
    m.sequence = g_stroke.sequence++;
    m.kind = kind;
    m.mode = mode;
    g_lastSampleTime = nowMs;
    g_lastSamplePos[0] = m.sample.cursor[0];
    g_lastSamplePos[1] = m.sample.cursor[2];
    Commands_Submit(LS_CMD_BRUSH, &m, sizeof(m));
    return r;
}

U64 BrushTools_Terrain(U64 world, U64 mode) { return Run(0, world, mode); }
U64 BrushTools_DemolishTrees(U64 world, U64 a2) { return Run(1, world, a2); }
U64 BrushTools_Topsoil(U64 world, U64 a2) { return Run(2, world, a2); }
U64 BrushTools_Tree(U64 world, U64 a2) { return Run(3, world, a2); }

// ---------------------------------------------------------------------------
// Every PC, at the boundary
// ---------------------------------------------------------------------------

static StrokeIn& InFor(unsigned origin)
{
    for (StrokeIn& s : g_in)
        if (s.origin == origin) return s;
    for (StrokeIn& s : g_in)
        if (!s.origin) {
            s.origin = origin;
            return s;
        }
    g_in[0] = StrokeIn{ origin, 0, 0, {} };
    return g_in[0];
}

static bool Replay(const BrushMsg& m, U64 record, BrushState& state)
{
    BYTE* w = World();
    BrushSample own;
    ReadSample(w, own);
    unsigned char ownTimer[16];
    memcpy(ownTimer, g_exeBase + TIMER_RVA, sizeof(ownTimer));
    BYTE ownMenus[3] = { w[kMenus[0]], w[kMenus[1]], w[kMenus[2]] };
    U64 ownTool = *(U64*)(w + SELECTED_OFFSET);
    int ownRub = *(int*)(w + 0xB20), ownUsd = *(int*)(w + 0xB24);
    BYTE ownFreeLandscape = w[WORLD_FREE_LANDSCAPE_OFFSET];
    BYTE ownDown = g_exeBase[DOWN_RVA], ownPress = g_exeBase[PRESS_RVA];
    const float margin = ComputeBrushViewScopeMargin(m.kind, m.sample.brush);
    const bool viewScoped = isfinite(m.sample.cursor[0]) && isfinite(m.sample.cursor[2]) &&
                            ViewListScope_Begin(m.sample.cursor[0] - margin, m.sample.cursor[2] - margin,
                                                m.sample.cursor[0] + margin, m.sample.cursor[2] + margin);
    bool ok = true;
    DiagLog_BeginSafeSeh();
    __try {
        for (int i = 0; i < 3; i++) w[kMenus[i]] = 0;
        *(U64*)(w + SELECTED_OFFSET) = record;
        if ((m.sample.pad[0] & BRUSH_PAD_VALID) != 0) {
            *(int*)(w + 0xB20) = (m.sample.pad[0] & BRUSH_PAD_AUTOPAY_RUB) ? 1 : 0;
            *(int*)(w + 0xB24) = (m.sample.pad[0] & BRUSH_PAD_AUTOPAY_USD) ? 1 : 0;
            w[WORLD_FREE_LANDSCAPE_OFFSET] = (m.sample.pad[0] & BRUSH_PAD_FREE_LANDSCAPE) ? 1 : 0;
        }
        WriteSample(w, m.sample, state);
        g_exeBase[DOWN_RVA] = 1;
        g_exeBase[PRESS_RVA] = m.kind == TREE_KIND ? m.sample.press : 0;
        // Suppress GetMouseLeftPressAOff (0x3C98B0 -> modal popup 0x7242F0) symmetrically on all peers.
        g_forced[0] = false;
        g_forced[1] = m.sample.press != 0;
        g_forcedThread = GetCurrentThreadId();
        ((ToolFn)(g_exeBase + kRoutines[m.kind]))((U64)w, (U64)(unsigned)m.mode);
        g_forcedThread = 0;
        ReadState(w, state);
        if (m.kind == 0) {
            // Return borrowed CO excavators/bulldozers to their CO immediately after each
            // boundary replay so veh[0x514] and vehicle positions stay identical on both PCs.
            ReleaseBorrowedExcavatorsRaw(w);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_forcedThread = 0;
        ok = false;
    }
    DiagLog_EndSafeSeh();
    g_exeBase[DOWN_RVA] = ownDown;
    g_exeBase[PRESS_RVA] = ownPress;
    w[WORLD_FREE_LANDSCAPE_OFFSET] = ownFreeLandscape;
    *(int*)(w + 0xB20) = ownRub;
    *(int*)(w + 0xB24) = ownUsd;
    *(U64*)(w + SELECTED_OFFSET) = ownTool;
    for (int i = 0; i < 3; i++) w[kMenus[i]] = ownMenus[i];
    WriteSampleWithoutTimer(w, own, own.state);
    memcpy(g_exeBase + TIMER_RVA, ownTimer, sizeof(ownTimer));
    if (viewScoped) {
        ViewListScope_End();
    }
    return ok;
}

bool BrushTools_ApplyCommand(const void* data, size_t size)
{
    if (size != sizeof(BrushMsg)) return false;
    BrushMsg m;
    memcpy(&m, data, sizeof(m));
    m.name[NAME_BYTES - 1] = 0;
    if (m.kind == KIND_DEMOLISH_GROUND) {
        if (!isfinite(m.sample.cursor[0]) || !isfinite(m.sample.cursor[1]) || !isfinite(m.sample.cursor[2]) ||
            !isfinite(m.sample.brush) || m.sample.brush <= 0.0f || m.sample.brush > 512.0f) {
            return false;
        }
        U64 world = (U64)World();
        const bool canClear = TerrainHook_IsCallableEngineRva(CLEAR_GROUND_OBJECTS_RVA, kClearTreesPrologue);
        const bool canPaint = TerrainHook_IsCallableEngineRva(PAINT_GROUND_RVA, kPaintGroundPrologue);
        if (!canClear && !canPaint) return false;
        bool clearOk = true;
        DiagLog_BeginSafeSeh();
        __try {
            if (canClear) {
                ((ClearTreesFn)(g_exeBase + CLEAR_GROUND_OBJECTS_RVA))(world, m.sample.cursor, m.sample.brush, 0);
                (void)SimPatches_PruneSaplingsInRadius((BYTE*)world, m.sample.cursor, m.sample.brush);
                (void)SimPatches_RefreshFoliageGridTrees((BYTE*)world, m.sample.cursor, m.sample.brush);
            }
            if (canPaint) {
                ((PaintGroundFn)(g_exeBase + PAINT_GROUND_RVA))(world, m.sample.cursor, 2, 0.0f,
                                                                1.85f, 0xFF, 1.0f, 1.0f);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            clearOk = false;
        }
        DiagLog_EndSafeSeh();
        if (clearOk) {
            BuildSync_DrainPendingLevellingQueue();
        }
        return clearOk;
    }
    if (m.kind < 0 || m.kind >= KINDS || !BrushTools_Ready(m.kind)) return false;
    U64 record = 0;
    DiagLog_BeginSafeSeh();
    __try {
        record = RecordAt(m.record, m.name);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        record = 0;
    }
    DiagLog_EndSafeSeh();
    if (!record) {
        Logf("republicmp  BRUSH: %s is not in this PC's build menu - not made", m.name);
        return false;
    }
    // The tool's state: carried at the stroke's first sample, then as the replays left it.
    StrokeIn& in = InFor(m.origin);
    bool sameStroke = m.sequence > 0 && in.serial == m.serial;
    bool chained = sameStroke && in.next == m.sequence;
    BrushState state = (chained || (sameStroke && (in.state.held > 0.0f || m.kind == TREE_KIND)))
                           ? in.state
                           : m.sample.state;
    bool ok = Replay(m, record, state);
    in.serial = m.serial;
    in.next = m.sequence + 1;
    in.state = state;
    if (ok && m.kind == TREE_KIND) {
        BYTE* w = World();
        (void)SimPatches_StartQueuedSaplings((__int64)w);
        (void)SimPatches_RefreshFoliageGridTrees(w, m.sample.cursor, ComputeTreeBrushWorldRadius(m.sample.brush));
    } else if (ok && m.kind == 1) {
        BYTE* w = World();
        (void)SimPatches_PruneSaplingsInRadius(w, m.sample.cursor, 15.0f);
        (void)SimPatches_RefreshFoliageGridTrees(w, m.sample.cursor, 15.0f);
    }
    if (ok) {
        BuildSync_DrainPendingLevellingQueue();
    }
    if (!ok) Logf("republicmp  BRUSH: %s (%s) faulted", kKindText[m.kind], m.name);
    return ok;
}

static bool FindTerrainMenuRecord(const BYTE* world, const char* exactName, int* outIdx, char outName[NAME_BYTES])
{
    if (!world || !exactName || !outIdx || !outName) return false;
    *outIdx = -1;
    outName[0] = '\0';
    bool found = false;
    __try {
        const U64 beg = *(const U64*)(world + MENU_OFFSET);
        const U64 end = *(const U64*)(world + MENU_OFFSET + 8);
        if (beg && end > beg && ((end - beg) % MENU_STRIDE) == 0u) {
            const int n = (int)((end - beg) / MENU_STRIDE);
            const size_t prefixLen = strlen(exactName);
            for (int pass = 0; pass < 2 && !found; ++pass) {
                for (int i = 0; i < n; ++i) {
                    const char* entryName = (const char*)(beg + (size_t)i * MENU_STRIDE);
                    if ((pass == 0 && strcmp(entryName, exactName) == 0) ||
                        (pass == 1 && strncmp(entryName, exactName, prefixLen) == 0)) {
                        *outIdx = i;
                        strncpy_s(outName, NAME_BYTES, entryName, _TRUNCATE);
                        found = true;
                        break;
                    }
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        found = false;
    }
    return found && *outIdx >= 0;
}

bool BrushTools_SubmitSmokeTerrainStroke(int mode, const float pos[3], float radius,
                                         float targetHeight, unsigned char payFlags)
{
    if (!pos || !g_exeBase || mode < 0 || mode > 4 || !BrushTools_Ready(0) || !Commands_Capturing()) return false;
    static const char* const kModeNames[5] = {
        "terrain_raise", "terrain_lower", "terrain_level", "terrain_level2", "terrain_level3"
    };
    const BYTE* world = World();
    int recIdx = -1;
    char recName[NAME_BYTES] = {};
    if (!FindTerrainMenuRecord(world, kModeNames[mode], &recIdx, recName) &&
        !FindTerrainMenuRecord(world, "terrain_level", &recIdx, recName)) {
        return false;
    }

    BrushMsg m = {};
    m.origin = g_origin;
    m.serial = ++g_serials;
    m.sequence = 0;
    m.kind = 0;
    m.mode = mode;
    m.record = recIdx;
    strncpy_s(m.name, recName, _TRUNCATE);
    m.sample.cursor[0] = pos[0];
    m.sample.cursor[1] = pos[1];
    m.sample.cursor[2] = pos[2];
    m.sample.brush = (isfinite(radius) && radius > 0.5f) ? radius : 10.0f;
    m.sample.target = isfinite(targetHeight) ? targetHeight : pos[1];
    BrushTools_FillFixedTimer(m.sample.timer, 30.0f);
    // For paid/free-landscape smoke strokes, press=0 runs the continuous deformation + cost branch immediately;
    // for CO excavator strokes (payFlags == 0), press=1 triggers immediate excavator borrow (0x3C9AB8 -> 0x3C6D20).
    const bool hasAutoPay = (payFlags & (BRUSH_PAD_AUTOPAY_RUB | BRUSH_PAD_AUTOPAY_USD)) != 0u;
    m.sample.press = hasAutoPay ? 0u : 1u;
    m.sample.pressOff = 0u;
    m.sample.pad[0] = (unsigned char)(BRUSH_PAD_VALID | (payFlags & 0x0Eu));

    Commands_Submit(LS_CMD_BRUSH, &m, sizeof(m));
    return true;
}

bool BrushTools_SubmitSmokeTerrainLevel(const float pos[3])
{
    if (!pos) return false;
    return BrushTools_SubmitSmokeTerrainStroke(
        0, pos, 10.0f, pos[1] + 2.5f,
        (unsigned char)(BRUSH_PAD_AUTOPAY_RUB | BRUSH_PAD_FREE_LANDSCAPE));
}

static int ReadCurrentMapBiomeIndex()
{
    if (!g_exeBase) return -1;
    uintptr_t engine = 0;
    if (!SafeReadPod(g_exeBase + 0x9DDC88u, &engine) || !IsPointerLikeX64(engine)) return -1;
    uintptr_t terrain = 0;
    if (!SafeReadPod((const void*)(engine + 0xF78u), &terrain) || !IsPointerLikeX64(terrain)) return -1;
    int biomeIdx = -1;
    if (!SafeReadPod((const void*)(terrain + C3D_TERRAIN_BIOME_INDEX_OFFSET), &biomeIdx)) return -1;
    return (biomeIdx >= 0 && biomeIdx < 8) ? biomeIdx : -1;
}

static bool IsCandidateTreeMenuRecord(const BYTE* rec, int biomeIdx)
{
    if (!rec) return false;
    char nameBuf[NAME_BYTES] = {};
    if (!SafeMemcpyPod(nameBuf, rec, NAME_BYTES - 1)) return false;
    if (!nameBuf[0]) return false;
    const bool isTree = Commands_HasBuildMenuTreeSpeciesForTest(rec) || Commands_IsTreeToolForTest(nameBuf);
    if (!isTree) return false;
    if (biomeIdx >= 0 && biomeIdx < 8) {
        uint8_t allowFlag = 0;
        if (!SafeReadPod(rec + BUILD_MENU_BIOME_FLAGS_OFF + (size_t)biomeIdx, &allowFlag) || allowFlag == 0) {
            return false;
        }
    }
    return true;
}

static bool SelectSmokeTreeRecord(const BYTE* world, const char* preferredToolName, int* outIdx, char outName[NAME_BYTES])
{
    if (!world || !outIdx || !outName) return false;
    *outIdx = -1;
    outName[0] = '\0';
    U64 beg = 0, end = 0;
    if (!SafeReadPod(world + MENU_OFFSET, &beg) || !SafeReadPod(world + MENU_OFFSET + 8, &end) ||
        !beg || end <= beg || ((end - beg) % MENU_STRIDE) != 0u) {
        return false;
    }
    const int count = (int)((end - beg) / MENU_STRIDE);
    if (count <= 0 || count > 16384) return false;
    const int biomeIdx = ReadCurrentMapBiomeIndex();

    for (int relaxBiome = 0; relaxBiome < 2; ++relaxBiome) {
        const int checkBiome = (relaxBiome == 0) ? biomeIdx : -1;
        int fallbackIdx = -1;
        for (int i = 0; i < count; ++i) {
            const BYTE* rec = (const BYTE*)(uintptr_t)(beg + (U64)i * MENU_STRIDE);
            if (!IsCandidateTreeMenuRecord(rec, checkBiome)) continue;
            if (fallbackIdx < 0) fallbackIdx = i;
            if (preferredToolName && preferredToolName[0] != '\0') {
                char entryName[NAME_BYTES] = {};
                if (SafeMemcpyPod(entryName, rec, NAME_BYTES - 1) && strcmp(entryName, preferredToolName) == 0) {
                    *outIdx = i;
                    strncpy_s(outName, NAME_BYTES, entryName, _TRUNCATE);
                    return true;
                }
            } else {
                char entryName[NAME_BYTES] = {};
                if (SafeMemcpyPod(entryName, rec, NAME_BYTES - 1)) {
                    *outIdx = i;
                    strncpy_s(outName, NAME_BYTES, entryName, _TRUNCATE);
                    return true;
                }
            }
        }
        if (fallbackIdx >= 0) {
            const BYTE* rec = (const BYTE*)(uintptr_t)(beg + (U64)fallbackIdx * MENU_STRIDE);
            char entryName[NAME_BYTES] = {};
            if (SafeMemcpyPod(entryName, rec, NAME_BYTES - 1)) {
                *outIdx = fallbackIdx;
                strncpy_s(outName, NAME_BYTES, entryName, _TRUNCATE);
                return true;
            }
        }
    }
    return false;
}

bool BrushTools_SubmitSmokeTreePlant(const float pos[3], float brushSize, const char* preferredToolName)
{
    if (!pos || !g_exeBase || !isfinite(pos[0]) || !isfinite(pos[1]) || !isfinite(pos[2]) ||
        !BrushTools_Ready(TREE_KIND) || !Commands_Capturing()) {
        return false;
    }
    int recIdx = -1;
    char recName[NAME_BYTES] = {};
    if (!SelectSmokeTreeRecord(World(), preferredToolName, &recIdx, recName)) return false;

    float clampedBrush = isfinite(brushSize) ? brushSize : 4.0f;
    if (clampedBrush < 1.0f) clampedBrush = 1.0f;
    if (clampedBrush > 9.0f) clampedBrush = 9.0f;

    BrushMsg m = {};
    m.origin = g_origin;
    m.serial = ++g_serials;
    m.sequence = 0;
    m.kind = TREE_KIND;
    m.mode = 0;
    m.record = recIdx;
    strncpy_s(m.name, recName, _TRUNCATE);
    memcpy(m.sample.cursor, pos, 12);
    m.sample.brush = clampedBrush;
    m.sample.target = pos[1];
    BrushTools_FillFixedTimer(m.sample.timer, 30.0f);
    m.sample.press = 1u;
    m.sample.pad[0] = BRUSH_PAD_VALID;
    Commands_Submit(LS_CMD_BRUSH, &m, sizeof(m));
    return true;
}

bool BrushTools_SubmitSmokeTreeDemolish(const float pos[3], float radius)
{
    if (!pos || !g_exeBase || !isfinite(pos[0]) || !isfinite(pos[1]) || !isfinite(pos[2]) ||
        !Commands_Capturing()) {
        return false;
    }
    const float cleanRadius = (isfinite(radius) && radius > 0.0f && radius <= 512.0f) ? radius : 15.0f;
    int recIdx = -1;
    char recName[NAME_BYTES] = {};
    if (fabsf(cleanRadius - 15.0f) < 0.01f && BrushTools_Ready(1) &&
        FindTerrainMenuRecord(World(), "terrain_demolish_trees", &recIdx, recName)) {
        BrushMsg m = {};
        m.origin = g_origin;
        m.serial = ++g_serials;
        m.sequence = 0;
        m.kind = 1;
        m.mode = 0;
        m.record = recIdx;
        strncpy_s(m.name, recName, _TRUNCATE);
        memcpy(m.sample.cursor, pos, 12);
        m.sample.brush = 15.0f;
        m.sample.target = pos[1];
        BrushTools_FillFixedTimer(m.sample.timer, 30.0f);
        m.sample.pad[0] = BRUSH_PAD_VALID;
        m.sample.state.held = 0.055f;
        Commands_Submit(LS_CMD_BRUSH, &m, sizeof(m));
        return true;
    }

    BrushMsg m = {};
    m.origin = g_origin;
    m.kind = KIND_DEMOLISH_GROUND;
    memcpy(m.sample.cursor, pos, 12);
    m.sample.brush = cleanRadius;
    Commands_Submit(LS_CMD_BRUSH, &m, sizeof(m));
    return true;
}
