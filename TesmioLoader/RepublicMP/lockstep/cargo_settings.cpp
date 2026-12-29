// SPDX-License-Identifier: GPL-3.0-only
// See cargo_settings.h. Follows SoylentGreed's stop settings watch
// (RepublicLAN, read against the disassembly of 1.1.1.9).
#include "cargo_settings.h"
#include "commands.h"
#include "purchase.h"
#include "switch_common.h"
#include "world_refs.h"
#include "../core/diag_log.h"
#include "../core/engine_rva.h"
#include "../core/safe_mem.h"
#include "../session/save_sync.h"
#include "../session/mod_sync.h"
#include "../session/two_states.h"
#include "../ui/lang.h"
#include "../world_sync/vehicles/vehicle_soft_sync.h"
#include <algorithm>
#include <math.h>
#include <string.h>
#include <vector>

extern "C" int TsmPluginInit(const TsmHost* origHost, TsmPluginInfo* info);

#define WINDOWS_RVA 0xA2BA80     // the open windows
#define WINDOW_OBJECT 0x240
#define WINDOW_KIND 0x248
#define WINDOW_PARENT 0x5C8      // a selection window's parent window
#define VEHICLE_WINDOW 1
#define PICKER_WINDOW 0xD
#define DOWN_RVA 0xA9EF50
#define PRESS_RVA 0xA9EF51
#define ENTER_RVA 0xA9ED6C
#define KEYPAD_ENTER_RVA 0xA9EDEC
#define VEHICLES_OFFSET 0x128C8
#define BUILDINGS_OFFSET 0x11BB8
#define LINES_OFFSET 0x128B8
#define VEHICLE_LINE 0x650
#define STOPS_LIST 0x638         // a vehicle's stop records, 0x198 each
#define LINKS_LIST 0xD38         // a building's links (pointers), link +10 its record
#define LINK_TARGET_BLD 0x08
#define LINK_RECORD 0x10
#define RECORD_TAIL_190 0x190
#define RECORD_BYTES 0x198
#define HALF_BYTES 0xC8
#define HALVES 2
#define RESOURCES 0xC350
#define RESOURCE_STRIDE 0x380
#define TYPES 0x128F8
#define TYPE_STRIDE 0xA0C8
#ifndef MAX_OBJECTS
#define MAX_OBJECTS CARGO_SETTINGS_MAX_OBJECTS
#endif           // per kind
#define MAX_WINDOWS 4096
#define MAX_LIST 1000000
#define MAX_RECORDS 256
#define MAX_ELEMENTS 4096
#define DESTROY_RVA CARGO_HALF_DTOR_RVA
#define COPY_RVA 0x21FBF0
#define REFRESH_RVA 0x4BFC10
#define ADD_STATION_RVA 0x2D36D0
#define ADD_STATION_DIST_RVA 0x2D4050
#define MAGIC 0x32534743


enum { KIND_STOP = 0, KIND_LINK = 1 };
static const char* const kObjectText[2] = { "vehicle", "building" };
static const char* const kRecordText[2] = { "stop", "link" };

// A half's lists: the pairs (+8, 0x10 each), the int lists and the definition lists.
#define VECTORS 7
static const unsigned kVecAt[VECTORS] = { 0x08, 0x38, 0x50, 0x68, 0x80, 0x98, 0xB0 };
static const unsigned kVecElem[VECTORS] = { 16, 4, 4, 8, 8, 8, 8 };
// The scalars 204ef0 copies (the rest of +0..+37 is padding).
struct Span {
    unsigned at, bytes;
};
static const Span kScalars[] = { { 0x00, 1 }, { 0x04, 4 }, { 0x20, 9 }, { 0x2C, 8 } };
#define SCALAR_BYTES 22

static const TsmRoutineSig kRoutines[] = {
    { DESTROY_RVA, { 0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9, 0x33, 0xff, 0x48 }, 16 },
    // Verify body past the shared 16-byte MSVC prologue: mov rcx, [rcx+0xB0]; test rcx, rcx; je +0x2C
    { DESTROY_RVA + 0x0Fu, { 0x48, 0x8b, 0x89, 0xb0, 0x00, 0x00, 0x00, 0x48, 0x85, 0xc9, 0x74, 0x2c }, 12 },
    { COPY_RVA, { 0x48, 0x89, 0x4c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x30, 0x48, 0xc7, 0x44, 0x24, 0x20, 0xfe }, 16 },
    { REFRESH_RVA, { 0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x54, 0x24, 0x10, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48 }, 16 },
};
static int g_ready = -1;
static volatile LONG g_cargoBackRefSehLogs = 0;
static volatile LONG g_cargoGuardedAtSehLogs = 0;
static U64 g_lastSubmittedTail190ForTest = 0ULL;
static int g_lastSubmittedKindForTest = -1;

void CargoSettings_Bind(const TsmHost* host)
{
    TsmBind(host);
    InterlockedExchange(&g_cargoBackRefSehLogs, 0);
    InterlockedExchange(&g_cargoGuardedAtSehLogs, 0);
}

static bool Ready()
{
    return Ref_CheckRoutineTable(&g_ready, kRoutines, sizeof(kRoutines) / sizeof(kRoutines[0]), "CARGO");
}

void CargoSettings_ResetReadyForTest(void)
{
    g_ready = -1;
    InterlockedExchange(&g_cargoBackRefSehLogs, 0);
    InterlockedExchange(&g_cargoGuardedAtSehLogs, 0);
    g_lastSubmittedTail190ForTest = 0ULL;
    g_lastSubmittedKindForTest = -1;
}

unsigned long long CargoSettings_GetLastSubmittedTail190ForTest(int* outKind)
{
    if (outKind) *outKind = g_lastSubmittedKindForTest;
    return g_lastSubmittedTail190ForTest;
}

bool CargoSettings_CheckReadyForTest(void)
{
    g_ready = -1;
    return Ready();
}

static BYTE* World() { return g_exeBase + WORLD_RVA; }

static bool ReadQ(U64 at, U64& v) { return at && SafeMemcpyPod(&v, (const void*)at, 8); }

static bool ReadVec(U64 at, unsigned elem, std::vector<BYTE>& out)
{
    U64 v[2] = {};
    out.clear();
    if (!SafeMemcpyPod(v, (const void*)at, 16)) return false;
    if (!v[0] && !v[1]) return true;
    if (!v[0] || v[1] < v[0] || (v[1] - v[0]) % elem || (v[1] - v[0]) / elem > MAX_ELEMENTS) return false;
    out.resize((size_t)(v[1] - v[0]));
    return SafeMemcpyPod(out.data(), (const void*)v[0], out.size());
}

struct Half {
    BYTE scalars[SCALAR_BYTES];
    std::vector<BYTE> vec[VECTORS];
    bool operator==(const Half& o) const
    {
        if (memcmp(scalars, o.scalars, SCALAR_BYTES) != 0) return false;
        for (int i = 0; i < VECTORS; i++)
            if (vec[i] != o.vec[i]) return false;
        return true;
    }
};

static bool ReadHalf(U64 at, Half& h)
{
    if (!at) return false;
    size_t k = 0;
    for (const Span& s : kScalars) {
        if (!SafeMemcpyPod(h.scalars + k, (const void*)(at + s.at), s.bytes)) return false;
        k += s.bytes;
    }
    for (int i = 0; i < VECTORS; i++)
        if (!ReadVec(at + kVecAt[i], kVecElem[i], h.vec[i])) return false;
    return true;
}

// A stop list's records, or a link list's links (0: unreadable or too long).
static unsigned RecordCount(int kind, U64 object)
{
    U64 v[2] = {};
    if (!object || !SafeMemcpyPod(v, (const void*)(object + (kind == KIND_STOP ? STOPS_LIST : LINKS_LIST)), 16) || !v[0] || v[1] < v[0])
        return 0;
    U64 each = kind == KIND_STOP ? RECORD_BYTES : 8;
    if ((v[1] - v[0]) % each) return 0;
    U64 n = (v[1] - v[0]) / each;
    return n <= MAX_RECORDS ? (unsigned)n : 0;
}

static U64 RecordBaseAt(int kind, U64 object, unsigned record, U64* outLink = nullptr)
{
    if (outLink) *outLink = 0;
    U64 begin = 0, at = 0;
    if (record >= RecordCount(kind, object)) return 0;
    if (!ReadQ(object + (kind == KIND_STOP ? STOPS_LIST : LINKS_LIST), begin) || !begin) return 0;
    if (kind == KIND_STOP) return begin + (U64)record * RECORD_BYTES;
    U64 link = 0;
    if (!ReadQ(begin + (U64)record * 8, link) || !link || !ReadQ(link + LINK_RECORD, at) || !at) return 0;
    if (outLink) *outLink = link;
    return at;
}

static U64 HalfAt(int kind, U64 object, unsigned record, unsigned half)
{
    if (half >= HALVES) return 0;
    U64 base = RecordBaseAt(kind, object, record);
    return base ? base + (U64)half * HALF_BYTES : 0;
}

static bool ReadRecordMeta(int kind, U64 object, unsigned record, BYTE& outActive, U64& outTarget, U64& outTail190)
{
    outActive = 1;
    outTarget = 0;
    outTail190 = 0;
    U64 link = 0;
    U64 base = RecordBaseAt(kind, object, record, &link);
    if (!base) return false;
    U64 rawTail = 0;
    if (!SafeMemcpyPod(&rawTail, (const void*)(base + RECORD_TAIL_190), 8)) return false;
    // KIND_STOP uses +0x190 for RECORD_NODE (signal node ptr or g_exeBase+0xA9F770 GoThere marker), never float thresholds.
    if (kind == KIND_LINK) {
        if (!link || !SafeMemcpyPod(&outActive, (const void*)link, 1) || !ReadQ(link + LINK_TARGET_BLD, outTarget))
            return false;
        outTail190 = rawTail;
    }
    return true;
}

static constexpr float kDoDebounceTimerResetSec = 3.0f;

static bool IsDistributionOfficeBuilding(U64 object)
{
    U64 bldType = 0;
    if (!ReadQ(object + BLD_TYPE_OFFSET, bldType) || !bldType) return false;
    int32_t cat = 0;
    return SafeReadPod(reinterpret_cast<const int32_t*>(bldType + BLD_TYPE_CATEGORY_OFFSET), &cat) &&
           cat == BLD_CAT_DISTRIBUTION_OFFICE;
}

struct DoBuildingMetaSnap {
    BYTE rebuildFlag = 0;
    float debounceTimer = 0.0f;
    bool isDistributionOffice = false;
};

static DoBuildingMetaSnap CaptureDoBuildingMeta(U64 object)
{
    DoBuildingMetaSnap snap = {};
    if (!object) return snap;
    (void)SafeReadPod(reinterpret_cast<const BYTE*>(object + BLD_DO_REBUILD_FLAG_OFFSET), &snap.rebuildFlag);
    snap.isDistributionOffice = IsDistributionOfficeBuilding(object);
    if (snap.isDistributionOffice) {
        (void)SafeReadPod(reinterpret_cast<const float*>(object + BLD_DO_DEBOUNCE_TIMER_OFFSET), &snap.debounceTimer);
    }
    return snap;
}

static void RestoreDoBuildingMeta(U64 object, const DoBuildingMetaSnap& snap)
{
    if (!object) return;
    SafeWritePod<BYTE>(reinterpret_cast<void*>(object + BLD_DO_REBUILD_FLAG_OFFSET), snap.rebuildFlag);
    if (snap.isDistributionOffice) {
        SafeWritePod<float>(reinterpret_cast<void*>(object + BLD_DO_DEBOUNCE_TIMER_OFFSET), snap.debounceTimer);
    }
}

static void WriteRecordMeta(int kind, U64 object, unsigned record, BYTE active, U64 tail190)
{
    if (kind != KIND_LINK) return;
    U64 link = 0;
    U64 base = RecordBaseAt(kind, object, record, &link);
    if (!base) return;
    SafeWritePod<U64>((void*)(base + RECORD_TAIL_190), tail190);
    if (link) {
        SafeWritePod<BYTE>((void*)link, active);
        SafeWritePod<BYTE>((void*)(object + BLD_DO_REBUILD_FLAG_OFFSET), 1u);
        if (IsDistributionOfficeBuilding(object)) {
            SafeWritePod<float>((void*)(object + BLD_DO_DEBOUNCE_TIMER_OFFSET), kDoDebounceTimerResetSec);
        }
    }
}


static bool Natives(U64 at, const BYTE* standIn, int kind, unsigned rec, unsigned half)
{
    bool ok = false;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        ((void (*)(U64, U64))(g_exeBase + DESTROY_RVA))(at, 0);
        ((U64(*)(U64, U64))(g_exeBase + COPY_RVA))(at, (U64)standIn);
        ok = true;
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[CARGO] seh_fault op=replace kind=%d rec=%u half=%u SEH fault 0x%08lX",
                       kind, rec, half, (unsigned long)faultCode);
    }
    return ok;
}

// The live half takes these scalars and lists: the game's destroy, then its copy from a
// stand-in (the live half's bytes with the scalars and the lists in mod memory).
static bool Replace(U64 at, const Half& h, int kind, unsigned rec, unsigned half)
{
    BYTE standIn[HALF_BYTES];
    if (!SafeMemcpyPod(standIn, (const void*)at, HALF_BYTES)) return false;
    size_t k = 0;
    for (const Span& s : kScalars) {
        memcpy(standIn + s.at, h.scalars + k, s.bytes);
        k += s.bytes;
    }
    for (int i = 0; i < VECTORS; i++)
        Ref_SetStandInVector(standIn + kVecAt[i], h.vec[i].empty() ? nullptr : h.vec[i].data(), h.vec[i].size());
    return Natives(at, standIn, kind, rec, half);
}

static bool GuardedRef(int kind, U64 object, RouteRef& r)
{
    return SwitchCommon_GuardedRef(kind == KIND_STOP, object, r);
}

static U64 GuardedAt(int kind, const RouteRef& r)
{
    U64 ptr = 0;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        ptr = kind == KIND_STOP ? Ref_VehicleAt(r) : Ref_BuildingAt(r);
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        ptr = 0;
    }
    DiagLog_EndSafeSeh();
    if (faultCode && InterlockedIncrement(&g_cargoGuardedAtSehLogs) <= 16) {
        DiagLog_Printf("WARN", "[CARGO] seh_fault op=guarded_at kind=%d rec=0 half=0 SEH fault 0x%08lX",
                       kind, (unsigned long)faultCode);
    }
    return ptr;
}

struct Writer {
    std::vector<BYTE> b;
    void raw(const void* p, size_t n) { b.insert(b.end(), (const BYTE*)p, (const BYTE*)p + n); }
    void u8(BYTE v) { raw(&v, 1); }
    void u16(unsigned short v) { raw(&v, 2); }
    void u32(unsigned v) { raw(&v, 4); }
    void u64(U64 v) { raw(&v, 8); }
};

struct Reader {
    const BYTE* p;
    size_t n, at;
    bool ok;
    bool raw(void* o, size_t k)
    {
        if (!ok || k > n - at) { ok = false; return false; }
        memcpy(o, p + at, k);
        at += k;
        return true;
    }
    BYTE u8() { BYTE v = 0; raw(&v, 1); return v; }
    unsigned short u16() { unsigned short v = 0; raw(&v, 2); return v; }
    unsigned u32() { unsigned v = 0; raw(&v, 4); return v; }
    U64 u64() { U64 v = 0; raw(&v, 8); return v; }
    unsigned count(unsigned max) { unsigned c = u32(); if (c > max) ok = false; return ok ? c : 0; }
};

// The message: magic, kind, half, record, the list's length, the object, targetRef, linkActive,
// recTail190, the scalars, then each list (pairs and definition lists with their definitions by table index).
static const char* Encode(int kind, const RouteRef& ref, const RouteRef& targetRef, BYTE linkActive, U64 recTail190,
                          unsigned records, unsigned record, unsigned half, const Half& h, Writer& w)
{
    w.u32(MAGIC);
    w.u8((BYTE)kind);
    w.u8((BYTE)half);
    w.u16((unsigned short)record);
    w.u32(records);
    w.raw(&ref, sizeof(ref));
    w.raw(&targetRef, sizeof(targetRef));
    w.u8(linkActive);
    w.u64(recTail190);
    w.raw(h.scalars, SCALAR_BYTES);
    for (int i = 0; i < VECTORS; i++) {
        const std::vector<BYTE>& v = h.vec[i];
        w.u32((unsigned)(v.size() / kVecElem[i]));
        if (kVecElem[i] == 4) {
            w.raw(v.data(), v.size());
            continue;
        }
        for (size_t k = 0; k < v.size(); k += kVecElem[i]) {
            U64 defPtr = *(const U64*)&v[k];
            BYTE defEnc[136];
            size_t defLen = 0;
            if (!Ref_EncodeDefPtrBytes(defPtr, defEnc, sizeof(defEnc), defLen))
                return "a resource or vehicle type is unknown";
            if ((defEnc[0] == 2u || defEnc[0] == 5u) && !Purchase_CheckVehicleDlcAllowed((const void*)defPtr))
                return "a vehicle type is from an unshared DLC";
            if ((defEnc[0] == 2u || defEnc[0] == 5u) && !Purchase_CheckVehicleModAllowed((const void*)defPtr))
                return "a vehicle type is from an unallowed Workshop mod";
            w.raw(defEnc, defLen);
            if (kVecElem[i] == 16) w.u64(*(const U64*)&v[k + 8]);
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// The clicking PC
// ---------------------------------------------------------------------------

struct Watched {
    int kind;
    U64 object;
    unsigned records;
    std::vector<Half> halves;
    std::vector<BYTE> linkActive;
    std::vector<U64> linkTarget;
    std::vector<U64> recTail190;
    DoBuildingMetaSnap doMeta;
};
static std::vector<Watched> g_watched;
static bool g_taken = false;
static unsigned long long g_epoch = 0;

static bool Clicked()
{
    float wheel = 0.0f;
    SafeReadPod((const float*)(g_exeBase + MOUSE_WHEEL_DELTA_RVA), &wheel);
    return g_exeBase[DOWN_RVA] || g_exeBase[PRESS_RVA] || g_exeBase[ENTER_RVA] || g_exeBase[KEYPAD_ENTER_RVA] ||
           (isfinite(wheel) && wheel != 0.0f);
}

static bool SortedList(U64 at, std::vector<U64>& out)
{
    U64 v[2] = {};
    out.clear();
    if (!SafeMemcpyPod(v, (const void*)at, 16) || !v[0] || v[1] < v[0] || (v[1] - v[0]) % 8 || (v[1] - v[0]) / 8 > MAX_LIST) return false;
    out.resize((size_t)((v[1] - v[0]) / 8));
    if (!out.empty() && !SafeMemcpyPod(out.data(), (const void*)v[0], out.size() * 8)) return false;
    std::sort(out.begin(), out.end());
    return true;
}

static bool SnapshotWatchedObject(int kind, U64 object, Watched& s)
{
    unsigned records = RecordCount(kind, object);
    if (!records) return false;
    s.kind = kind;
    s.object = object;
    s.records = records;
    s.halves.resize((size_t)records * HALVES);
    s.linkActive.assign(records, 1);
    s.linkTarget.assign(records, 0);
    s.recTail190.assign(records, 0);
    s.doMeta = (kind == KIND_LINK) ? CaptureDoBuildingMeta(object) : DoBuildingMetaSnap{};
    for (unsigned r = 0; r < records; r++) {
        if (!ReadRecordMeta(kind, object, r, s.linkActive[r], s.linkTarget[r], s.recTail190[r])) return false;
        if (!ReadHalf(HalfAt(kind, object, r, 0), s.halves[(size_t)r * HALVES + 0])) return false;
        if (!ReadHalf(HalfAt(kind, object, r, 1), s.halves[(size_t)r * HALVES + 1])) return false;
    }
    return true;
}

// The vehicles of open vehicle windows and the buildings of any open window (a
// selection window counts as its parent), at most MAX_OBJECTS of each.
static void Shown(std::vector<Watched>& out)
{
    U64 w[2] = {};
    if (!SafeMemcpyPod(w, g_exeBase + WINDOWS_RVA, 16) || !w[0] || w[1] < w[0] || (w[1] - w[0]) / 8 > MAX_WINDOWS) return;
    std::vector<U64> windows((size_t)((w[1] - w[0]) / 8));
    if (windows.empty() || !SafeMemcpyPod(windows.data(), (const void*)w[0], windows.size() * 8)) return;
    std::vector<U64> vehicles, buildings;
    SortedList((U64)World() + VEHICLES_OFFSET, vehicles);
    SortedList((U64)World() + BUILDINGS_OFFSET, buildings);
    int taken[2] = {};
    for (U64 win : windows) {
        U64 objects[2] = {}, parent = 0;
        unsigned kinds[2] = {};
        if (!win || !SafeMemcpyPod(&kinds[0], (const void*)(win + WINDOW_KIND), 4) || !ReadQ(win + WINDOW_OBJECT, objects[0])) continue;
        if ((kinds[0] == PICKER_WINDOW || kinds[0] == 0xC) && ReadQ(win + WINDOW_PARENT, parent) && parent) {
            SafeMemcpyPod(&kinds[1], (const void*)(parent + WINDOW_KIND), 4);
            ReadQ(parent + WINDOW_OBJECT, objects[1]);
        }
        for (int i = 0; i < 2; i++) {
            U64 object = objects[i];
            int kind = -1;
            if (!object) continue;
            if (kinds[i] == VEHICLE_WINDOW && std::binary_search(vehicles.begin(), vehicles.end(), object)) kind = KIND_STOP;
            else if (std::binary_search(buildings.begin(), buildings.end(), object)) kind = KIND_LINK;
            if (kind < 0 || taken[kind] >= MAX_OBJECTS) continue;
            bool listed = false;
            for (const Watched& s : out) listed |= s.object == object;
            if (listed) continue;
            Watched s;
            if (!SnapshotWatchedObject(kind, object, s)) continue;
            out.push_back(std::move(s));
            taken[kind]++;
        }
    }
}

void CargoSettings_Before(bool simBusy)
{
    g_taken = false;
    g_watched.clear();
    if (simBusy || !Commands_TakeUi() || !Clicked() || !Ready()) return;
    Shown(g_watched);
    g_epoch = Commands_ApplyEpoch();
    g_taken = !g_watched.empty();
}

static void RestoreLocalWatchedMeta(const Watched& s, unsigned record)
{
    if (s.kind != KIND_LINK || record >= s.records) return;
    U64 link = 0;
    U64 base = RecordBaseAt(s.kind, s.object, record, &link);
    if (!base) return;
    SafeWritePod<U64>((void*)(base + RECORD_TAIL_190), s.recTail190[record]);
    if (link) {
        SafeWritePod<BYTE>((void*)link, s.linkActive[record]);
    }
    RestoreDoBuildingMeta(s.object, s.doMeta);
}

static void Take(const Watched& s, unsigned record, unsigned half, U64 at, const Half& now, BYTE nowActive, U64 nowTail190)
{
    RouteRef ref = kNoRef, targetRef = kNoRef;
    if (s.kind == KIND_LINK && record < s.linkTarget.size() && s.linkTarget[record])
        GuardedRef(KIND_LINK, s.linkTarget[record], targetRef);
    Writer w;
    const char* why = !GuardedRef(s.kind, s.object, ref) ? "it is not in the world's list"
                                                         : Encode(s.kind, ref, targetRef, nowActive, nowTail190, s.records, record, half, now, w);
    // Put back at once: the command makes the change on every PC.
    RestoreLocalWatchedMeta(s, record);
    bool back = Replace(at, s.halves[(size_t)record * HALVES + half], s.kind, record, half);
    bool allowed = s.kind == KIND_STOP ? TwoStates_CheckVehicleControlAllowed((const BYTE*)s.object, Tr("настройка груза чужого транспорта", "configuring foreign vehicle cargo"))
                                       : TwoStates_CheckBuildingControlAllowed((const BYTE*)s.object, Tr("настройка груза чужого здания", "configuring foreign building cargo"));
    if (!allowed) return;
    if (why || !back) {
        const int kindIdx = (s.kind == KIND_LINK) ? 1 : 0;
        Logf("republicmp  CARGO: %s %u (%s) of a %s not shared - %s (%s)", kRecordText[kindIdx], record, half ? "unloading" : "loading",
             kObjectText[kindIdx], why ? why : "it could not be put back", back ? "nothing is done" : "it stays on this PC");
        return;
    }
    g_lastSubmittedKindForTest = s.kind;
    g_lastSubmittedTail190ForTest = nowTail190;
    Commands_Submit(LS_CMD_CARGO_SETTINGS, w.b.data(), w.b.size());
}

void CargoSettings_After(bool simBusy)
{
    if (!g_taken) return;
    g_taken = false;
    if (!simBusy && Commands_TakeUi() && Commands_ApplyEpoch() == g_epoch) {
        for (const Watched& s : g_watched) {
            if (RecordCount(s.kind, s.object) != s.records) continue; // a record added or removed: not compared
            for (unsigned r = 0; r < s.records; r++) {
                BYTE nowActive = s.linkActive[r];
                U64 nowTarget = s.linkTarget[r], nowTail190 = s.recTail190[r];
                ReadRecordMeta(s.kind, s.object, r, nowActive, nowTarget, nowTail190);
                bool metaChanged = (nowActive != s.linkActive[r]) || (nowTail190 != s.recTail190[r]);
                for (unsigned half = 0; half < HALVES; half++) {
                    unsigned k = r * HALVES + half;
                    U64 at = HalfAt(s.kind, s.object, r, half);
                    Half now;
                    if (!ReadHalf(at, now)) continue;
                    if (now == s.halves[k] && !(half == 0 && metaChanged)) continue;
                    Take(s, r, half, at, now, nowActive, nowTail190);
                }
            }
        }
    }
    g_watched.clear();
}

// ---------------------------------------------------------------------------
// Every PC, at the boundary
// ---------------------------------------------------------------------------

static const char* Decode(Reader& in, Half& h)
{
    in.raw(h.scalars, SCALAR_BYTES);
    for (int i = 0; i < VECTORS && in.ok; i++) {
        unsigned n = in.count(MAX_ELEMENTS);
        std::vector<BYTE>& v = h.vec[i];
        v.assign((size_t)n * kVecElem[i], 0);
        if (kVecElem[i] == 4) {
            in.raw(v.data(), v.size());
            continue;
        }
        for (unsigned k = 0; k < n && in.ok; k++) {
            U64 p = 0;
            if (!Ref_DecodeDefPtrBytes(in.p, in.n, in.at, p)) {
                in.ok = false;
                return "a resource or vehicle type is not here";
            }
            memcpy(&v[(size_t)k * kVecElem[i]], &p, 8);
            if (kVecElem[i] == 16) {
                U64 value = in.u64();
                memcpy(&v[(size_t)k * 16 + 8], &value, 8);
            }
        }
    }
    return in.ok && in.at == in.n ? nullptr : "unknown layout";
}

static bool Refresh(U64 vehicle, unsigned rec, unsigned half)
{
    bool ok = false;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        U64 line = *(U64*)(vehicle + VEHICLE_LINE), lines = *(U64*)(World() + LINES_OFFSET);
        if (line && lines) ((void (*)(U64, U64))(g_exeBase + REFRESH_RVA))(lines, vehicle);
        ok = true;
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[CARGO] seh_fault op=refresh kind=%d rec=%u half=%u SEH fault 0x%08lX",
                       KIND_STOP, rec, half, (unsigned long)faultCode);
    }
    return ok;
}

static void EnsurePartnerBackRef(U64 object, U64 targetBld)
{
    if (!object || !targetBld || g_exeBase[RVA_VEC_PTR_PUSH_BACK] == 0) return;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        U64 bldType = *(U64*)(object + 0x318);
        int subType = bldType ? *(int*)(bldType + 0x368) : 0;
        U64 vecAddr = targetBld + (subType == 0x2D ? 0xD78u : 0xD90u);
        U64 b = *(U64*)vecAddr, e = *(U64*)(vecAddr + 8);
        bool found = false;
        for (U64 p = b; p && p + 8 <= e; p += 8) {
            if (*(U64*)p == object) {
                found = true;
                break;
            }
        }
        if (!found) {
            ((void (*)(U64, const U64*))(g_exeBase + RVA_VEC_PTR_PUSH_BACK))(vecAddr, &object);
        }
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
    if (faultCode && InterlockedIncrement(&g_cargoBackRefSehLogs) <= 16) {
        DiagLog_Printf("WARN", "[CARGO] seh_fault op=back_ref kind=%d rec=0 half=0 SEH fault 0x%08lX",
                       KIND_LINK, (unsigned long)faultCode);
    }
}

static bool CreateBuildingLinkInner(U64 object, U64 targetBld, BYTE linkActive, U64 recTail190,
                                    unsigned& outRecord, bool& outOom, bool& outFreedLink)
{
    typedef U64 (*OpNewFn)(U64);
    typedef U64 (*RecCtorFn)(U64);
    typedef void (*VecLinkPushFn)(U64, const U64*);
    typedef void (*DeallocFn)(U64, U64, U64);
    OpNewFn opNew = (OpNewFn)(g_exeBase + RVA_OPERATOR_NEW);
    RecCtorFn recCtor = (RecCtorFn)(g_exeBase + RVA_CARGO_RECORD_CTOR);
    VecLinkPushFn vecPush = (VecLinkPushFn)(g_exeBase + RVA_VEC_LINK_PUSH_BACK);
    U64 link = opNew(0x18);
    if (!link) {
        outOom = true;
        outFreedLink = false;
        return false;
    }
    U64 rec = opNew(RECORD_BYTES);
    if (!rec) {
        outOom = true;
        outFreedLink = false;
        if (g_exeBase[RVA_STD_DEALLOCATE] != 0) {
            ((DeallocFn)(g_exeBase + RVA_STD_DEALLOCATE))(link, 1, 0x18);
            outFreedLink = true;
        }
        return false;
    }
    // Match native AddStation (0x2D3E0E): zero full structs before CargoRecCtor (0x169D80)
    // so scalars and padding outside the vector headers are never left uninitialized.
    memset((void*)link, 0, 0x18);
    memset((void*)rec, 0, RECORD_BYTES);
    recCtor(rec);
    *(BYTE*)(link + 0x00) = linkActive;
    *(U64*)(link + LINK_TARGET_BLD) = targetBld;
    *(U64*)(link + LINK_RECORD) = rec;
    *(U64*)(rec + RECORD_TAIL_190) = recTail190;
    vecPush(object + LINKS_LIST, &link);
    EnsurePartnerBackRef(object, targetBld);
    *(BYTE*)(object + BLD_DO_REBUILD_FLAG_OFFSET) = 1u;
    if (IsDistributionOfficeBuilding(object)) {
        *(float*)(object + BLD_DO_DEBOUNCE_TIMER_OFFSET) = kDoDebounceTimerResetSec;
    }
    unsigned n = RecordCount(KIND_LINK, object);
    if (!n) return false;
    outRecord = n - 1;
    return true;
}

static bool CreateBuildingLinkNative(U64 object, U64 targetBld, BYTE linkActive, U64 recTail190,
                                     unsigned requestedRecord, unsigned half, unsigned& outRecord)
{
    if (!object || !targetBld) return false;
    if (g_exeBase[RVA_OPERATOR_NEW] == 0 || g_exeBase[RVA_CARGO_RECORD_CTOR] == 0 || g_exeBase[RVA_VEC_LINK_PUSH_BACK] == 0)
        return false;
    bool ok = false;
    bool oom = false;
    bool freedLink = false;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        ok = CreateBuildingLinkInner(object, targetBld, linkActive, recTail190, outRecord, oom, freedLink);
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[CARGO] seh_fault op=create_link kind=%d rec=%u half=%u SEH fault 0x%08lX",
                       KIND_LINK, requestedRecord, half, (unsigned long)faultCode);
    } else if (oom) {
        DiagLog_Printf("WARN", "[CARGO] link_oom src=%llX dst=%llX freedLink=%d",
                       (unsigned long long)object, (unsigned long long)targetBld, freedLink ? 1 : 0);
    }
    return ok;
}

static bool ResolveOrCreateBuildingLink(U64 object, U64 targetBld, BYTE linkActive, U64 recTail190,
                                        unsigned requestedRecord, unsigned half, unsigned& outRecord, bool& outCreated)
{
    outCreated = false;
    unsigned n = RecordCount(KIND_LINK, object);
    if (targetBld != 0) {
        U64 begin = 0;
        if (ReadQ(object + LINKS_LIST, begin) && begin) {
            for (unsigned i = 0; i < n; i++) {
                U64 link = 0, t = 0;
                if (ReadQ(begin + (U64)i * 8, link) && link && ReadQ(link + LINK_TARGET_BLD, t) && t == targetBld) {
                    outRecord = i;
                    return true;
                }
            }
        }
        if (CreateBuildingLinkNative(object, targetBld, linkActive, recTail190, requestedRecord, half, outRecord)) {
            outCreated = true;
            return true;
        }
    }
    if (requestedRecord < n) {
        outRecord = requestedRecord;
        return true;
    }
    return false;
}

bool CargoSettings_ApplyCommand(const void* data, size_t size)
{
    Reader in = { (const BYTE*)data, size, 0, true };
    RouteRef ref = kNoRef, targetRef = kNoRef;
    if (in.u32() != MAGIC) return false;
    int kind = in.u8();
    unsigned half = in.u8(), record = in.u16(), records = in.u32();
    in.raw(&ref, sizeof(ref));
    in.raw(&targetRef, sizeof(targetRef));
    BYTE linkActive = in.u8();
    U64 recTail190 = in.u64();
    if (!in.ok || kind < 0 || kind > KIND_LINK || half >= HALVES) return false;
    const char* why = nullptr;
    Half h;
    U64 object = GuardedAt(kind, ref), at = 0;
    U64 targetBld = (kind == KIND_LINK && targetRef.place >= 0) ? GuardedAt(KIND_LINK, targetRef) : 0;
    unsigned resolvedRecord = record;
    bool createdLink = false;
    if (!Ready()) why = "a game routine differs";
    else if (!object) why = kind == KIND_STOP ? "the vehicle is gone" : "the building is gone";
    else if (kind == KIND_STOP && RecordCount(kind, object) != records) why = "its records differ here";
    else if ((why = Decode(in, h)) != nullptr) {
        // Decode failed: never create a building link, write metadata, or refresh the line.
    }
    else if (kind == KIND_LINK && !ResolveOrCreateBuildingLink(object, targetBld, linkActive, recTail190,
                                                               record, half, resolvedRecord, createdLink))
        why = "its records differ here";
    else if (!(at = HalfAt(kind, object, resolvedRecord, half))) why = "the record cannot be read";
    else if (!Replace(at, h, kind, resolvedRecord, half)) why = "the game's half copy faulted";
    else {
        WriteRecordMeta(kind, object, resolvedRecord, linkActive, recTail190);
        if (createdLink) {
            DiagLog_Printf("INFO", "[CARGO] link_created src=#%d dst=#%d rec=%u active=%u",
                           ref.place, targetRef.place, resolvedRecord, (unsigned)linkActive);
        }
        if (kind == KIND_STOP && !Refresh(object, resolvedRecord, half)) why = "the line refresh faulted";
    }
    const int kindIdx = (kind == KIND_LINK) ? 1 : 0;
    Logf("republicmp  CARGO: %s %u (%s) of %s #%d: %s", kRecordText[kindIdx], resolvedRecord, half ? "unloading" : "loading",
         kObjectText[kindIdx], ref.place, why ? why : "made");
    if (why == nullptr) {
        VehicleSoftSync_RequestImmediateSweep();
    }
    return why == nullptr;
}

static void RevertLocalAddedLink(U64 world, U64 bld, U64 targetBld, unsigned linkIdx)
{
    if (!bld || g_exeBase[RVA_REMOVE_LINK_BY_INDEX] == 0) return;
    DWORD faultCode = 0;
    DiagLog_BeginSafeSeh();
    __try {
        if (targetBld && g_exeBase[RVA_REMOVE_PARTNER_LINK] != 0) {
            ((void (*)(U64, U64, U64))(g_exeBase + RVA_REMOVE_PARTNER_LINK))(world, bld, targetBld);
        }
        ((void (*)(U64, U64, int))(g_exeBase + RVA_REMOVE_LINK_BY_INDEX))(world, bld, (int)linkIdx);
    } __except (faultCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
    if (faultCode) {
        DiagLog_Printf("WARN", "[CARGO] seh_fault op=revert_link kind=%d rec=%u half=0 SEH fault 0x%08lX",
                       KIND_LINK, linkIdx, (unsigned long)faultCode);
    }
}

static U64 RunAddStationTool(U64 world, unsigned nativeRva)
{
    U64 bld = 0;
    ReadQ(world + 0xD338, bld);
    const DoBuildingMetaSnap beforeDoMeta = CaptureDoBuildingMeta(bld);
    unsigned beforeCount = RecordCount(KIND_LINK, bld);
    U64 res = ((U64(*)(U64))(g_exeBase + nativeRva))(world);
    unsigned afterCount = RecordCount(KIND_LINK, bld);
    if (!Commands_Capturing() || !bld || afterCount <= beforeCount) return res;

    unsigned newIdx = beforeCount;
    BYTE active = 1;
    U64 targetBld = 0, tail190 = 0;
    Half h0, h1;
    bool readOk = ReadRecordMeta(KIND_LINK, bld, newIdx, active, targetBld, tail190) &&
                  ReadHalf(HalfAt(KIND_LINK, bld, newIdx, 0), h0) &&
                  ReadHalf(HalfAt(KIND_LINK, bld, newIdx, 1), h1);
    RevertLocalAddedLink(world, bld, targetBld, newIdx);
    RestoreDoBuildingMeta(bld, beforeDoMeta);
    if (!readOk || !targetBld) return res;
    if (!TwoStates_CheckBuildingControlAllowed((const BYTE*)bld, Tr("настройка чужого здания", "configuring foreign building")))
        return res;

    RouteRef ref = kNoRef, targetRef = kNoRef;
    if (!GuardedRef(KIND_LINK, bld, ref) || !GuardedRef(KIND_LINK, targetBld, targetRef)) return res;
    const Half* halves[2] = { &h0, &h1 };
    for (unsigned half = 0; half < HALVES; half++) {
        Writer w;
        if (!Encode(KIND_LINK, ref, targetRef, active, tail190, afterCount, newIdx, half, *halves[half], w))
            Commands_Submit(LS_CMD_CARGO_SETTINGS, w.b.data(), w.b.size());
    }
    return res;
}

unsigned __int64 CargoSettings_AddStationTool(unsigned __int64 world)
{
    return RunAddStationTool(world, ADD_STATION_RVA);
}

unsigned __int64 CargoSettings_AddStationDistTool(unsigned __int64 world)
{
    return RunAddStationTool(world, ADD_STATION_DIST_RVA);
}

const char* CargoSettings_EncodeSingleDefForTest(unsigned __int64 defPtr)
{
    Half h = {};
    h.vec[0].resize(16, 0);
    memcpy(h.vec[0].data(), &defPtr, sizeof(defPtr));
    Writer w;
    return Encode(KIND_LINK, kNoRef, kNoRef, 1, 0, 1, 0, 0, h, w);
}

static void PopulateSmokeCargoHalf(Half& h, bool enableLoad, bool withResource)
{
    memset(h.scalars, 0, sizeof(h.scalars));
    h.scalars[0] = enableLoad ? 1u : 0u;
    const float pct = enableLoad ? 0.45f : 0.0f;
    memcpy(h.scalars + 1, &pct, 4);
    // Reproduce InitStopDefaults (+0x20..+0x28 = 0x01) and non-zero +0x30 scalar (offset 18 in kScalars).
    memset(h.scalars + 5, 1, 9);
    const unsigned scalar30 = enableLoad ? 0x0000002Au : 0u;
    memcpy(h.scalars + 18, &scalar30, 4);
    if (!withResource || !g_exeBase) return;
    U64 resBeg = 0, resEnd = 0;
    if (ReadQ((U64)(World() + RESOURCES), resBeg) && ReadQ((U64)(World() + RESOURCES + 8), resEnd) &&
        resBeg && resEnd >= resBeg + RESOURCE_STRIDE) {
        h.vec[0].resize(16, 0);
        memcpy(h.vec[0].data(), &resBeg, 8);
        const float amt = 50.0f;
        memcpy(h.vec[0].data() + 8, &amt, 4);
    }
}

bool CargoSettings_SubmitSmokeBuildingLink(unsigned long long srcBld, unsigned long long targetBld,
                                           bool enableLoad, bool withResource, bool linkActive)
{
    if (!g_exeBase || !srcBld || !targetBld || !Commands_Capturing() || !Ready()) return false;
    RouteRef ref = kNoRef, targetRef = kNoRef;
    if (!GuardedRef(KIND_LINK, srcBld, ref) || !GuardedRef(KIND_LINK, targetBld, targetRef)) return false;
    Half h = {};
    PopulateSmokeCargoHalf(h, enableLoad, withResource);
    const unsigned curCount = RecordCount(KIND_LINK, srcBld);
    const U64 tail190 = enableLoad ? 0x3F0000003E800000ULL : 0ULL;
    Writer w;
    if (Encode(KIND_LINK, ref, targetRef, linkActive ? 1u : 0u, tail190,
               curCount + 1u, curCount, 0u, h, w) != nullptr) {
        return false;
    }
    g_lastSubmittedKindForTest = KIND_LINK;
    g_lastSubmittedTail190ForTest = tail190;
    Commands_Submit(LS_CMD_CARGO_SETTINGS, w.b.data(), w.b.size());
    return true;
}

bool CargoSettings_SubmitSmokeVehicleStop(unsigned long long veh, unsigned recordIdx,
                                          bool enableLoad, bool withResource)
{
    if (!g_exeBase || !veh || !Commands_Capturing() || !Ready()) return false;
    const unsigned recCount = RecordCount(KIND_STOP, veh);
    if (recordIdx >= recCount) return false;
    RouteRef ref = kNoRef;
    if (!GuardedRef(KIND_STOP, veh, ref)) return false;
    Half h = {};
    PopulateSmokeCargoHalf(h, enableLoad, withResource);
    Writer w;
    if (Encode(KIND_STOP, ref, kNoRef, 1u, 0ULL, recCount, recordIdx, 0u, h, w) != nullptr) {
        return false;
    }
    g_lastSubmittedKindForTest = KIND_STOP;
    g_lastSubmittedTail190ForTest = 0ULL;
    Commands_Submit(LS_CMD_CARGO_SETTINGS, w.b.data(), w.b.size());
    return true;
}

bool CargoSettings_ReadSmokeHalfState(int kind, unsigned long long obj, unsigned long long targetBld,
                                      unsigned recordIdx, unsigned char* outFlag, unsigned* outVec0Count)
{
    if (!obj) return false;
    unsigned idx = recordIdx;
    if (kind == KIND_LINK && targetBld != 0) {
        const unsigned n = RecordCount(KIND_LINK, obj);
        U64 begin = 0;
        if (!ReadQ(obj + LINKS_LIST, begin) || !begin) return false;
        bool found = false;
        for (unsigned i = 0; i < n; ++i) {
            U64 link = 0, t = 0;
            if (ReadQ(begin + (U64)i * 8u, link) && link && ReadQ(link + LINK_TARGET_BLD, t) && t == targetBld) {
                idx = i;
                found = true;
                break;
            }
        }
        if (!found) return false;
    }
    const U64 at = HalfAt(kind, obj, idx, 0u);
    Half h = {};
    if (!at || !ReadHalf(at, h)) return false;
    if (outFlag) *outFlag = h.scalars[0];
    if (outVec0Count) *outVec0Count = static_cast<unsigned>(h.vec[0].size() / 16u);
    return true;
}

namespace {

void NoopDoCargoTestLog(const char*, ...) {}

int MockDoCargoReadablePtr(const void* p, size_t n)
{
    if (!p || n == 0) return 0;
    MEMORY_BASIC_INFORMATION mbi = {};
    if (!VirtualQuery(p, &mbi, sizeof(mbi))) return 0;
    if (mbi.State != MEM_COMMIT) return 0;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return 0;
    const uintptr_t endRegion = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return (reinterpret_cast<uintptr_t>(p) + n <= endRegion) ? 1 : 0;
}

long MockDoCargoFaultFilter(const char*, void*)
{
    return EXCEPTION_EXECUTE_HANDLER;
}

void** MockDoCargoFindIat(void*, const char*, const char*) { return nullptr; }
int MockDoCargoPatchIat(void*, const char*, const char*, void*, void**, const char*) { return 0; }
int MockDoCargoInlineHook(void*, void*, void**, const unsigned char*, size_t, const char*) { return 0; }
unsigned char* MockDoCargoAllocNear(unsigned char*, size_t) { return nullptr; }
const void* MockDoCargoConsume(const char*, unsigned) { return nullptr; }

bool EnsureColdDoTestHarnessBound()
{
    static constexpr size_t kColdExeBytes = 0x1000000u;
    static BYTE* s_coldExe = nullptr;
    static char s_coldBaseDir[MAX_PATH] = {};
    static TsmHost s_coldHost = {};
    if (!s_coldExe) {
        s_coldExe = static_cast<BYTE*>(
            VirtualAlloc(nullptr, kColdExeBytes, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (!s_coldExe) return false;
        GetTempPathA(sizeof(s_coldBaseDir), s_coldBaseDir);
        s_coldHost.structSize = sizeof(TsmHost);
        s_coldHost.apiVersion = TSM_API_VERSION;
        s_coldHost.exeModule = s_coldExe;
        s_coldHost.exeBase = s_coldExe;
        s_coldHost.exeSize = kColdExeBytes;
        s_coldHost.baseDir = s_coldBaseDir;
        s_coldHost.vfsRoot = s_coldBaseDir;
        s_coldHost.log = &NoopDoCargoTestLog;
        s_coldHost.findIatSlot = &MockDoCargoFindIat;
        s_coldHost.patchIat = &MockDoCargoPatchIat;
        s_coldHost.installInlineHook = &MockDoCargoInlineHook;
        s_coldHost.allocNear = &MockDoCargoAllocNear;
        s_coldHost.readablePtr = &MockDoCargoReadablePtr;
        s_coldHost.faultFilter = &MockDoCargoFaultFilter;
        s_coldHost.consume = &MockDoCargoConsume;
    }
    TsmPluginInfo info = {};
    (void)TsmPluginInit(&s_coldHost, &info);
    TsmBind(&s_coldHost);
    Commands_Bind(&s_coldHost);
    return g_exeBase != nullptr;
}

void __fastcall MockDoCargoDestroyStub(U64, U64) {}

U64 __fastcall MockDoCargoCopyStub(U64 dst, U64 src)
{
    if (dst && src) {
        for (const Span& s : kScalars) {
            memcpy(reinterpret_cast<void*>(dst + s.at), reinterpret_cast<const void*>(src + s.at), s.bytes);
        }
    }
    return dst;
}

void WriteAbsJmp12ForDoTest(BYTE* site, const void* target)
{
    site[0] = 0x48u;
    site[1] = 0xB8u;
    const uint64_t addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(target));
    memcpy(site + 2, &addr, sizeof(addr));
    site[10] = 0xFFu;
    site[11] = 0xE0u;
}

void WritePtrVecForDoTest(BYTE* vecHdr, BYTE* const* items, size_t count)
{
    const U64 beg = reinterpret_cast<U64>(items);
    const U64 end = beg + static_cast<U64>(count * sizeof(BYTE*));
    memcpy(vecHdr + 0, &beg, sizeof(beg));
    memcpy(vecHdr + 8, &end, sizeof(end));
    memcpy(vecHdr + 16, &end, sizeof(end));
}

struct SavedDoTestExePatch {
    BYTE destroyBytes[32];
    BYTE copyBytes[16];
    BYTE refreshBytes[16];
    BYTE bldVec[24];
    BYTE winVec[24];
    BYTE pressByte;
};

void SaveDoTestExeRegions(const BYTE* exe, SavedDoTestExePatch* out)
{
    memcpy(out->destroyBytes, exe + DESTROY_RVA, sizeof(out->destroyBytes));
    memcpy(out->copyBytes, exe + COPY_RVA, sizeof(out->copyBytes));
    memcpy(out->refreshBytes, exe + REFRESH_RVA, sizeof(out->refreshBytes));
    memcpy(out->bldVec, exe + WORLD_RVA + BUILDINGS_OFFSET, sizeof(out->bldVec));
    memcpy(out->winVec, exe + WINDOWS_RVA, sizeof(out->winVec));
    out->pressByte = exe[PRESS_RVA];
}

void RestoreDoTestExeRegions(BYTE* exe, const SavedDoTestExePatch& saved)
{
    memcpy(exe + DESTROY_RVA, saved.destroyBytes, sizeof(saved.destroyBytes));
    memcpy(exe + COPY_RVA, saved.copyBytes, sizeof(saved.copyBytes));
    memcpy(exe + REFRESH_RVA, saved.refreshBytes, sizeof(saved.refreshBytes));
    memcpy(exe + WORLD_RVA + BUILDINGS_OFFSET, saved.bldVec, sizeof(saved.bldVec));
    memcpy(exe + WINDOWS_RVA, saved.winVec, sizeof(saved.winVec));
    exe[PRESS_RVA] = saved.pressByte;
}

} // namespace

bool CargoSettings_TestDistributionOfficeDebounceSync(void)
{
    if (!g_exeBase && !EnsureColdDoTestHarnessBound()) {
        return false;
    }
    BYTE* mockExe = g_exeBase;
    if (!mockExe) return false;
    SavedDoTestExePatch savedPatch = {};
    SaveDoTestExeRegions(mockExe, &savedPatch);

    const int prevReady = g_ready;
    const int prevSession = Commands_GetSession();

    bool ok = false;
    do {
        // Install routine signatures so Ready() validates, then overwrite with safe x64 stubs.
        for (const TsmRoutineSig& sig : kRoutines) {
            const size_t sigLen = sig.size ? sig.size : 16u;
            memcpy(mockExe + sig.rva, sig.entry, sigLen);
        }
        g_ready = -1;
        if (!Ready()) break;
        WriteAbsJmp12ForDoTest(mockExe + DESTROY_RVA, reinterpret_cast<const void*>(&MockDoCargoDestroyStub));
        WriteAbsJmp12ForDoTest(mockExe + COPY_RVA, reinterpret_cast<const void*>(&MockDoCargoCopyStub));
        FlushInstructionCache(GetCurrentProcess(), mockExe + DESTROY_RVA, 32u);
        FlushInstructionCache(GetCurrentProcess(), mockExe + COPY_RVA, 16u);

        // Build mock Distribution Office (cat == 0x2B) and a non-DO building (cat == 0x10).
        std::vector<BYTE> doType(0x400u, 0), otherType(0x400u, 0);
        *reinterpret_cast<int32_t*>(doType.data() + BLD_TYPE_CATEGORY_OFFSET) = BLD_CAT_DISTRIBUTION_OFFICE;
        *reinterpret_cast<int32_t*>(otherType.data() + BLD_TYPE_CATEGORY_OFFSET) = 0x10;

        std::vector<BYTE> doBld(BUILDING_STRUCT_BYTES, 0);
        std::vector<BYTE> targetBld(BUILDING_STRUCT_BYTES, 0);
        std::vector<BYTE> nonDoBld(BUILDING_STRUCT_BYTES, 0);
        *reinterpret_cast<int32_t*>(doBld.data()) = 9101;
        *reinterpret_cast<int32_t*>(targetBld.data()) = 9102;
        *reinterpret_cast<int32_t*>(nonDoBld.data()) = 9103;
        *reinterpret_cast<U64*>(doBld.data() + BLD_TYPE_OFFSET) = reinterpret_cast<U64>(doType.data());
        *reinterpret_cast<U64*>(targetBld.data() + BLD_TYPE_OFFSET) = reinterpret_cast<U64>(otherType.data());
        *reinterpret_cast<U64*>(nonDoBld.data() + BLD_TYPE_OFFSET) = reinterpret_cast<U64>(otherType.data());

        BYTE* worldBlds[3] = { doBld.data(), targetBld.data(), nonDoBld.data() };
        WritePtrVecForDoTest(mockExe + WORLD_RVA + BUILDINGS_OFFSET, worldBlds, 3u);

        std::vector<BYTE> doRec(RECORD_BYTES, 0), nonDoRec(RECORD_BYTES, 0);
        std::vector<BYTE> doLink(0x18u, 0), nonDoLink(0x18u, 0);
        doLink[0] = 1u;
        *reinterpret_cast<U64*>(doLink.data() + LINK_TARGET_BLD) = reinterpret_cast<U64>(targetBld.data());
        *reinterpret_cast<U64*>(doLink.data() + LINK_RECORD) = reinterpret_cast<U64>(doRec.data());
        nonDoLink[0] = 1u;
        *reinterpret_cast<U64*>(nonDoLink.data() + LINK_TARGET_BLD) = reinterpret_cast<U64>(targetBld.data());
        *reinterpret_cast<U64*>(nonDoLink.data() + LINK_RECORD) = reinterpret_cast<U64>(nonDoRec.data());

        BYTE* doLinks[1] = { doLink.data() };
        BYTE* nonDoLinks[1] = { nonDoLink.data() };
        WritePtrVecForDoTest(doBld.data() + LINKS_LIST, doLinks, 1u);
        WritePtrVecForDoTest(nonDoBld.data() + LINKS_LIST, nonDoLinks, 1u);

        // Open inspector windows pointing at doBld & nonDoBld with a mouse click active.
        std::vector<BYTE> winDo(0x600u, 0), winNonDo(0x600u, 0);
        *reinterpret_cast<U64*>(winDo.data() + WINDOW_OBJECT) = reinterpret_cast<U64>(doBld.data());
        *reinterpret_cast<uint32_t*>(winDo.data() + WINDOW_KIND) = 0u;
        *reinterpret_cast<U64*>(winNonDo.data() + WINDOW_OBJECT) = reinterpret_cast<U64>(nonDoBld.data());
        *reinterpret_cast<uint32_t*>(winNonDo.data() + WINDOW_KIND) = 0u;
        BYTE* openWins[2] = { winDo.data(), winNonDo.data() };
        WritePtrVecForDoTest(mockExe + WINDOWS_RVA, openWins, 2u);
        mockExe[PRESS_RVA] = 1u;

        // Initial DO pre-click state: rebuildFlag=0, debounceTimer=0.75f.
        doBld[BLD_DO_REBUILD_FLAG_OFFSET] = 0u;
        *reinterpret_cast<float*>(doBld.data() + BLD_DO_DEBOUNCE_TIMER_OFFSET) = 0.75f;
        nonDoBld[BLD_DO_REBUILD_FLAG_OFFSET] = 0u;
        *reinterpret_cast<float*>(nonDoBld.data() + BLD_DO_DEBOUNCE_TIMER_OFFSET) = 9.5f;

        if (prevSession != COMMANDS_OFF) {
            Commands_SetSession(COMMANDS_OFF);
        }
        Commands_ProbeRun(0, true);

        CargoSettings_Before(false);

        // Simulate native DO UI click handler (0x2CEAD0..0x2D53F0): mutates half, tail190, +0xD50=1, +0xFC0=3.0f.
        doRec[0] = 1u;
        const float newPct = 0.60f;
        memcpy(doRec.data() + 4u, &newPct, sizeof(newPct));
        *reinterpret_cast<float*>(doRec.data() + RECORD_TAIL_190) = 0.50f;
        doBld[BLD_DO_REBUILD_FLAG_OFFSET] = 1u;
        *reinterpret_cast<float*>(doBld.data() + BLD_DO_DEBOUNCE_TIMER_OFFSET) = 3.0f;

        CargoSettings_After(false);

        // Local Take() MUST revert half, tail190, +0xD50 (0), and +0xFC0 (0.75f) before lockstep boundary!
        const float revertedTimer = *reinterpret_cast<const float*>(doBld.data() + BLD_DO_DEBOUNCE_TIMER_OFFSET);
        if (doRec[0] != 0u ||
            doBld[BLD_DO_REBUILD_FLAG_OFFSET] != 0u ||
            fabsf(revertedTimer - 0.75f) > 1e-5f) {
            break;
        }

        // At lockstep tick boundary, Host executes and records command.
        Commands_Boundary(10ULL);
        const float appliedHostTimer = *reinterpret_cast<const float*>(doBld.data() + BLD_DO_DEBOUNCE_TIMER_OFFSET);
        if (doRec[0] != 1u ||
            doBld[BLD_DO_REBUILD_FLAG_OFFSET] != 1u ||
            fabsf(appliedHostTimer - 3.0f) > 1e-5f) {
            break;
        }

        // Verify non-DO building (+0xFC0 polymorphic tourist timer = 9.5f) is NOT clobbered on KIND_LINK edit.
        CargoSettings_Before(false);
        nonDoRec[0] = 1u;
        nonDoBld[BLD_DO_REBUILD_FLAG_OFFSET] = 1u;
        CargoSettings_After(false);
        if (nonDoBld[BLD_DO_REBUILD_FLAG_OFFSET] != 0u ||
            fabsf(*reinterpret_cast<const float*>(nonDoBld.data() + BLD_DO_DEBOUNCE_TIMER_OFFSET) - 9.5f) > 1e-5f) {
            break;
        }
        Commands_Boundary(11ULL);
        if (nonDoBld[BLD_DO_REBUILD_FLAG_OFFSET] != 1u ||
            fabsf(*reinterpret_cast<const float*>(nonDoBld.data() + BLD_DO_DEBOUNCE_TIMER_OFFSET) - 9.5f) > 1e-5f) {
            break;
        }

        // Switch to replay (simulating remote Client starting from clean +0xD50=0, +0xFC0=0.0f).
        doRec[0] = 0u;
        nonDoRec[0] = 0u;
        doBld[BLD_DO_REBUILD_FLAG_OFFSET] = 0u;
        *reinterpret_cast<float*>(doBld.data() + BLD_DO_DEBOUNCE_TIMER_OFFSET) = 0.0f;
        nonDoBld[BLD_DO_REBUILD_FLAG_OFFSET] = 0u;
        *reinterpret_cast<float*>(nonDoBld.data() + BLD_DO_DEBOUNCE_TIMER_OFFSET) = 9.5f;

        Commands_ProbeRun(1, true);
        Commands_Boundary(10ULL);
        const float appliedClientTimer = *reinterpret_cast<const float*>(doBld.data() + BLD_DO_DEBOUNCE_TIMER_OFFSET);
        if (doRec[0] != 1u ||
            doBld[BLD_DO_REBUILD_FLAG_OFFSET] != 1u ||
            fabsf(appliedClientTimer - 3.0f) > 1e-5f) {
            break;
        }
        Commands_Boundary(11ULL);
        if (nonDoRec[0] != 1u ||
            nonDoBld[BLD_DO_REBUILD_FLAG_OFFSET] != 1u ||
            fabsf(*reinterpret_cast<const float*>(nonDoBld.data() + BLD_DO_DEBOUNCE_TIMER_OFFSET) - 9.5f) > 1e-5f) {
            break;
        }

        size_t recorded = 0, replayed = 0;
        Commands_ProbeEnd(&recorded, &replayed);
        if (recorded != 2u || replayed != 2u) {
            break;
        }
        ok = true;
    } while (false);

    if (!ok) {
        size_t dummyRec = 0, dummyRep = 0;
        Commands_ProbeEnd(&dummyRec, &dummyRep);
    }
    if (prevSession != COMMANDS_OFF) {
        Commands_SetSession(prevSession);
    }
    g_watched.clear();
    g_taken = false;
    g_ready = prevReady;
    RestoreDoTestExeRegions(mockExe, savedPatch);
    return ok;
}
