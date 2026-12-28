// SPDX-License-Identifier: GPL-3.0-only
// See purchase.h. The capture, the checks and the replay follow SoylentGreed's
// purchase replay (RepublicLAN, read against the disassembly of 1.1.1.9):
// window kinds 1/2 into a depot or from the used-vehicle market, 5/6 licences
// and 7 a factory's blueprint. What is not carried yet (category 9, trailer
// depots, realistic purchases of categories 6/8/10 into a depot that is not a
// customs house, kinds 9..13) is refused on the clicking PC.
#include "purchase.h"
#include "commands.h"
#include "world_refs.h"
#include "../core/safe_mem.h"
#include "../core/diag_log.h"
#include "../determinism/determinism.h"
#include "../session/save_sync.h"
#include "../session/two_states.h"
#include "../session/mod_sync.h"
#include "../ui/lang.h"
#include <math.h>
#include <string.h>
#include <vector>

static VehicleSyncDiagStats g_vehDiag = {};

void Purchase_GetDiagStats(VehicleSyncDiagStats* outStats)
{
    if (outStats) {
        *outStats = g_vehDiag;
    }
}

void Purchase_RecordDiagSale(unsigned cat)
{
    InterlockedIncrement64((volatile LONG64*)&g_vehDiag.vehiclesSold);
    if (cat == 1 || cat == 2) InterlockedIncrement((volatile LONG*)&g_vehDiag.countRoad);
    else if (cat >= 3 && cat <= 5) InterlockedIncrement((volatile LONG*)&g_vehDiag.countRail);
    else if (cat == 6) InterlockedIncrement((volatile LONG*)&g_vehDiag.countWater);
    else if (cat == 8 || cat == 10) InterlockedIncrement((volatile LONG*)&g_vehDiag.countAir);
    else InterlockedIncrement((volatile LONG*)&g_vehDiag.countSpecial);
}

void Purchase_ResetDiagStats()
{
    memset(&g_vehDiag, 0, sizeof(g_vehDiag));
}

void Purchase_ResetDiagStatsForTest()
{
    Purchase_ResetDiagStats();
}

static const char* VehicleCategoryName(unsigned cat)
{
    static const char* const kCats[] = {
        "NOTSPECIFIED", "ROAD", "ROAD_SERVICE", "RAIL_VAGON", "RAIL_LOCOMOTIVE",
        "RAIL_SERVICE", "SHIP", "CABIN", "AIRPLANE", "CONTAINER", "HELICOPTER"
    };
    return (cat < sizeof(kCats)/sizeof(kCats[0])) ? kCats[cat] : "UNKNOWN";
}

static constexpr unsigned VEH_TYPE_TRAILERS_OFFSET     = 0x7C58u; // vector of 0x110-byte trailer entries (+0x100 = type*)
static constexpr unsigned VEH_TYPE_DLC_INDEX_OFFSET    = 0x9CF4u; // int32_t 1..5 for dlc1..dlc5 (0x410C79 / 0x8552D7)
static constexpr unsigned VEH_TYPE_ROCKET_PARTS_OFFSET = 0x9F60u; // vector of 0x2A8-byte rocket part entries (+0x100 = type*)

static uint32_t ExtractDlcBitFromVehicleString(const char* raw)
{
    if (!raw || !raw[0]) return 0;
    const char* p = SaveSync_StripVehicleNamePrefixes(raw);
    char dlcTok[16] = {};
    if (!SaveSync_ExtractDlcToken(p, dlcTok, sizeof(dlcTok))) return 0;
    return SaveSync_GetDlcMask(dlcTok);
}

static bool IsVehicleTypeInWorldTable(const void* vehTypePtr)
{
    if (!vehTypePtr || !g_exeBase) return false;
    BYTE* vBeg = nullptr;
    BYTE* vEnd = nullptr;
    const BYTE* world = g_exeBase + WORLD_RVA;
    if (!SafeReadPod(world + WORLD_VEHICLE_TYPES_OFFSET, &vBeg) ||
        !SafeReadPod(world + WORLD_VEHICLE_TYPES_OFFSET + 8, &vEnd) ||
        !vBeg || vEnd <= vBeg) {
        return false;
    }
    const uintptr_t p = (uintptr_t)vehTypePtr;
    const uintptr_t b = (uintptr_t)vBeg;
    const uintptr_t e = (uintptr_t)vEnd;
    if (p < b || p + WORLD_VEHICLE_TYPE_STRIDE > e) return false;
    return ((p - b) % WORLD_VEHICLE_TYPE_STRIDE) == 0;
}

static uint32_t DetectSingleVehicleTypeDlcBit(const void* vehTypePtr, bool fullStructSafe)
{
    if (!vehTypePtr) return 0;
    char scriptBuf[64] = {};
    const bool hasScript = SafeReadAsciiDirect(
        (const char*)vehTypePtr + VEH_TYPE_SCRIPT_NAME_OFFSET, scriptBuf, sizeof(scriptBuf)) && scriptBuf[0];
    char pathBuf[64] = {};
    const bool hasPath = SafeReadAsciiDirect(
        (const char*)vehTypePtr + VEH_TYPE_PATH_OFFSET, pathBuf, sizeof(pathBuf)) && pathBuf[0];

    if (fullStructSafe) {
        int32_t dlcIdx = 0;
        if (SafeReadPod((const char*)vehTypePtr + VEH_TYPE_DLC_INDEX_OFFSET, &dlcIdx)) {
            if (dlcIdx >= 1 && dlcIdx <= 31) {
                return (1u << (unsigned)(dlcIdx - 1));
            }
            if (dlcIdx == 0 &&
                ((hasScript && SaveSync_IsBaseCwcOrWorkshopVehicleString(scriptBuf)) ||
                 (hasPath && SaveSync_IsBaseCwcOrWorkshopVehicleString(pathBuf)))) {
                return 0;
            }
        }
    }
    if (hasScript && !SaveSync_IsBaseCwcOrWorkshopVehicleString(scriptBuf)) {
        const uint32_t bit = ExtractDlcBitFromVehicleString(scriptBuf);
        if (bit != 0) return bit;
    }
    if (hasPath && !SaveSync_IsBaseCwcOrWorkshopVehicleString(pathBuf)) {
        const uint32_t bit = ExtractDlcBitFromVehicleString(pathBuf);
        if (bit != 0) return bit;
    }
    return 0;
}

template <typename CheckFn>
static bool CheckSubVehicleVector(const void* parentType, unsigned vecOff, size_t stride,
                                  unsigned maxItems, CheckFn isAllowed)
{
    BYTE* v = nullptr;
    BYTE* e = nullptr;
    if (!SafeReadPod((const char*)parentType + vecOff, &v) ||
        !SafeReadPod((const char*)parentType + vecOff + 8u, &e) ||
        !v || e <= v || ((size_t)(e - v) % stride) != 0) {
        return true;
    }
    size_t count = (size_t)(e - v) / stride;
    if (count > maxItems) count = maxItems;
    for (size_t i = 0; i < count; ++i) {
        BYTE* subType = nullptr;
        if (!SafeReadPod(v + i * stride + 0x100u, &subType) || !subType) continue;
        if (!isAllowed(subType)) {
            return false;
        }
    }
    return true;
}

static bool CheckSubVehicleVectorDlcAllowed(const void* parentType, unsigned vecOff, size_t stride,
                                            unsigned maxItems, uint32_t commonMask)
{
    return CheckSubVehicleVector(parentType, vecOff, stride, maxItems, [commonMask](const BYTE* subType) {
        const uint32_t bit = DetectSingleVehicleTypeDlcBit(subType, IsVehicleTypeInWorldTable(subType));
        return bit == 0 || (commonMask & bit) != 0;
    });
}

static void NotifySubVehicleModBlocked(const char* kind, const char* name, uint64_t wsId)
{
    Logf("republicmp  PURCHASE_MOD: blocked %s [%s] (workshopId=%llu not allowed in session)",
         kind, (name && name[0]) ? name : "<unnamed>", (unsigned long long)wsId);
    static ULONGLONG s_lastSubVehModToastMs = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - s_lastSubVehModToastMs >= 1500) {
        s_lastSubVehModToastMs = now;
        TwoStates_AddToast(Tr("Покупка заблокирована: эта техника из Мастерской не установлена на сервере Хоста",
                              "Purchase blocked: this Workshop vehicle is not installed on the Host server"), 3);
    }
}

static bool CheckSingleVehicleTypeWorkshopIdAllowed(const void* vehTypePtr, const char* kindLabel)
{
    if (!vehTypePtr) return true;
    char scriptBuf[64] = {};
    if (SafeReadAsciiDirect((const char*)vehTypePtr + VEH_TYPE_SCRIPT_NAME_OFFSET, scriptBuf, sizeof(scriptBuf)) &&
        scriptBuf[0]) {
        if (!ModSync_IsGeneratedWipFolderAllowed(scriptBuf)) {
            const uint64_t wsId = ModSync_ParseWorkshopIdFromTypeName(scriptBuf);
            if (wsId != 0 && !ModSync_IsModIdAllowedInSession(wsId)) {
                NotifySubVehicleModBlocked(kindLabel, scriptBuf, wsId);
                return false;
            }
        }
    }
    char pathBuf[64] = {};
    if (SafeReadAsciiDirect((const char*)vehTypePtr + VEH_TYPE_PATH_OFFSET, pathBuf, sizeof(pathBuf)) &&
        pathBuf[0]) {
        if (!ModSync_IsGeneratedWipFolderAllowed(pathBuf)) {
            const uint64_t wsId = ModSync_ParseWorkshopIdFromTypeName(pathBuf);
            if (wsId != 0 && !ModSync_IsModIdAllowedInSession(wsId)) {
                NotifySubVehicleModBlocked(kindLabel, pathBuf, wsId);
                return false;
            }
        }
    }
    return true;
}

bool Purchase_CheckVehicleModAllowed(const void* vehicleTypePtr)
{
    if (!Purchase_CheckVehicleDlcAllowed(vehicleTypePtr)) {
        return false;
    }
    if (!vehicleTypePtr) return true;
    if (!CheckSingleVehicleTypeWorkshopIdAllowed(vehicleTypePtr, "vehicle")) {
        return false;
    }
    if (IsVehicleTypeInWorldTable(vehicleTypePtr)) {
        if (!CheckSubVehicleVector(vehicleTypePtr, VEH_TYPE_TRAILERS_OFFSET, 0x110u, 64u,
                                   [](const BYTE* subType) {
                                       return CheckSingleVehicleTypeWorkshopIdAllowed(subType, "trailer");
                                   })) {
            return false;
        }
        if (!CheckSubVehicleVector(vehicleTypePtr, VEH_TYPE_ROCKET_PARTS_OFFSET, 0x2A8u, 32u,
                                   [](const BYTE* subType) {
                                       return CheckSingleVehicleTypeWorkshopIdAllowed(subType, "rocket_part");
                                   })) {
            return false;
        }
    }
    return true;
}

bool Purchase_CheckVehicleDlcAllowed(const void* vehicleTypePtr)
{
    if (!SaveSync_CheckVehicleDlcAllowed(vehicleTypePtr)) {
        return false;
    }
    if (!vehicleTypePtr) return true;
    if (SaveSync_GetState() == SESSION_IDLE && !Determinism_SessionRunning() && !SaveSync_IsDualTestbed()) {
        return true;
    }
    uint32_t hostMask = 0, clientMask = 0, commonMask = 0;
    SaveSync_GetDlcMasks(&hostMask, &clientMask, &commonMask);
    if (!ModSync_IsSessionDlcMaskLocked() &&
        ((hostMask | clientMask) == 0 || hostMask == clientMask)) {
        return true;
    }

    const bool fullSafe = IsVehicleTypeInWorldTable(vehicleTypePtr);
    const uint32_t leadBit = DetectSingleVehicleTypeDlcBit(vehicleTypePtr, fullSafe);
    if (leadBit != 0 && (commonMask & leadBit) == 0) {
        char scriptBuf[64] = {};
        SafeReadAsciiDirect((const char*)vehicleTypePtr + VEH_TYPE_SCRIPT_NAME_OFFSET, scriptBuf, sizeof(scriptBuf));
        Logf("republicmp  PURCHASE_DLC: blocked vehicle [%s] (dlcBit=0x%X not in common=0x%X, host=0x%X, client=0x%X)",
             scriptBuf[0] ? scriptBuf : "<unnamed>", leadBit, commonMask, hostMask, clientMask);
        return false;
    }
    if (fullSafe) {
        if (!CheckSubVehicleVectorDlcAllowed(vehicleTypePtr, VEH_TYPE_TRAILERS_OFFSET, 0x110u, 64u, commonMask)) {
            return false;
        }
        if (!CheckSubVehicleVectorDlcAllowed(vehicleTypePtr, VEH_TYPE_ROCKET_PARTS_OFFSET, 0x2A8u, 32u, commonMask)) {
            return false;
        }
    }
    return true;
}

static const char* DetectVehicleOrigin(const char* scriptName, const void* vehType, char* outBuf, size_t outSize)
{
    const uint32_t dlcBit = vehType
        ? DetectSingleVehicleTypeDlcBit(vehType, IsVehicleTypeInWorldTable(vehType))
        : ExtractDlcBitFromVehicleString(scriptName);
    if (dlcBit != 0) {
        int dlcNum = 1;
        uint32_t m = dlcBit;
        while ((m & 1u) == 0 && dlcNum < 32) { m >>= 1; ++dlcNum; }
        _snprintf_s(outBuf, outSize, _TRUNCATE, "DLC(dlc%d)", dlcNum);
        return outBuf;
    }
    uint64_t wsId = ModSync_ParseWorkshopIdFromTypeName(scriptName);
    if (wsId != 0) {
        _snprintf_s(outBuf, outSize, _TRUNCATE, "Workshop(%llu)", (unsigned long long)wsId);
        return outBuf;
    }
    strncpy_s(outBuf, outSize, "Vanilla", _TRUNCATE);
    return outBuf;
}

void Purchase_Bind(const TsmHost* host)
{
    TsmBind(host);
}

#define WORLD_RVA 0xA1EF20
#define CAMPAIGN_RVA 0xA32150          // != -1: a campaign
#define PRESS_RETURN_RVA 0x852B08      // after the relayed call at 810943
#define RANDOM_INT_IMPORT 0x8B1AD0     // C3DRandom_Int
#define BUILDINGS_OFFSET 0x11BB8       // world building vector
#define VEHICLES_OFFSET 0x128C8        // world vehicle vector
#define TYPES_OFFSET 0x128F8           // vehicle types, 0x9f08 each
#define TYPE_STRIDE 0xA0C8
#define TYPE_MAX 65536
#define REALISTIC_OFFSET 0x1450A
#define FREE_OFFSET 0x5A0
#define RUBLES_OFFSET 0x5B0
#define DOLLARS_OFFSET 0x5A8
#define TOTAL_DOLLARS_OFFSET 0x11550 // month totals, floats
#define TOTAL_RUBLES_OFFSET 0x11554
#define MARKET_OFFSET 0x78             // used-vehicle market (v1.2.0.9): ten vectors of 0x28-byte records
#define WINDOW_PARENT_OFFSET 0x6C8     // parent window chain (0x7A78D0 GetRootWindow)
#define USED_TARGET 14
#define USED_RECORD 0x28
#define VARIANT_COUNT 0x20
#define MAX_TRAILERS 16
#define WINDOW_BYTES 0x700

// The routines the replay calls; narrow arguments travel in full slots, as the branch passes them.
typedef unsigned char (*SlotFn)(BYTE* world, BYTE* depot, BYTE* type, unsigned __int64 zero, int* slot);              // 3e3f40
typedef unsigned char (*CampaignFn)(BYTE* world, BYTE* depot, BYTE* typeName);                                         // 627e80
typedef void (*RefillFn)(BYTE* world, BYTE* window);                                                                   // 76a170
typedef BYTE* (*CreateFn)(BYTE* world, BYTE* type, BYTE* building, unsigned __int64 one, unsigned __int64 index,
                          unsigned __int64 b28, unsigned __int64 b30, unsigned __int64 slot, unsigned __int64 b40,
                          unsigned __int64 b48, unsigned __int64 b50);                                                   // 3e4a00
typedef void (*CoupleFn)(BYTE* world, BYTE* vehicle, BYTE* trailer, unsigned __int64 minusOne, unsigned __int64 b20,
                         unsigned __int64 b28, unsigned __int64 q30);                                                    // 3fd5d0
typedef void (*AddToSlotFn)(BYTE* list, BYTE* vehicle);                                                                 // 33f0
typedef void (*SlotDoneFn)(BYTE* world, BYTE* depot, BYTE* slotRecord);                                                // 2ab810
typedef void (*PushFn)(BYTE* vector, BYTE* const* value);                                                               // b0e90
typedef void (*LoadTypeFn)(BYTE* world, BYTE* type);                                                                    // 3ea7d0
typedef void (*LoadMaterialFn)(BYTE* unused, BYTE* type, unsigned __int64 variant);                                     // 3ea250
typedef void (*GrowFn)(BYTE* vector);                                                                                   // cc880
typedef int (*RandomIntFn)(int range);                                                                                  // C3DRandom_Int
typedef void (*UsedRemoveFn)(BYTE* market, BYTE* type);                                                                 // 6624d0
typedef void (*UsedApplyFn)(BYTE* record, BYTE* vehicle);                                                               // 660a70

static const TsmRoutineSig kRoutines[] = {
    { 0x4033A0, { 0x44, 0x89, 0x4c, 0x24, 0x20, 0x53, 0x56, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x48, 0x83, 0xec }, 16 },
    { 0x64FA50, { 0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x6c, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57 }, 16 },
    { 0x7A76D0, { 0x48, 0x85, 0xd2, 0x0f, 0x84, 0xee, 0x01, 0x00, 0x00, 0x48, 0x89, 0x5c, 0x24, 0x20, 0x57, 0x48 }, 16 },
    // 0x403E60 (CreateVehicle) has a 15-byte inline hook installed by TwoStates (H_CreateVehicle);
    // fingerprint bytes +15..+30 (0x403E6F) so RoutinesOk() stays valid both before and after hook install.
    { 0x403E6F, { 0x48, 0x83, 0xec, 0x70, 0x48, 0xc7, 0x45, 0xd8, 0xfe, 0xff, 0xff, 0xff, 0x48, 0x89, 0x58, 0x08 }, 16 },
    { 0x420960, { 0x44, 0x89, 0x4c, 0x24, 0x20, 0x4c, 0x89, 0x44, 0x24, 0x18, 0x48, 0x89, 0x54, 0x24, 0x10, 0x48 }, 16 },
    { 0x003430, { 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xec, 0x30, 0x48, 0x8b, 0xfa, 0x48, 0x8b, 0xf1 }, 16 },
    { 0x2C7380, { 0x48, 0x85, 0xd2, 0x0f, 0x84, 0xef, 0x05, 0x00, 0x00, 0x4c, 0x8b, 0xdc, 0x4d, 0x89, 0x43, 0x18 }, 16 },
    { 0x054960, { 0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0x41, 0x08, 0x48, 0x8b }, 16 },
    { 0x409EB0, { 0x40, 0x55, 0x56, 0x57, 0x48, 0x8d, 0xac, 0x24, 0x70, 0xff, 0xff, 0xff, 0x48, 0x81, 0xec, 0x90 }, 16 },
    { 0x409930, { 0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48 }, 16 },
    { 0x0E42F0, { 0x48, 0x83, 0xec, 0x28, 0x4c, 0x8b, 0x49, 0x10, 0x4c, 0x8b, 0xc1, 0x48, 0x8b, 0x51, 0x08, 0x49 }, 16 },
    { 0x68A0B0, { 0x48, 0x85, 0xd2, 0x0f, 0x84, 0x26, 0x01, 0x00, 0x00, 0x57, 0x48, 0x83, 0xec, 0x20, 0x66, 0x0f }, 16 },
    { 0x688650, { 0x48, 0x85, 0xd2, 0x0f, 0x84, 0xde, 0x00, 0x00, 0x00, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b }, 16 },
    { 0x63C410, { 0x48, 0x85, 0xd2, 0x0f, 0x84, 0xf0, 0x00, 0x00, 0x00, 0x57, 0x48, 0x83, 0xec, 0x20, 0x8b, 0x82 }, 16 },
};

static int g_routinesOk = -1; // -1 not checked yet

static bool RoutinesOk()
{
    return Ref_CheckRoutineTable(&g_routinesOk, kRoutines, sizeof(kRoutines) / sizeof(kRoutines[0]), "PURCHASE");
}

static bool IsValidVehicleJointLength(float len)
{
    return isfinite(len) && len > 0.0f && len <= 200.0f;
}

static bool ComputeJointDimsFromBboxFloats(const float jb[6], float jointOffsetZ,
                                           float* outLength, float* outFrontZ, float* outBackZ)
{
    for (int i = 0; i < 6; ++i) {
        if (!isfinite(jb[i])) return false;
    }
    if (jb[3] < jb[0] || jb[4] < jb[1] || jb[5] <= jb[2]) {
        return false;
    }
    if (fabsf(jb[2]) > 200.0f || fabsf(jb[5]) > 200.0f) {
        return false;
    }
    const float len = jb[5] - jb[2];
    if (!IsValidVehicleJointLength(len)) {
        return false;
    }
    const float offZ = isfinite(jointOffsetZ) ? jointOffsetZ : 0.0f;
    const float frontZ = offZ + jb[5];
    const float backZ = -jb[2];
    if (!isfinite(frontZ) || !isfinite(backZ)) {
        return false;
    }
    *outLength = len;
    *outFrontZ = frontZ;
    *outBackZ = backZ;
    return true;
}

bool Purchase_TryRepairJointBboxBuffer(const BYTE* rawBytes, size_t rawSize, float jointOffsetZ,
                                       float* outLength, float* outFrontZ, float* outBackZ)
{
    if (!rawBytes || !outLength || !outFrontZ || !outBackZ) {
        return false;
    }
    if (rawSize == 48u) {
        float floats12[12] = {};
        memcpy(floats12, rawBytes, 48u);
        return ComputeJointDimsFromBboxFloats(floats12 + 6, jointOffsetZ, outLength, outFrontZ, outBackZ);
    }
    if (rawSize != 49u) {
        return false;
    }

    int totalCrlf = 0;
    size_t uniqueIdx = 0;
    for (size_t i = 0; i < 48u; ++i) {
        if (rawBytes[i] == 0x0Du && rawBytes[i + 1u] == 0x0Au) {
            ++totalCrlf;
            uniqueIdx = i;
        }
    }

    auto tryStripAt = [&](size_t stripPos, float* lenOut, float* frontOut, float* backOut) -> bool {
        if (stripPos >= 48u) return false;
        BYTE clean48[48] = {};
        for (size_t k = 0; k < 48u; ++k) {
            clean48[k] = rawBytes[(k < stripPos) ? k : (k + 1u)];
        }
        float floats12[12] = {};
        memcpy(floats12, clean48, 48u);
        return ComputeJointDimsFromBboxFloats(floats12 + 6, jointOffsetZ, lenOut, frontOut, backOut);
    };

    if (totalCrlf == 1) {
        return tryStripAt(uniqueIdx, outLength, outFrontZ, outBackZ);
    }
    if (totalCrlf > 1) {
        int validMatches = 0;
        float bestL = 0.0f, bestF = 0.0f, bestB = 0.0f;
        for (size_t i = 24u; i < 48u; ++i) {
            if (rawBytes[i] == 0x0Du && rawBytes[i + 1u] == 0x0Au) {
                float candL = 0.0f, candF = 0.0f, candB = 0.0f;
                if (tryStripAt(i, &candL, &candF, &candB)) {
                    ++validMatches;
                    bestL = candL;
                    bestF = candF;
                    bestB = candB;
                }
            }
        }
        if (validMatches == 1) {
            *outLength = bestL;
            *outFrontZ = bestF;
            *outBackZ = bestB;
            return true;
        }
    }
    return false;
}

static bool ReadSmallBboxFileAndRepair(const char* fullPath, float jointOffsetZ,
                                       float* outLength, float* outFrontZ, float* outBackZ)
{
    if (!fullPath || !fullPath[0]) return false;
    HANDLE hFile = CreateFileA(fullPath, GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER fileSz = {};
    BYTE buf[64] = {};
    DWORD got = 0;
    const bool readOk = GetFileSizeEx(hFile, &fileSz) != FALSE &&
                        fileSz.QuadPart >= 48 && fileSz.QuadPart <= 64 &&
                        ReadFile(hFile, buf, static_cast<DWORD>(fileSz.QuadPart), &got, nullptr) != FALSE &&
                        got == static_cast<DWORD>(fileSz.QuadPart);
    CloseHandle(hFile);
    if (!readOk) {
        return false;
    }
    return Purchase_TryRepairJointBboxBuffer(buf, static_cast<size_t>(got), jointOffsetZ,
                                             outLength, outFrontZ, outBackZ);
}

static void NormalizeAssetDirSlashes(const char* src, char* outDir, size_t outCap)
{
    if (!outDir || outCap == 0) return;
    outDir[0] = '\0';
    if (!src || !src[0]) return;
    strncpy_s(outDir, outCap, src, _TRUNCATE);
    for (size_t i = 0; outDir[i] != '\0'; ++i) {
        if (outDir[i] == '/') outDir[i] = '\\';
    }
    size_t len = strlen(outDir);
    if (len >= 11u && _stricmp(outDir + len - 11u, "\\script.ini") == 0) {
        outDir[len - 11u] = '\0';
        len -= 11u;
    }
    while (len > 0u && outDir[len - 1u] == '\\') {
        outDir[--len] = '\0';
    }
}

static bool TryProbeBboxUnderRoot(const char* rootDir, const char* relAssetDir, float jointOffsetZ,
                                  float* outLength, float* outFrontZ, float* outBackZ)
{
    if (!rootDir || !rootDir[0] || !relAssetDir || !relAssetDir[0]) return false;
    char candidate[MAX_PATH * 2] = {};
    _snprintf_s(candidate, sizeof(candidate), _TRUNCATE,
                "%s\\media_soviet\\%s\\bbox.bin", rootDir, relAssetDir);
    if (ReadSmallBboxFileAndRepair(candidate, jointOffsetZ, outLength, outFrontZ, outBackZ)) {
        return true;
    }
    _snprintf_s(candidate, sizeof(candidate), _TRUNCATE, "%s\\%s\\bbox.bin", rootDir, relAssetDir);
    return ReadSmallBboxFileAndRepair(candidate, jointOffsetZ, outLength, outFrontZ, outBackZ);
}

static bool TryProbeBboxInWorkshopFolder(const char* gameDir, const char* rawPathOrScript,
                                         float jointOffsetZ,
                                         float* outLength, float* outFrontZ, float* outBackZ)
{
    const uint64_t wsId = ModSync_ParseWorkshopIdFromTypeName(rawPathOrScript);
    if (wsId == 0) return false;

    char wsFolder[MAX_PATH] = {};
    bool foundFolder = false;
    if (gameDir && gameDir[0]) {
        foundFolder = ModSync_FindLocalModFolderAtRoot(
            wsId, gameDir, ModSync_IsSteamUgcOnline(), wsFolder, sizeof(wsFolder));
    }
    if (!foundFolder) {
        foundFolder = ModSync_FindLocalModFolder(wsId, wsFolder, sizeof(wsFolder));
    }
    if (!foundFolder || !wsFolder[0]) return false;

    char idDec[32] = {};
    _snprintf_s(idDec, sizeof(idDec), _TRUNCATE, "%llu", static_cast<unsigned long long>(wsId));
    const size_t idLen = strlen(idDec);

    char norm[MAX_PATH] = {};
    NormalizeAssetDirSlashes(rawPathOrScript, norm, sizeof(norm));
    const char* idHit = strstr(norm, idDec);
    const char* subRel = nullptr;
    if (idHit && (idHit[idLen] == '\\' || idHit[idLen] == '\0')) {
        subRel = (idHit[idLen] == '\\') ? (idHit + idLen + 1u) : "";
    }

    char candidate[MAX_PATH * 2] = {};
    if (subRel && subRel[0]) {
        _snprintf_s(candidate, sizeof(candidate), _TRUNCATE, "%s\\%s\\bbox.bin", wsFolder, subRel);
        if (ReadSmallBboxFileAndRepair(candidate, jointOffsetZ, outLength, outFrontZ, outBackZ)) {
            return true;
        }
    }
    _snprintf_s(candidate, sizeof(candidate), _TRUNCATE, "%s\\bbox.bin", wsFolder);
    return ReadSmallBboxFileAndRepair(candidate, jointOffsetZ, outLength, outFrontZ, outBackZ);
}

static bool TryRepairVehicleJointFromBboxFiles(BYTE* exeBase, const char* gameDirOverride,
                                               const char* typePath, const char* scriptName,
                                               float jointOffsetZ,
                                               float* outLength, float* outFrontZ, float* outBackZ)
{
    const char* primaryRel = (typePath && typePath[0]) ? typePath : scriptName;
    if (!primaryRel || !primaryRel[0]) return false;

    char relBbox[MAX_PATH] = {};
    _snprintf_s(relBbox, sizeof(relBbox), _TRUNCATE, "%s/bbox.bin", primaryRel);
    char engineFull[MAX_PATH * 2] = {};
    if (ModSync_TryResolveEngineFullPath(exeBase, relBbox, engineFull, sizeof(engineFull)) &&
        ReadSmallBboxFileAndRepair(engineFull, jointOffsetZ, outLength, outFrontZ, outBackZ)) {
        return true;
    }

    char normDir[MAX_PATH] = {};
    NormalizeAssetDirSlashes(primaryRel, normDir, sizeof(normDir));
    if (!normDir[0]) return false;

    char directPath[MAX_PATH * 2] = {};
    _snprintf_s(directPath, sizeof(directPath), _TRUNCATE, "%s\\bbox.bin", normDir);
    if (ReadSmallBboxFileAndRepair(directPath, jointOffsetZ, outLength, outFrontZ, outBackZ)) {
        return true;
    }

    const char* roots[2] = {
        (gameDirOverride && gameDirOverride[0]) ? gameDirOverride : DiagLog_GetGameDir(),
        (gameDirOverride && gameDirOverride[0]) ? DiagLog_GetGameDir() : nullptr
    };
    for (int i = 0; i < 2; ++i) {
        if (!roots[i] || !roots[i][0]) continue;
        if (i == 1 && roots[0] && _stricmp(roots[0], roots[1]) == 0) continue;
        if (TryProbeBboxUnderRoot(roots[i], normDir, jointOffsetZ, outLength, outFrontZ, outBackZ)) {
            return true;
        }
    }

    const char* effRoot = (roots[0] && roots[0][0]) ? roots[0] : DiagLog_GetGameDir();
    if (TryProbeBboxInWorkshopFolder(effRoot, primaryRel, jointOffsetZ, outLength, outFrontZ, outBackZ)) {
        return true;
    }
    if (scriptName && scriptName[0] && primaryRel != scriptName) {
        return TryProbeBboxInWorkshopFolder(effRoot, scriptName, jointOffsetZ, outLength, outFrontZ, outBackZ);
    }
    return false;
}

static bool IsMockCallableStubAtRva(const BYTE* code)
{
    if (!code) return false;
    if (code[0] == 0xC3u) return true; // ret
    // WriteAbsJmp12: mov rax, imm64 (48 B8 ...); jmp rax (FF E0)
    return code[0] == 0x48u && code[1] == 0xB8u && code[10] == 0xFFu && code[11] == 0xE0u;
}

static bool TryRepairVehicleJointViaLiveEngineMesh(BYTE* exeBase, BYTE* world, BYTE* vehType,
                                                   float jointOffsetZ,
                                                   float* outLength, float* outFrontZ, float* outBackZ)
{
    if (!exeBase || !world || !vehType) {
        return false;
    }
    const bool isLiveExe = ModSync_IsRealProcessExeImage(exeBase);
    if (isLiveExe && !RoutinesOk()) {
        return false;
    }
    uintptr_t bboxFnAddr = 0;
    const bool hasBboxFn = SafeReadPod(exeBase + IMPORT_GET_MESH_BBOX_RVA, &bboxFnAddr) &&
                           ModSync_IsExecutableCodeAddress(bboxFnAddr);
    const bool canCallLoadType = isLiveExe ||
                                 (ModSync_IsExecutableCodeAddress(
                                      reinterpret_cast<uintptr_t>(exeBase + RVA_LOAD_VEHICLE_TYPE_MESHES)) &&
                                  IsMockCallableStubAtRva(exeBase + RVA_LOAD_VEHICLE_TYPE_MESHES));
    if (!hasBboxFn && !canCallLoadType) {
        return false;
    }

    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        if (canCallLoadType) {
            reinterpret_cast<LoadTypeFn>(exeBase + RVA_LOAD_VEHICLE_TYPE_MESHES)(world, vehType);
        }
        const float loadedLen = *reinterpret_cast<const float*>(vehType + VEH_TYPE_JOINT_LENGTH_OFFSET);
        const float loadedFront = *reinterpret_cast<const float*>(vehType + VEH_TYPE_JOINT_FRONT_Z_OFFSET);
        const float loadedBack = *reinterpret_cast<const float*>(vehType + VEH_TYPE_JOINT_BACK_Z_OFFSET);
        if (IsValidVehicleJointLength(loadedLen) && isfinite(loadedFront) && isfinite(loadedBack)) {
            *outLength = loadedLen;
            *outFrontZ = loadedFront;
            *outBackZ = loadedBack;
            ok = true;
        } else if (hasBboxFn) {
            void* jointMesh = *reinterpret_cast<void* const*>(vehType + VEH_TYPE_JOINT_MESH_PTR_OFFSET);
            if (!jointMesh && !isLiveExe && vehType[0x7178u] == '\0') {
                jointMesh = *reinterpret_cast<void* const*>(vehType + VEH_TYPE_AUX_MESH_PTR_OFFSET);
            }
            if (jointMesh != nullptr && IsCanonicalAlignedPtrX64(jointMesh, alignof(void*))) {
                typedef float* (__fastcall* FnGetEntireMeshBoudingBox)(void* mesh, float* outBbox6);
                float jb[6] = {};
                reinterpret_cast<FnGetEntireMeshBoudingBox>(bboxFnAddr)(jointMesh, jb);
                ok = ComputeJointDimsFromBboxFloats(jb, jointOffsetZ, outLength, outFrontZ, outBackZ);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static bool InspectVehicleTypeNeedingJointRepairSeh(const BYTE* vehType,
                                                    float* outCurLen,
                                                    float* outJointOffZ,
                                                    char* outTypePath, size_t pathCap,
                                                    char* outScriptName, size_t scriptCap)
{
    *outCurLen = 0.0f;
    *outJointOffZ = 0.0f;
    outTypePath[0] = '\0';
    outScriptName[0] = '\0';
    bool needsRepair = false;
    DiagLog_BeginSafeSeh();
    __try {
        if (vehType[VEH_TYPE_JOINT_MESH_PATH_OFFSET] != '\0') {
            const float curLen = *reinterpret_cast<const float*>(vehType + VEH_TYPE_JOINT_LENGTH_OFFSET);
            if (!IsValidVehicleJointLength(curLen)) {
                *outCurLen = curLen;
                *outJointOffZ = *reinterpret_cast<const float*>(vehType + VEH_TYPE_JOINT_OFFSET_Z_OFFSET);
                for (size_t i = 0; i + 1u < pathCap; ++i) {
                    const char c = static_cast<char>(vehType[VEH_TYPE_PATH_OFFSET + i]);
                    outTypePath[i] = c;
                    if (c == '\0') break;
                }
                outTypePath[pathCap - 1u] = '\0';
                for (size_t i = 0; i + 1u < scriptCap; ++i) {
                    const char c = static_cast<char>(vehType[VEH_TYPE_SCRIPT_NAME_OFFSET + i]);
                    outScriptName[i] = c;
                    if (c == '\0') break;
                }
                outScriptName[scriptCap - 1u] = '\0';
                needsRepair = true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
        needsRepair = false;
    }
    DiagLog_EndSafeSeh();
    return needsRepair;
}

static bool WriteRepairedVehicleJointDimsSeh(BYTE* vehType, float len, float frontZ, float backZ)
{
    bool wrote = false;
    DiagLog_BeginSafeSeh();
    __try {
        *reinterpret_cast<float*>(vehType + VEH_TYPE_JOINT_LENGTH_OFFSET) = len;
        *reinterpret_cast<float*>(vehType + VEH_TYPE_JOINT_FRONT_Z_OFFSET) = frontZ;
        *reinterpret_cast<float*>(vehType + VEH_TYPE_JOINT_BACK_Z_OFFSET) = backZ;
        wrote = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeMem_InvalidatePointerCache();
        wrote = false;
    }
    DiagLog_EndSafeSeh();
    return wrote;
}

int Purchase_SanitizeVehicleTypeJointBboxesForDir(BYTE* exeBase, const char* gameDirOverride)
{
    if (!exeBase) return 0;
    BYTE* const world = exeBase + WORLD_RVA;
    BYTE* tBeg = nullptr;
    BYTE* tEnd = nullptr;
    if (!SafeReadPod(world + WORLD_VEHICLE_TYPES_OFFSET, &tBeg) ||
        !SafeReadPod(world + WORLD_VEHICLE_TYPES_OFFSET + 8, &tEnd) ||
        !tBeg || tEnd <= tBeg || !IsCanonicalAlignedPtrX64(tBeg, alignof(void*))) {
        return 0;
    }

    const size_t totalBytes = static_cast<size_t>(tEnd - tBeg);
    size_t count = totalBytes / WORLD_VEHICLE_TYPE_STRIDE;
    if (count > TYPE_MAX) count = TYPE_MAX;

    int repairedCount = 0;
    for (size_t idx = 0; idx < count; ++idx) {
        BYTE* const vehType = tBeg + idx * WORLD_VEHICLE_TYPE_STRIDE;
        float prevLen = 0.0f;
        float jointOffZ = 0.0f;
        char typePath[256] = {};
        char scriptName[128] = {};
        if (!InspectVehicleTypeNeedingJointRepairSeh(vehType, &prevLen, &jointOffZ,
                                                     typePath, sizeof(typePath),
                                                     scriptName, sizeof(scriptName))) {
            continue;
        }

        float newLen = 0.0f, newFrontZ = 0.0f, newBackZ = 0.0f;
        const char* method = "bbox.bin";
        bool repaired = TryRepairVehicleJointFromBboxFiles(
            exeBase, gameDirOverride, typePath, scriptName, jointOffZ, &newLen, &newFrontZ, &newBackZ);
        if (!repaired) {
            method = "live_mesh";
            repaired = TryRepairVehicleJointViaLiveEngineMesh(
                exeBase, world, vehType, jointOffZ, &newLen, &newFrontZ, &newBackZ);
        }
        if (repaired && WriteRepairedVehicleJointDimsSeh(vehType, newLen, newFrontZ, newBackZ)) {
            ++repairedCount;
            DiagLog_Printf("VEH_BUY",
                           "Sanitized joint bbox [%s] #%zu '%s' (path='%s'): len=%.4f->%.4f frontZ=%.4f backZ=%.4f",
                           method, idx,
                           scriptName[0] ? scriptName : "<unnamed>",
                           typePath[0] ? typePath : "<empty>",
                           prevLen, newLen, newFrontZ, newBackZ);
        }
    }
    return repairedCount;
}

int Purchase_SanitizeVehicleTypeJointBboxes(BYTE* exeBase)
{
    return Purchase_SanitizeVehicleTypeJointBboxesForDir(exeBase, nullptr);
}

const char* Purchase_FormatWindowCurrency(unsigned kind, double rubles, double dollars, double* outAmount)
{
    const bool isUsd = (kind == 1u) || (kind != 2u && dollars > 0.0 && rubles <= 0.0);
    if (outAmount) {
        *outAmount = isUsd ? dollars : rubles;
    }
    return isUsd ? "USD" : "RUB";
}

static void NotifyLocalPurchaseRefusedToast(const char* why)
{
    if (!why || !why[0]) return;
    static ULONGLONG s_lastRefuseToastMs = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - s_lastRefuseToastMs < 1200ULL) {
        return;
    }
    s_lastRefuseToastMs = now;

    const char* msg = nullptr;
    if (strstr(why, "customs house full") != nullptr) {
        msg = Tr("Покупка отклонена: таможня заполнена или не подходит по габаритам",
                 "Purchase refused: customs house is full or cannot fit vehicle");
    } else if (strstr(why, "no customs house") != nullptr) {
        msg = Tr("Покупка отклонена: не выбрана доступная таможня",
                 "Purchase refused: no reachable customs house available");
    } else if (strstr(why, "depot full") != nullptr || strstr(why, "no slot") != nullptr) {
        msg = Tr("Покупка отклонена: в депо/здании нет свободных мест",
                 "Purchase refused: depot/building has no free slots");
    } else if (strstr(why, "money") != nullptr) {
        msg = Tr("Покупка отклонена: недостаточно средств",
                 "Purchase refused: insufficient funds");
    } else if (strstr(why, "not available") != nullptr || strstr(why, "banned") != nullptr) {
        msg = Tr("Покупка отклонена: техника сейчас недоступна для покупки",
                 "Purchase refused: vehicle is not available for purchase");
    } else if (strstr(why, "licence") != nullptr) {
        msg = Tr("Покупка отклонена: условие лицензии не выполнено",
                 "Purchase refused: licence requirement not met");
    } else {
        msg = Tr("Покупка техники отклонена проверкой синхронизации",
                 "Vehicle purchase was refused by co-op validation");
    }
    TwoStates_AddToast(msg, 3);
}

// ---------------------------------------------------------------------------
// Identities the same on every PC
// ---------------------------------------------------------------------------
//
// In lockstep the building list is the same on every PC: a building travels as
// its place in the list and its id (+0).

using BuildingRef = PurchaseBuildingRef;

static BuildingRef RefOf(BYTE* world, BYTE* building)
{
    BuildingRef r = { -1, 0 };
    if (!building) return r;
    BYTE** begin = *(BYTE***)(world + BUILDINGS_OFFSET);
    BYTE** end = *(BYTE***)(world + BUILDINGS_OFFSET + 8);
    for (BYTE** it = begin; it && it < end; ++it) {
        if (*it == building) {
            r.place = (int)(it - begin);
            r.id = *(int*)building;
            break;
        }
    }
    return r;
}

static BYTE* BuildingAt(BYTE* world, const BuildingRef& r)
{
    if (r.place < 0) return nullptr;
    BYTE** begin = *(BYTE***)(world + BUILDINGS_OFFSET);
    BYTE** end = *(BYTE***)(world + BUILDINGS_OFFSET + 8);
    if (!begin || begin + r.place >= end) return nullptr;
    BYTE* b = begin[r.place];
    return b && *(int*)b == r.id ? b : nullptr;
}

void NormalizeVehicleScriptName(const char* src, char* out, size_t outSize)
{
    Ref_NormalizeVehicleScriptName(src, out, outSize);
}

BYTE* Purchase_FindVehicleTypeByScriptName(BYTE* world, const char* scriptName)
{
    return Ref_FindVehicleTypeByScriptName(world, scriptName);
}

static BYTE* TypeAt(BYTE* world, unsigned index)
{
    (void)world;
    U64 p = 0;
    if (!Ref_DefPtrAt(2, index, p)) return nullptr;
    return (BYTE*)p;
}

// FNV of the type's name (+0x200) up to its end: the buffer after the name
// holds whatever each PC's heap had there.
static unsigned TypeCheck(BYTE* type)
{
    unsigned h = 2166136261u;
    for (int i = 0; i < 64 && type[0x200 + i]; i++) {
        h ^= type[0x200 + i];
        h *= 16777619u;
    }
    return h | 1u;
}

// The type at the index, or the one with the same name elsewhere in this PC's list.
static BYTE* TypeFor(BYTE* world, unsigned index, unsigned check, const char* scriptName = nullptr)
{
    if (scriptName && scriptName[0]) {
        BYTE* match = Purchase_FindVehicleTypeByScriptName(world, scriptName);
        if (match) return match;
    }
    BYTE* type = TypeAt(world, index);
    if (type && TypeCheck(type) == check) return type;
    BYTE* begin = nullptr;
    BYTE* end = nullptr;
    if (!SafeReadPod(world + TYPES_OFFSET, &begin) ||
        !SafeReadPod(world + TYPES_OFFSET + 8, &end) ||
        !begin || end <= begin) return nullptr;

    for (BYTE* t = begin; t + TYPE_STRIDE <= end; t += TYPE_STRIDE) {
        if (TypeCheck(t) == check) return t;
    }
    return nullptr;
}

// The used-vehicle market's list for a type: categories 1, 4, 6 and 8/10, the
// second five when the type's +85bc is above zero; others have none.
static unsigned UsedListOffset(unsigned cat, bool second)
{
    if (cat == 1) return second ? 0x60 : 0x00;
    if (cat == 4) return second ? 0x78 : 0x18;
    if (cat == 6) return second ? 0x90 : 0x30;
    if (cat == 8 || cat == 10) return second ? 0xA8 : 0x48;
    return 0xFFFFFFFFu;
}

// The first record of the type in this PC's market (as the window finds it).
static bool UsedFind(BYTE* world, BYTE* type, double* age, double* age2)
{
    *age = *age2 = 0;
    BYTE* market = *(BYTE**)(world + MARKET_OFFSET);
    if (!market) return false;
    unsigned off = UsedListOffset(*(unsigned*)(type + 0x2B8), *(int*)(type + 0x860C) > 0);
    if (off == 0xFFFFFFFFu) return false;
    BYTE* it = *(BYTE**)(market + off);
    BYTE* end = *(BYTE**)(market + off + 8);
    for (; it && it < end; it += USED_RECORD) {
        if (*(BYTE**)it != type) continue;
        *age = *(double*)(it + 8);
        *age2 = *(double*)(it + 16);
        return true;
    }
    return false;
}

static BYTE* ResourceAt(BYTE* world, int idx)
{
    if (idx < 0) return nullptr;
    BYTE* cbeg = *(BYTE**)(world + 0xC350);
    BYTE* cend = *(BYTE**)(world + 0xC358);
    if (!cbeg || cend <= cbeg || (size_t)idx >= (size_t)(cend - cbeg) / 0x380) return nullptr;
    return cbeg + (size_t)idx * 0x380;
}

// ---------------------------------------------------------------------------
// The command
// ---------------------------------------------------------------------------

static bool Finite(double v)
{
    return isfinite(v) && v >= 0 && v < 1e15;
}

// A type's variant and its trailers' types' variants (type +7c08, 0x110 each, type at +100).
static bool ReadVariants(BYTE* type, PurchaseMsg& m)
{
    m.variant = *(int*)(type + 0x6674);
    BYTE* v = *(BYTE**)(type + 0x7C58);
    BYTE* e = *(BYTE**)(type + 0x7C60);
    if (m.variant < 0 || m.variant >= VARIANT_COUNT || e < v || (e - v) % 0x110) return false;
    unsigned n = v ? (unsigned)((e - v) / 0x110) : 0;
    if (n > MAX_TRAILERS) return false;
    for (unsigned i = 0; i < n; i++) {
        BYTE* t = *(BYTE**)(v + i * 0x110 + 0x100);
        if (!t) return false;
        int x = *(int*)(t + 0x6674);
        if (x < 0 || x >= VARIANT_COUNT) return false;
        m.trailerVariant[i] = x;
    }
    m.trailers = n;
    return true;
}

static bool WriteVariants(BYTE* type, const PurchaseMsg& m)
{
    BYTE* v = *(BYTE**)(type + 0x7C58);
    BYTE* e = *(BYTE**)(type + 0x7C60);
    if (e < v || (v ? (unsigned)((e - v) / 0x110) : 0) != m.trailers) return false;
    *(int*)(type + 0x6674) = m.variant;
    for (unsigned i = 0; i < m.trailers; i++) *(int*)(*(BYTE**)(v + i * 0x110 + 0x100) + 0x6674) = m.trailerVariant[i];
    return true;
}

// The press: "pass" (not a purchase), "take" (made a command), or a refusal.
enum PressOutcome { PRESS_PASS, PRESS_TAKE, PRESS_REFUSE };

static PressOutcome CaptureAutoReplace(BYTE* world, BYTE* window, BYTE* type, PurchaseMsg& m, const char** why)
{
    BYTE* types = *(BYTE**)(world + TYPES_OFFSET);
    BYTE* typesEnd = *(BYTE**)(world + TYPES_OFFSET + 8);
    if (!types || !type || type < types || type >= typesEnd || (type - types) % TYPE_STRIDE) {
        *why = "type";
        return PRESS_REFUSE;
    }
    BYTE* targetEntry = *(BYTE**)(window + 0x240);
    BYTE* targetType = targetEntry ? *(BYTE**)targetEntry : nullptr;
    m.kind = 0xB;
    m.typeIndex = (unsigned)((type - types) / TYPE_STRIDE);
    m.typeCheck = TypeCheck(type);
    Ref_ReadVehicleTypeScriptName((U64)type, m.scriptName, sizeof(m.scriptName));
    if (targetType && types && targetType >= types && targetType < typesEnd && ((targetType - types) % TYPE_STRIDE) == 0) {
        m.resIndex = (int)((targetType - types) / TYPE_STRIDE);
        m.targetTypeCheck = TypeCheck(targetType);
        Ref_ReadVehicleTypeScriptName((U64)targetType, m.targetScriptName, sizeof(m.targetScriptName));
    } else {
        m.resIndex = -1;
    }
    return PRESS_TAKE;
}

static void CaptureContainerResource(BYTE* world, const CONTEXT* c, PurchaseMsg& m)
{
    int row = c->Rsp ? *(int*)(c->Rsp + 0x7C) : -1;
    BYTE** rbeg = *(BYTE***)(world + 0x12928);
    BYTE** rend = *(BYTE***)(world + 0x12930);
    if (row >= 0 && rbeg && row < (int)(rend - rbeg)) {
        BYTE* res = rbeg[row];
        BYTE* cbeg = *(BYTE**)(world + 0xC350);
        BYTE* cend = *(BYTE**)(world + 0xC358);
        if (res && cbeg && res >= cbeg && res < cend && (res - cbeg) % 0x380 == 0)
            m.resIndex = (int)((res - cbeg) / 0x380);
    }
}

static PressOutcome Capture(const CONTEXT* c, PurchaseMsg& m, const char** why, BYTE** outType = nullptr)
{
    BYTE* world = g_exeBase + WORLD_RVA;
    memset(&m, 0, sizeof(m));
    m.resIndex = -1;
    *why = "";
    if (outType) *outType = nullptr;
    if (!c) {
        *why = "registers";
        return PRESS_REFUSE;
    }
    __try {
        // SOVIET64.exe v1.2.0.9 (0x84D720 @ BUY_PRESS_SITE 0x852B02):
        //   r14         = world (0x84D7C5)
        //   [rsp+0x68]  = purchase window (fallback rsi at 0x8526F6..0x852B30)
        //   [rsp+0x70]  = vehicle/item type (fallback r12 at 0x852623)
        //   bl          = disabled/blocked flag (0x852B1F)
        //   xmm9 / xmm10 = rubles / dollars (double, 0x852D19 / 0x852D07)
        //   xmm8        = avail float (0x852C6A)
        //   [rsp+0x7C]  = container resource row (int, 0x852DF1)
        BYTE* window = c->Rsp ? *(BYTE**)(c->Rsp + 0x68) : (BYTE*)c->Rsi;
        BYTE* type = c->Rsp ? *(BYTE**)(c->Rsp + 0x70) : (BYTE*)c->R12;
        if ((BYTE*)c->R14 != world || !window) {
            *why = "registers";
            return PRESS_REFUSE;
        }
        unsigned char hover = window[0x20];
        unsigned kind = *(unsigned*)(window + 0x23C);
        unsigned target = *(unsigned*)(window + 0x248);
        BYTE* depot = *(BYTE**)(window + 0x240);
        if (!hover || (c->Rbx & 0xFF)) return PRESS_PASS; // not on the Buy button
        // Catalog browsers (9/10) and selection modes (0xc/0xd add a type to a stop half)
        // are not vehicle/blueprint purchases.
        if (kind == 9 || kind == 10 || kind == 0xC || kind == 0xD) return PRESS_PASS;
        if (kind == 0xB) {
            PressOutcome ar = CaptureAutoReplace(world, window, type, m, why);
            if (ar == PRESS_TAKE && outType) *outType = type;
            return ar;
        }
        if (kind != 1 && kind != 2 && kind != 5 && kind != 6 && kind != 7) {
            *why = "window kind";
            return PRESS_REFUSE;
        }
        if (target != 0 && !(target == USED_TARGET && (kind == 1 || kind == 2))) {
            *why = "target kind";
            return PRESS_REFUSE;
        }
        if (!depot) {
            *why = "no depot";
            return PRESS_REFUSE;
        }
        BYTE* types = *(BYTE**)(world + TYPES_OFFSET);
        BYTE* typesEnd = *(BYTE**)(world + TYPES_OFFSET + 8);
        if (!types || type < types || type >= typesEnd || (type - types) % TYPE_STRIDE) {
            *why = "type";
            return PRESS_REFUSE;
        }
        double dollars, rubles;
        float avail;
        memcpy(&rubles, &c->Xmm9, 8);
        memcpy(&dollars, &c->Xmm10, 8);
        memcpy(&avail, &c->Xmm8, 4);
        const bool checkAvail = (kind == 1 || kind == 2);
        if (!Finite(dollars) || !Finite(rubles) || (checkAvail && !isfinite(avail))) {
            Logf("republicmp  PURCHASE: refused prices (kind=%u rub=%.6g usd=%.6g avail=%.6g)",
                 kind, rubles, dollars, avail);
            *why = "prices";
            return PRESS_REFUSE;
        }
        // The customs-house refill works on the root window (parents through +0x6c8).
        BYTE* root = window;
        for (int i = 0; i < 16; i++) {
            BYTE* up = *(BYTE**)(root + WINDOW_PARENT_OFFSET);
            if (!up) break;
            root = up;
        }
        m.kind = kind;
        m.typeIndex = (unsigned)((type - types) / TYPE_STRIDE);
        m.typeCheck = TypeCheck(type);
        Ref_ReadVehicleTypeScriptName((U64)type, m.scriptName, sizeof(m.scriptName));
        m.refill = window[0x2B8] ? 1 : 0;
        m.depot = RefOf(world, depot);
        BYTE* rubCust = *(BYTE**)(root + 0x2C0);
        if (!rubCust) rubCust = *(BYTE**)(window + 0x2C0);
        BYTE* usdCust = *(BYTE**)(root + 0x2C8);
        if (!usdCust) usdCust = *(BYTE**)(window + 0x2C8);
        m.customsRub = RefOf(world, rubCust);
        m.customsUsd = RefOf(world, usdCust);
        m.rubles = rubles;
        m.dollars = dollars;
        m.avail = checkAvail ? avail : 0.0f;
        if (*(unsigned*)(type + 0x2B8) == 9) CaptureContainerResource(world, c, m);
        if (m.depot.place < 0) {
            *why = "depot not in the building list";
            return PRESS_REFUSE;
        }
        if (!ReadVariants(type, m)) {
            *why = "variants";
            return PRESS_REFUSE;
        }
        if (target == USED_TARGET) {
            m.used = 1;
            UsedFind(world, type, &m.usedAge, &m.usedAge2);
        }
        if (outType) *outType = type;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *why = "fault";
        return PRESS_REFUSE;
    }
    return PRESS_TAKE;
}

static void NotifyVehicleDlcBlocked()
{
    static ULONGLONG s_lastVehToastMs = 0;
    ULONGLONG now = GetTickCount64();
    if (now - s_lastVehToastMs >= 1500) {
        s_lastVehToastMs = now;
        TwoStates_AddToast(Tr("★ ТРАНСПОРТ ИЗ НЕУСТАНОВЛЕННОГО DLC ЗАБЛОКИРОВАН В КООПЕРАТИВЕ ★",
                              "★ VEHICLE FROM UNINSTALLED DLC BLOCKED IN CO-OP ★"), 3);
    }
    InterlockedIncrement64((volatile LONG64*)&g_vehDiag.purchasesBlockedDlc);
}

bool Purchase_OnPress(bool pressed, const CONTEXT* caller)
{
    if (!pressed) return pressed;
    if (caller && g_exeBase && caller->Rip == (DWORD64)(g_exeBase + PRESS_RETURN_RVA)) {
        (void)Purchase_SanitizeVehicleTypeJointBboxes(g_exeBase);
    }
    if (!Commands_TakeUi()) return pressed;
    if (!caller || caller->Rip != (DWORD64)(g_exeBase + PRESS_RETURN_RVA)) return pressed;
    PurchaseMsg m;
    const char* why = "";
    BYTE* capturedType = nullptr;
    PressOutcome o = Capture(caller, m, &why, &capturedType);
    if (o == PRESS_PASS) return pressed;
    if (o == PRESS_TAKE && !RoutinesOk()) {
        o = PRESS_REFUSE;
        why = "game routines differ";
    }
    if (o == PRESS_TAKE) {
        InterlockedIncrement64((volatile LONG64*)&g_vehDiag.purchasesAttempted);
        const void* vehType = capturedType;
        if (!Purchase_CheckVehicleDlcAllowed(vehType)) {
            NotifyVehicleDlcBlocked();
            return false;
        }
        if (!Purchase_CheckVehicleModAllowed(vehType)) {
            InterlockedIncrement64((volatile LONG64*)&g_vehDiag.purchasesBlockedMod);
            return false;
        }
        if (m.kind == 0xB) {
            BYTE* targetType = (m.resIndex >= 0) ? TypeAt(g_exeBase + WORLD_RVA, (unsigned)m.resIndex) : nullptr;
            if (targetType && !Purchase_CheckVehicleDlcAllowed(targetType)) {
                NotifyVehicleDlcBlocked();
                return false;
            }
            if (targetType && !Purchase_CheckVehicleModAllowed(targetType)) {
                InterlockedIncrement64((volatile LONG64*)&g_vehDiag.purchasesBlockedMod);
                return false;
            }
            Commands_Submit(LS_CMD_PURCHASE, &m, sizeof(m));
            DiagLog_Printf("VEH_REP", "Auto-Replace Submitted: Script='%s' | NetIdx=%u | Target='%s' (Idx=%d)",
                           m.scriptName, m.typeIndex, m.targetScriptName, m.resIndex);
            return false;
        }
        __try {
            BYTE* depot = BuildingAt(g_exeBase + WORLD_RVA, m.depot);
            if (depot) {
                float x = *(float*)(depot + 0x350), z = *(float*)(depot + 0x358);
                if (!TwoStates_CheckBuildingControlAllowed(m.depot.id, x, z, Tr("покупка техники/лицензии в чужом здании", "buying vehicle/licence in a foreign building")))
                    return false;

                unsigned cat = vehType ? *(const unsigned*)((const char*)vehType + 0x2B8) : 0;
                char originBuf[32] = {};
                int stateOwner = TwoStates_GetBuildingOwner(m.depot.id, x, z);
                double loggedCost = 0.0;
                const char* loggedCurr = Purchase_FormatWindowCurrency(m.kind, m.rubles, m.dollars, &loggedCost);
                DiagLog_Printf("VEH_BUY", "Purchase Submitted: Category=%s | Script='%s' | Origin=%s | LocalIdx=%u (Check=0x%08X) | Depot=#%d(id=%d, x=%.1f, z=%.1f) | Cost=%.0f %s | Owner=State%d | Status=ALLOWED",
                               VehicleCategoryName(cat), m.scriptName, DetectVehicleOrigin(m.scriptName, vehType, originBuf, sizeof(originBuf)),
                               m.typeIndex, m.typeCheck, m.depot.place, m.depot.id, x, z,
                               loggedCost, loggedCurr,
                               stateOwner);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (o == PRESS_REFUSE) {
        Logf("republicmp  PURCHASE: a purchase was refused in lockstep (%s)", why);
        NotifyLocalPurchaseRefusedToast(why);
        return false;
    }
    Commands_Submit(LS_CMD_PURCHASE, &m, sizeof(m));
    return false;
}

static bool BuildAutoReplaceClearMsg(BYTE* targetType, PurchaseMsg* outMsg)
{
    if (!g_exeBase || !targetType || !outMsg) return false;
    memset(outMsg, 0, sizeof(*outMsg));
    outMsg->resIndex = -1;
    BYTE* world = g_exeBase + WORLD_RVA;
    bool ok = false;
    __try {
        BYTE* types = *(BYTE**)(world + TYPES_OFFSET);
        BYTE* typesEnd = *(BYTE**)(world + TYPES_OFFSET + 8);
        if (types && typesEnd > types && targetType >= types && targetType < typesEnd &&
            ((targetType - types) % TYPE_STRIDE) == 0)
        {
            outMsg->kind = 0xB;
            outMsg->used = 2;
            outMsg->typeIndex = (unsigned)((targetType - types) / TYPE_STRIDE);
            outMsg->typeCheck = TypeCheck(targetType);
            Ref_ReadVehicleTypeScriptName((U64)targetType, outMsg->scriptName, sizeof(outMsg->scriptName));
            ok = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    return ok;
}

bool Purchase_SubmitAutoReplaceClear(BYTE* targetType)
{
    PurchaseMsg m = {};
    if (!BuildAutoReplaceClearMsg(targetType, &m)) {
        Logf("republicmp  PURCHASE: auto-replace clear refused (invalid target vehicle type)");
        return false;
    }
    if (!Purchase_CheckVehicleDlcAllowed(targetType)) {
        InterlockedIncrement64((volatile LONG64*)&g_vehDiag.purchasesBlockedDlc);
        Logf("republicmp  PURCHASE: auto-replace clear refused (target DLC not allowed in session)");
        return false;
    }
    if (!Purchase_CheckVehicleModAllowed(targetType)) {
        InterlockedIncrement64((volatile LONG64*)&g_vehDiag.purchasesBlockedMod);
        Logf("republicmp  PURCHASE: auto-replace clear refused (target mod not allowed in session)");
        return false;
    }
    Commands_Submit(LS_CMD_PURCHASE, &m, sizeof(m));
    DiagLog_Printf("VEH_REP", "Auto-Replace Clear Submitted: Script='%s' | TargetIdx=%u",
                   m.scriptName, m.typeIndex);
    return true;
}

// ---------------------------------------------------------------------------
// The replay (every PC, at the boundary)
// ---------------------------------------------------------------------------

static bool Banned(BYTE* world, unsigned kind, unsigned cat)
{
    auto flag = [&](unsigned o) { return world[o] != 0; };
    if (kind == 2) {
        if (cat - 1 <= 1) return !flag(0x1375F);
        if (cat - 3 <= 2) return !flag(0x13761);
        if (cat == 6) return !flag(0x13763);
        if (cat == 7) return !flag(0x13766);
        if (cat == 8 || cat == 10) return !flag(0x13765);
        return false;
    }
    if (kind == 1) {
        if (cat - 1 <= 1) return !flag(0x1375E);
        if (cat - 3 <= 2) return !flag(0x13760);
        if (cat == 6) return !flag(0x13762);
        if (cat == 7) return !flag(0x13767);
        if (cat == 8 || cat == 10) return !flag(0x13764);
    }
    return false;
}

static bool CanPay(BYTE* world, double rubles, double dollars)
{
    if (*(int*)(world + FREE_OFFSET)) return true;
    if (rubles > *(double*)(world + RUBLES_OFFSET) && rubles > 0) return false;
    if (dollars > *(double*)(world + DOLLARS_OFFSET) && dollars > 0) return false;
    return true;
}

static void Pay(BYTE* world, double rubles, double dollars, BYTE* type = nullptr, BYTE* res = nullptr)
{
    if (!*(int*)(world + FREE_OFFSET)) {
        *(double*)(world + RUBLES_OFFSET) -= rubles;
        *(double*)(world + DOLLARS_OFFSET) -= dollars;
    }
    if (type && *(unsigned*)(type + 0x2B8) == 9 && res) {
        typedef void (*LedgerFn)(BYTE* world, void* row, BYTE* acct, float avail, unsigned char b5, float mult, unsigned char b7);
        LedgerFn ledger = (LedgerFn)(g_exeBase + 0x31C090);
        float amount = *(float*)(res + ((__int64)*(int*)(type + 0x8650) << 5) + 0xCC) * *(float*)(type + 0x8654);
        struct {
            BYTE* res;
            float amount;
            unsigned zero;
        } lrow = { res, amount, 0 };
        if (dollars != 0.0) ledger(world, &lrow, world + 0x113D0, 0.0f, 0, 1.0f, 0);
        if (rubles != 0.0) ledger(world, &lrow, world + 0x11400, 0.0f, 0, 1.0f, 0);
        return;
    }
    float& tr = *(float*)(world + TOTAL_RUBLES_OFFSET);
    tr = (float)((double)tr + rubles);
    float& td = *(float*)(world + TOTAL_DOLLARS_OFFSET);
    td = (float)((double)td + dollars);
}

// Kinds 5/6 (licence) and 7 (a factory's blueprint).
static const char* ReplayBlueprint(BYTE* world, const PurchaseMsg& m, BYTE* type, BYTE* depot, int campaign)
{
    bool licence = m.kind != 7;
    BYTE* btype = nullptr;
    if (!licence) {
        btype = *(BYTE**)(depot + 0x318);
        if (!btype) return "not carried (factory)";
    }
    if (licence && type[VEH_TYPE_HAS_LICENCE_OFFSET]) return "refused (licence held)";
    if (!licence && *(const unsigned*)(type + VEH_TYPE_CATEGORY_OFFSET) != 9 && !type[VEH_TYPE_HAS_LICENCE_OFFSET]) {
        return "refused (licence not held)";
    }
    if (!Purchase_CheckVehicleDlcAllowed(type)) return "refused (DLC not allowed in session)";
    if (!Purchase_CheckVehicleModAllowed(type)) return "refused (mod not allowed in session)";
    bool fail = !CanPay(world, m.rubles, m.dollars);
    if (campaign != -1) fail = ((CampaignFn)(g_exeBase + 0x64FA50))(world, depot, type + 0x200) != 0;
    if (fail) return "refused (money or campaign)";
    Pay(world, m.rubles, m.dollars, type, ResourceAt(world, m.resIndex));
    if (licence) {
        type[VEH_TYPE_HAS_LICENCE_OFFSET] = 1;
        TwoStates_NotifyVehicleLicenseChanged(world);
        if (campaign != -1 && !strcmp((const char*)(world + 0x13400), "BuyVehicle")) world[0x13709] = 1;
        return nullptr;
    }
    int def = *(int*)(type + 0x6674);
    RandomIntFn random = *(RandomIntFn*)(g_exeBase + RANDOM_INT_IMPORT);
    auto draw = [&]() { return depot[0x1271] ? random(*(int*)(type + 0x6670)) : def; };
    LoadTypeFn loadType = (LoadTypeFn)(g_exeBase + 0x409EB0);
    LoadMaterialFn loadMaterial = (LoadMaterialFn)(g_exeBase + 0x409930);
    if (*(BYTE**)(depot + 0x11C8) && *(int*)(btype + 0x368) == 0x28) {
        BYTE* vec = depot + 0x11D8;
        BYTE*& end = *(BYTE**)(vec + 8);
        if (end - *(BYTE**)vec >= 0x10 && *(int*)(end - 8) == def && *(BYTE**)(end - 0x10) == type) {
            ++*(int*)(end - 4);
        } else {
            int variant = draw();
            if (end == *(BYTE**)(vec + 0x10)) ((GrowFn)(g_exeBase + 0x0E42F0))(vec);
            BYTE* e = end;
            if (e) {
                *(BYTE**)e = type;
                *(int*)(e + 8) = variant;
                *(int*)(e + 12) = 1;
            }
            end += 0x10;
            loadType(world, type);
            loadMaterial(world, type, (unsigned)def);
        }
    } else {
        *(int*)(depot + 0xFC0) = 0;
        *(BYTE**)(depot + 0x11C8) = type;
        *(int*)(depot + 0x11D0) = draw();
        loadType(world, type);
        loadMaterial(world, type, (unsigned)*(int*)(type + 0x6674));
    }
    if (campaign != -1 && !strcmp((const char*)(world + 0x13400), "BuildVehicle") &&
        !strcmp((const char*)(type + 0x200), (const char*)(world + 0x1336C)))
        world[0x13709] = 1;
    return nullptr;
}

static BYTE* LastVehicle(BYTE* world)
{
    BYTE** b = *(BYTE***)(world + VEHICLES_OFFSET);
    BYTE** e = *(BYTE***)(world + VEHICLES_OFFSET + 8);
    return e > b ? e[-1] : nullptr;
}

static void ApplyUsedMarketStep(BYTE* market, BYTE* type, const PurchaseMsg& m, BYTE* v)
{
    alignas(8) BYTE rec[USED_RECORD] = {};
    memcpy(rec, &type, 8);
    memcpy(rec + 8, &m.usedAge, 8);
    memcpy(rec + 16, &m.usedAge2, 8);
    ((UsedRemoveFn)(g_exeBase + 0x68A0B0))(market, type);
    ((UsedApplyFn)(g_exeBase + 0x688650))(rec, v);
}

static void RegisterPurchasedVehicleOwnerIfTwoStates(const BYTE* veh)
{
    if (!veh || !TwoStates_IsActive()) return;
    int owner = TwoStates_GetCommandOwner();
    if (owner != 1 && owner != 2) owner = TwoStates_LocalState();
    if (owner != 1 && owner != 2) return;
    TwoStates_RegisterVehiclePtrOwner(veh, owner);
}

void Purchase_RegisterSpawnedVehicleOwnerForTest(const BYTE* veh)
{
    RegisterPurchasedVehicleOwnerIfTwoStates(veh);
}

static void ResetConstructionOfficeDispatchCooldown(BYTE* depot, unsigned dkind)
{
    if (!depot) return;
    // Category 0x0C = Road Construction Office, 0x0E = Rail Construction Office (BUILDING::TYPE+0x368).
    // Normalize +0xFC4 dispatch cooldown to 0 on purchase so Host and Client evaluate post-purchase
    // CO dispatch on the exact same simulation tick in Mode=0 and Mode=1.
    if (dkind == 0x0Cu || dkind == 0x0Eu) {
        (void)SafeWritePod(depot + BLD_CO_DISPATCH_COOLDOWN_OFFSET, 0.0f);
    }
}

static void SpawnTrailersInSlot(BYTE* world, BYTE* type, BYTE* depot, BYTE* leadVehicle, __int64 trailers, unsigned slot)
{
    CreateFn create = (CreateFn)(g_exeBase + 0x403E60);
    CoupleFn couple = (CoupleFn)(g_exeBase + 0x420960);
    const unsigned __int64 minusOne = 0xFFFFFFFFu;
    for (__int64 i = 1; i <= trailers; i++) {
        BYTE* t = *(BYTE**)(type + 0x7C58) + (i - 1) * 0x110;
        BYTE* tv = create(world, *(BYTE**)(t + 0x100), depot, 1, (unsigned)i, t[0x108], 0, slot, 0, 1, 0);
        if (!tv) tv = LastVehicle(world);
        RegisterPurchasedVehicleOwnerIfTwoStates(tv);
        couple(world, leadVehicle, tv, minusOne, 0, 1, 0);
    }
}

static void PlaceRealisticVehicleAtBorder(BYTE* world, const PurchaseMsg& m, BYTE* depot, BYTE* v, unsigned vcat)
{
    PushFn push = (PushFn)(g_exeBase + 0x054960);
    struct Vec3 { float x, y, z; };
    struct Vec2 { float x, z; };
    typedef Vec3* (*GetBldPosFn)(BYTE* bld320, Vec3* out);
    typedef Vec3* (*FindBorderFn)(BYTE* world, Vec3* out, const Vec3* depotPos, int kind, unsigned char usd);
    typedef Vec2* (*Vec3To2Fn)(Vec2* out, const Vec3* in);
    typedef void (*PlaceAtBorderFn)(BYTE* v, const Vec2* pos2, float a3, int a4, float y, float a6);
    typedef void (*InitBorderFn)(BYTE* v);
    typedef void (*PushVec3Fn)(BYTE* vec, const Vec3* p);
    typedef void (*SendToDepotFn)(BYTE* v, BYTE* depot);
    typedef void (*StartBorderMoveFn)(BYTE* v, int a2, int a3, int a4);
    Vec3 depotPos = {}, borderPos = {};
    (*(GetBldPosFn*)(g_exeBase + 0x8B1858))(depot + 0x320, &depotPos);
    ((FindBorderFn)(g_exeBase + 0x44FC90))(world, &borderPos, &depotPos, 0xA, m.kind == 2 ? 1 : 0);
    if (vcat == 8 || vcat == 10) *(int*)(v + 0x1A9C) = 2;
    Vec2 pos2 = {};
    (*(Vec3To2Fn*)(g_exeBase + 0x8B1010))(&pos2, &borderPos);
    ((PlaceAtBorderFn)(g_exeBase + 0x6E18C0))(v, &pos2, 0.0f, 0, borderPos.y, 0.0f);
    ((InitBorderFn)(g_exeBase + 0x6E11E0))(v);
    if (vcat == 6) {
        *(int*)(v + 0x182C) = (m.kind == 2) ? -1 : -2;
        *(float*)(v + 0x1B94) = *(float*)(*(BYTE**)(v + 0x1748) + 0x7AA8);
    } else {
        ((PushVec3Fn)(g_exeBase + 0x320D0))(v + 0x738, &depotPos);
        if (vcat == 8) {
            BYTE* nullPtr = nullptr;
            push(v + 0x6A0, &nullPtr);
            push(v + 0x6A0, &nullPtr);
        }
    }
    ((SendToDepotFn)(g_exeBase + 0x6EB0C0))(v, depot);
    ((StartBorderMoveFn)(g_exeBase + 0x6ECF00))(v, 0, 0, 0);
}

static void RouteRealisticVehicleDelivery(BYTE* world, const PurchaseMsg& m, BYTE* depot, BYTE* customs, int slot, BYTE* v)
{
    PushFn push = (PushFn)(g_exeBase + 0x054960);
    AddToSlotFn addToSlot = (AddToSlotFn)(g_exeBase + 0x003430);
    unsigned vcat = *(unsigned*)(*(BYTE**)(v + 0x1748) + 0x2B8);
    if (vcat == 1 || vcat - 4 <= 1) {
        push(customs + 0xC70, &v);
        if (vcat == 4 || vcat == 5) {
            BYTE** a = *(BYTE***)(v + 0x3A0);
            BYTE** e = *(BYTE***)(v + 0x3A8);
            for (; a && a < e; ++a) push(customs + 0xC70, a);
        }
        *(int*)(v + 0x182C) = slot + 2;
        *(BYTE**)(v + 0x4F0) = *(BYTE**)(v + 0x4F8) = customs;
        *(BYTE**)(v + 0x600) = depot;
        BYTE* customsSlotList = *(BYTE**)(*(BYTE**)(customs + 0x970) + (__int64)slot * 0xE0 + 0xC0);
        addToSlot(customsSlotList, v);
    } else if (vcat == 6 || vcat == 8 || vcat == 10) {
        PlaceRealisticVehicleAtBorder(world, m, depot, v, vcat);
    }
}

static const char* ValidateVehiclePurchase(BYTE* world, const PurchaseMsg& m, BYTE* type, BYTE* depot,
                                           bool realistic, bool customsDepot, unsigned cat, BYTE* win,
                                           BYTE* customs, int campaign, int& slot, BYTE*& market)
{
    SlotFn slotOf = (SlotFn)(g_exeBase + 0x4033A0);
    if (m.used) {
        market = *(BYTE**)(world + MARKET_OFFSET);
        if (!market) return "not carried (no used market)";
        if (!customsDepot && realistic && (cat == 1 || cat - 4 <= 1) && !customs) return "not carried (used, no customs house)";
    }
    const char* fail = nullptr;
    if (!slotOf(world, depot, type, 0, &slot)) fail = "refused (depot full)";
    if (!m.used && realistic && (cat == 1 || cat - 4 <= 1) && !customsDepot) {
        if (!*(BYTE**)(win + 0x2C0) && !*(BYTE**)(win + 0x2C8)) {
            if (!fail) fail = "refused (no customs house)";
        } else if (m.avail >= *(float*)(type + 0x8674)) {
            if (!fail) fail = "refused (not available)";
        } else if (!fail && (!customs || !slotOf(world, customs, type, 0, &slot) || slot < 0)) {
            fail = "refused (customs house full)";
        }
    }
    if (!CanPay(world, m.rubles, m.dollars) && !fail) fail = "refused (money)";
    if (!Purchase_CheckVehicleDlcAllowed(type)) return "refused (DLC not allowed in session)";
    if (!Purchase_CheckVehicleModAllowed(type)) return "refused (mod not allowed in session)";
    if (campaign != -1) fail = ((CampaignFn)(g_exeBase + 0x64FA50))(world, depot, type + 0x200) ? "refused (campaign)" : nullptr;
    if (fail) return fail;
    if (Banned(world, m.kind, cat)) return "refused (banned)";
    return nullptr;
}

const char* Purchase_SelectSoundKey(unsigned kind, unsigned cat, bool isElectricRail,
                                    bool isPropPlane, bool isTramTagged)
{
    if (kind == 0xBu || kind == 0xCu || kind == 0xDu) {
        return "gui_click";
    }
    switch (cat) {
    case 6:  return "building_purchase_vehicle_ship";
    case 7:  return "building_purchase_vehicle_cableway";
    case 10: return "building_purchase_vehicle_helicopter";
    case 8:  return isPropPlane ? "building_purchase_vehicle_plane_prop"
                                : "building_purchase_vehicle_plane_jet";
    case 4:
    case 5:  return isElectricRail ? "building_purchase_vehicle_train_electric"
                                   : "building_purchase_vehicle_train_diesel";
    case 3:  return "building_purchase_vehicle_train_tram";
    default: return isTramTagged ? "building_purchase_vehicle_train_diesel"
                                 : "purchase_vehicle";
    }
}

static int FindTagIdFallback(const BYTE* world, const char* tagName)
{
    if (!world || !tagName || !tagName[0]) return -1;
    const BYTE* beg = *(const BYTE* const*)(world + WORLD_TAGS_BEGIN_OFFSET);
    const BYTE* end = *(const BYTE* const*)(world + WORLD_TAGS_BEGIN_OFFSET + 8);
    if (!beg || end <= beg || !IsPointerLikeX64((uint64_t)(uintptr_t)beg)) return -1;
    const ptrdiff_t bytes = end - beg;
    if ((bytes % WORLD_TAG_ENTRY_STRIDE) != 0) return -1;
    const int maxTags = static_cast<int>(MAX_WORLD_TAG_ENTRIES);
    const int count = (bytes / (ptrdiff_t)WORLD_TAG_ENTRY_STRIDE > maxTags)
        ? maxTags
        : (int)(bytes / (ptrdiff_t)WORLD_TAG_ENTRY_STRIDE);
    for (int i = 0; i < count; ++i) {
        const char* entry = (const char*)(beg + (size_t)i * WORLD_TAG_ENTRY_STRIDE);
        if (strncmp(entry, tagName, WORLD_TAG_ENTRY_STRIDE) == 0) return i;
    }
    return -1;
}

static void ResolveVehicleSoundFlags(BYTE* world, unsigned kind, BYTE* type,
                                     unsigned& outCat, bool& outElectric,
                                     bool& outPropPlane, bool& outTramTagged)
{
    outCat = 0;
    outElectric = false;
    outPropPlane = false;
    outTramTagged = false;
    if (!type) return;
    outCat = *(const unsigned*)(type + VEH_TYPE_CATEGORY_OFFSET);
    if (kind == 0xBu || kind == 0xCu || kind == 0xDu) return;
    if (outCat == 4 || outCat == 5) {
        outElectric = (*(const uint8_t*)(type + VEH_TYPE_ELECTRIC_OFFSET) != 0);
        return;
    }
    if (outCat == 8) {
        static const unsigned char kHasPlanePropsBytes[8] = {
            0x48, 0x8B, 0x51, 0x08, 0x48, 0xB8, 0xAB, 0xAA
        };
        if (SafeBytesMatch(g_exeBase + RVA_HAS_PLANE_PROPS, kHasPlanePropsBytes, sizeof(kHasPlanePropsBytes))) {
            typedef size_t (__fastcall* HasPlanePropsFn)(const BYTE*);
            outPropPlane = (((HasPlanePropsFn)(g_exeBase + RVA_HAS_PLANE_PROPS))(type + VEH_TYPE_PROP_VEC_OFFSET) != 0);
        } else {
            const BYTE* propBeg = *(const BYTE* const*)(type + VEH_TYPE_PROP_VEC_OFFSET);
            const BYTE* propEnd = *(const BYTE* const*)(type + VEH_TYPE_PROP_VEC_OFFSET + 8);
            outPropPlane = (propBeg && propEnd > propBeg &&
                            IsPointerLikeX64((uint64_t)(uintptr_t)propBeg) &&
                            (size_t)(propEnd - propBeg) >= 12u);
        }
        return;
    }
    if (outCat != 3 && outCat != 6 && outCat != 7 && outCat != 10 && world) {
        static const unsigned char kFindTagIdBytes[8] = {
            0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x7C
        };
        int tramId = -1;
        if (SafeBytesMatch(g_exeBase + RVA_FIND_TAG_ID, kFindTagIdBytes, sizeof(kFindTagIdBytes))) {
            typedef int (__fastcall* FindTagIdFn)(BYTE*, const char*);
            tramId = ((FindTagIdFn)(g_exeBase + RVA_FIND_TAG_ID))(world, "tram");
        } else {
            tramId = FindTagIdFallback(world, "tram");
        }
        if (tramId >= 0) {
            const int32_t* tb = *(const int32_t* const*)(type + VEH_TYPE_TAGS_OFFSET);
            const int32_t* te = *(const int32_t* const*)(type + VEH_TYPE_TAGS_OFFSET + 8);
            if (tb && te > tb && IsPointerLikeX64((uint64_t)(uintptr_t)tb) &&
                (((uintptr_t)te - (uintptr_t)tb) % sizeof(int32_t)) == 0 &&
                ((size_t)(te - tb) <= 1024u)) {
                for (const int32_t* it = tb; it < te; ++it) {
                    if (*it == tramId) {
                        outTramTagged = true;
                        break;
                    }
                }
            }
        }
    }
}

static const char* LookupConfigSoundPath(void* soundCfg, uintptr_t hasSndAddr, uintptr_t getSndAddr, const char* key)
{
    if (!soundCfg || !hasSndAddr || !getSndAddr || !key || !key[0]) return nullptr;
    typedef bool (__fastcall* FnHasSound)(void*, const char*);
    typedef const char* (__fastcall* FnGetSound)(void*, const char*);
    if (((FnHasSound)hasSndAddr)(soundCfg, key)) {
        const char* p = ((FnGetSound)getSndAddr)(soundCfg, key);
        if (p && p[0]) return p;
    }
    return nullptr;
}

static void PlayPurchaseSoundSafe(BYTE* world, unsigned kind, BYTE* type)
{
    if (!g_exeBase || Commands_IsApplyingRemote()) return;
    DiagLog_BeginSafeSeh();
    __try {
        if (*(BYTE*)(g_exeBase + SOUND_MUTE_BYTE_RVA) == 0 && *(void**)(g_exeBase + SOUND_ENGINE_PTR_RVA) != nullptr) {
            uintptr_t hasSndAddr  = *(uintptr_t*)(g_exeBase + IMPORT_HAS_SOUND_RVA);
            uintptr_t getSndAddr  = *(uintptr_t*)(g_exeBase + IMPORT_GET_SOUND_RVA);
            uintptr_t playSndAddr = *(uintptr_t*)(g_exeBase + IMPORT_PLAY_SOUND_RVA);
            void* soundEngine = *(void**)(g_exeBase + SOUND_ENGINE_PTR_RVA);
            void* soundCfg = (void*)(g_exeBase + SOUND_MGR_RVA);
            if (soundEngine && playSndAddr) {
                unsigned cat = 0;
                bool isElectricRail = false;
                bool isPropPlane = false;
                bool isTramTagged = false;
                ResolveVehicleSoundFlags(world, kind, type, cat, isElectricRail, isPropPlane, isTramTagged);
                const char* key = Purchase_SelectSoundKey(kind, cat, isElectricRail, isPropPlane, isTramTagged);
                const char* sndPath = LookupConfigSoundPath(soundCfg, hasSndAddr, getSndAddr, key);
                if (!sndPath && strcmp(key, "purchase_vehicle") != 0) {
                    sndPath = LookupConfigSoundPath(soundCfg, hasSndAddr, getSndAddr, "purchase_vehicle");
                }
                if (!sndPath && strcmp(key, "gui_click") != 0) {
                    sndPath = LookupConfigSoundPath(soundCfg, hasSndAddr, getSndAddr, "gui_click");
                }
                if (!sndPath) {
                    const char* clickName = (const char*)(g_exeBase + SND_CLICK_NAME_RVA);
                    if (clickName && clickName[0]) {
                        sndPath = LookupConfigSoundPath(soundCfg, hasSndAddr, getSndAddr, clickName);
                    }
                }
                if (sndPath && sndPath[0]) {
                    typedef bool (__fastcall* FnPlaySound2D)(void*, const char*, unsigned char, float, const char*);
                    ((FnPlaySound2D)playSndAddr)(soundEngine, sndPath, 1, 1.0f, nullptr);
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    DiagLog_EndSafeSeh();
}

// Kinds 1/2: a vehicle into a depot (810951..812f46).
static const char* ReplayVehicle(BYTE* world, const PurchaseMsg& m, BYTE* type, BYTE* depot, BYTE* customsRub,
                                 BYTE* customsUsd, int campaign)
{
    CreateFn create = (CreateFn)(g_exeBase + 0x403E60);
    CoupleFn couple = (CoupleFn)(g_exeBase + 0x420960);
    AddToSlotFn addToSlot = (AddToSlotFn)(g_exeBase + 0x003430);
    SlotDoneFn slotDone = (SlotDoneFn)(g_exeBase + 0x2C7380);
    unsigned cat = *(unsigned*)(type + 0x2B8);
    BYTE* dtype = *(BYTE**)(depot + 0x318);
    unsigned dkind = dtype ? *(unsigned*)(dtype + 0x368) : 0xFFFFFFFFu;
    bool realistic = world[REALISTIC_OFFSET] != 0;
    bool customsDepot = dtype && dkind == 0x14;
    alignas(16) BYTE win[WINDOW_BYTES] = {};
    *(BYTE**)(win + 0x240) = depot;
    *(unsigned*)(win + 0x23C) = m.kind;
    win[0x2B8] = m.refill;
    *(BYTE**)(win + 0x2C0) = customsRub;
    *(BYTE**)(win + 0x2C8) = customsUsd;
    BYTE* customs = nullptr;
    if (realistic) {
        BYTE* carriedCustoms = (m.kind == 2) ? customsRub : customsUsd;
        if (win[0x2B8] && !carriedCustoms) ((RefillFn)(g_exeBase + 0x7A76D0))(world, win);
        customs = (m.kind == 2) ? *(BYTE**)(win + 0x2C0) : *(BYTE**)(win + 0x2C8);
    }
    int slot = -1;
    BYTE* market = nullptr;
    if (const char* err = ValidateVehiclePurchase(world, m, type, depot, realistic, customsDepot, cat, win, customs, campaign, slot, market))
        return err;
    Pay(world, m.rubles, m.dollars, type, ResourceAt(world, m.resIndex));
    __int64 trailers = (*(BYTE**)(type + 0x7C60) - *(BYTE**)(type + 0x7C58)) / 0x110;
    const unsigned __int64 minusOne = 0xFFFFFFFFu;
    auto slotList = [&](BYTE* building) { return *(BYTE**)(*(BYTE**)(building + 0x970) + (__int64)slot * 0xE0 + 0xC0); };
    if ((dtype && dkind == 0x34 && cat == 3) || customsDepot) {
        if (slot < 0) return "refused (no slot)";
        if (customsDepot && trailers == 0 && cat == 9) {
            BYTE* res = ResourceAt(world, m.resIndex);
            if (res) {
                float amount = *(float*)(res + ((__int64)*(int*)(type + 0x8650) << 5) + 0xCC) * *(float*)(type + 0x8654);
                if (amount != 0.0f) {
                    struct { BYTE* res; float amount; unsigned zero; } imp = { res, amount, 0 };
                    typedef void (*ImportContainerFn)(BYTE*, BYTE*, void*, unsigned char, BYTE*);
                    ((ImportContainerFn)(g_exeBase + 0x1E5840))(world, depot, &imp, 0, type);
                }
            }
            slotDone(world, depot, *(BYTE**)(depot + 0x970) + (__int64)slot * 0xE0);
            return nullptr;
        }
        BYTE* v = create(world, type, depot, 1, trailers ? 0 : minusOne, 0, 0, (unsigned)slot, 0, 1, 0);
        if (!v) v = LastVehicle(world);
        if (!v) return "no vehicle created";
        RegisterPurchasedVehicleOwnerIfTwoStates(v);
        addToSlot(slotList(depot), v);
        SpawnTrailersInSlot(world, type, depot, v, trailers, (unsigned)slot);
        if (customsDepot && m.used && v) ApplyUsedMarketStep(market, type, m, v);
        slotDone(world, depot, *(BYTE**)(depot + 0x970) + (__int64)slot * 0xE0);
        ResetConstructionOfficeDispatchCooldown(depot, dkind);
        return nullptr;
    }
    if (realistic && (cat == 1 || cat - 4 <= 1) && slot < 0) return "refused (no slot)";
    BYTE* v = create(world, type, depot, 1, trailers ? 0 : minusOne, 0, 0, minusOne, 0, 1, 0);
    if (!v) v = LastVehicle(world);
    RegisterPurchasedVehicleOwnerIfTwoStates(v);
    if (trailers) {
        if (realistic && v) *(BYTE**)(v + 0x4F0) = *(BYTE**)(v + 0x4F8) = customs;
        for (__int64 i = 1; i <= trailers; i++) {
            BYTE* t = *(BYTE**)(type + 0x7C58) + (i - 1) * 0x110;
            BYTE* tv = create(world, *(BYTE**)(t + 0x100), depot, 1, (unsigned)i, t[0x108], 0, minusOne, v ? v[0x67D] : 0, 1, 0);
            if (!tv) tv = LastVehicle(world);
            RegisterPurchasedVehicleOwnerIfTwoStates(tv);
            if (realistic && tv) {
                *(BYTE**)(tv + 0x4F0) = customs;
                *(BYTE**)(tv + 0x4F8) = v ? *(BYTE**)(v + 0x4F0) : customs;
            }
            couple(world, v, tv, minusOne, 0, 1, 0);
        }
    }
    if (m.used && v) ApplyUsedMarketStep(market, type, m, v);
    if (realistic && v) RouteRealisticVehicleDelivery(world, m, depot, customs, slot, v);
    ResetConstructionOfficeDispatchCooldown(depot, dkind);
    return nullptr;
}

static const char* ReplayAutoReplace(BYTE* world, const PurchaseMsg& m)
{
    if (m.kind != 0xB) return "invalid auto-replace kind";
    if (m.used != 0 && m.used != 2) return "invalid auto-replace mode";
    BYTE* mgr = *(BYTE**)(world + WORLD_AUTO_REPLACE_MGR_OFFSET);
    if (!mgr) return "auto-replacement manager is null";
    const int ruleOwner = (TwoStates_IsActive() && (TwoStates_GetCommandOwner() == 1 || TwoStates_GetCommandOwner() == 2))
        ? TwoStates_GetCommandOwner()
        : TwoStates_LocalState();
    typedef void (*SetAutoReplaceFn)(BYTE* mgr, BYTE* targetType, BYTE* newType);
    if (m.used == 2) {
        BYTE* targetType = TypeFor(world, m.typeIndex, m.typeCheck, m.scriptName);
        if (!targetType) return "the target vehicle type is not in this PC's list";
        if (!Purchase_CheckVehicleDlcAllowed(targetType)) return "refused (target DLC not allowed in session)";
        if (!Purchase_CheckVehicleModAllowed(targetType)) return "refused (target mod not allowed in session)";
        char tScript[160] = {};
        if (TwoStates_IsActive()) {
            (void)Ref_ReadVehicleTypeScriptName((U64)targetType, tScript, sizeof(tScript));
            TwoStates_MountAutoReplaceRulesForState(world, ruleOwner);
        }
        ((SetAutoReplaceFn)(g_exeBase + RVA_SET_AUTO_REPLACE))(mgr, targetType, nullptr);
        if (TwoStates_IsActive()) {
            if (tScript[0]) TwoStates_RecordAutoReplaceRule(ruleOwner, tScript, nullptr);
            TwoStates_MountAutoReplaceRulesForState(world, TwoStates_LocalState());
        }
        DiagLog_Printf("VEH_REP", "Replay Auto-Replace Clear Success: Script='%s' | TargetIdx=%u",
                       m.scriptName, m.typeIndex);
        return nullptr;
    }
    BYTE* newType = TypeFor(world, m.typeIndex, m.typeCheck, m.scriptName);
    if (!newType) return "the new vehicle type is not in this PC's list";
    if (!Purchase_CheckVehicleDlcAllowed(newType)) return "refused (new DLC not allowed in session)";
    if (!Purchase_CheckVehicleModAllowed(newType)) return "refused (new mod not allowed in session)";
    BYTE* targetType = nullptr;
    if (m.targetScriptName[0]) {
        targetType = Purchase_FindVehicleTypeByScriptName(world, m.targetScriptName);
        if (!targetType && m.targetTypeCheck != 0 &&
            strlen(m.targetScriptName) == sizeof(m.targetScriptName) - 1) {
            targetType = TypeFor(world, (unsigned)(m.resIndex >= 0 ? m.resIndex : 0), m.targetTypeCheck, nullptr);
        }
        if (!targetType) return "the target vehicle type is not in this PC's list";
    } else if (m.resIndex >= 0) {
        targetType = (m.targetTypeCheck != 0)
            ? TypeFor(world, (unsigned)m.resIndex, m.targetTypeCheck, nullptr)
            : TypeAt(world, (unsigned)m.resIndex);
        if (!targetType) return "the target vehicle type is not in this PC's list";
    }
    if (targetType && !Purchase_CheckVehicleDlcAllowed(targetType)) {
        return "refused (target DLC not allowed in session)";
    }
    if (targetType && !Purchase_CheckVehicleModAllowed(targetType)) {
        return "refused (target mod not allowed in session)";
    }
    char tScript[160] = {};
    char nScript[160] = {};
    if (TwoStates_IsActive()) {
        if (!targetType) return "target vehicle type is required for auto-replace";
        (void)Ref_ReadVehicleTypeScriptName((U64)targetType, tScript, sizeof(tScript));
        (void)Ref_ReadVehicleTypeScriptName((U64)newType, nScript, sizeof(nScript));
        TwoStates_MountAutoReplaceRulesForState(world, ruleOwner);
    }
    ((SetAutoReplaceFn)(g_exeBase + RVA_SET_AUTO_REPLACE))(mgr, targetType, newType);
    if (TwoStates_IsActive()) {
        if (tScript[0] && nScript[0]) TwoStates_RecordAutoReplaceRule(ruleOwner, tScript, nScript);
        TwoStates_MountAutoReplaceRulesForState(world, TwoStates_LocalState());
    }
    DiagLog_Printf("VEH_REP", "Replay Auto-Replace Success: Script='%s' | NewIdx=%u | Target='%s' (Idx=%d)",
                   m.scriptName, m.typeIndex, m.targetScriptName, m.resIndex);
    return nullptr;
}

const char* Purchase_ValidateAutoReplaceForTest(unsigned char* world, unsigned typeIndex, unsigned typeCheck,
                                                const char* scriptName, int targetIdx, unsigned targetCheck,
                                                const char* targetScriptName, bool isClear)
{
    PurchaseMsg m = {};
    m.kind = 0xB;
    m.used = isClear ? 2 : 0;
    m.typeIndex = typeIndex;
    m.typeCheck = typeCheck;
    m.resIndex = targetIdx;
    m.targetTypeCheck = targetCheck;
    if (scriptName) strncpy_s(m.scriptName, scriptName, _TRUNCATE);
    if (targetScriptName) strncpy_s(m.targetScriptName, targetScriptName, _TRUNCATE);
    return ReplayAutoReplace(world, m);
}

static const char* Replay(const PurchaseMsg& m)
{
    (void)Purchase_SanitizeVehicleTypeJointBboxes(g_exeBase);
    BYTE* world = g_exeBase + WORLD_RVA;
    __try {
        const char* res = nullptr;
        BYTE* soundType = nullptr;
        if (m.kind == 0xB) {
            res = ReplayAutoReplace(world, m);
        } else {
            if (m.kind != 1 && m.kind != 2 && m.kind != 5 && m.kind != 6 && m.kind != 7) {
                return "invalid window kind";
            }
            BYTE* types = *(BYTE**)(world + TYPES_OFFSET);
            BYTE* type = TypeFor(world, m.typeIndex, m.typeCheck, m.scriptName);
            if (!type) {
                InterlockedIncrement64((volatile LONG64*)&g_vehDiag.scriptNameResolveFails);
                DiagLog_Printf("VEH_REP", "FAILED to resolve vehicle type: NetIdx=%u, Check=0x%08X, Script='%s'",
                               m.typeIndex, m.typeCheck, m.scriptName);
                return "the vehicle type is not in this PC's list";
            }
            soundType = type;
            unsigned localIdx = types ? (unsigned)((type - types) / TYPE_STRIDE) : m.typeIndex;
            if (localIdx != m.typeIndex) {
                InterlockedIncrement64((volatile LONG64*)&g_vehDiag.scriptNameRemapped);
                DiagLog_Printf("VEH_REP", "Remapped vehicle type: NetIdx=%u -> LocalIdx=%u (Script='%s')",
                               m.typeIndex, localIdx, m.scriptName);
            }
            BYTE* depot = BuildingAt(world, m.depot);
            if (!depot) return "the depot differs";
            if (TwoStates_IsActive() && TwoStates_GetCommandOwner() != 0) {
                float dx = *(const float*)(depot + OBJ_POS_OFFSET);
                float dz = *(const float*)(depot + OBJ_POS_OFFSET + 8);
                int depotOwner = TwoStates_GetBuildingOwner(m.depot.id, dx, dz);
                if (depotOwner != TwoStates_GetCommandOwner()) return "refused (foreign building)";
            }
            if (!WriteVariants(type, m)) return "the trailers differ";
            int campaign = *(int*)(g_exeBase + CAMPAIGN_RVA);
            if (m.kind >= 5) {
                res = ReplayBlueprint(world, m, type, depot, campaign);
            } else {
                res = ReplayVehicle(world, m, type, depot, BuildingAt(world, m.customsRub), BuildingAt(world, m.customsUsd),
                                    campaign);
            }
            unsigned cat = *(unsigned*)(type + 0x2B8);
            if (!res) {
                InterlockedIncrement64((volatile LONG64*)&g_vehDiag.purchasesMade);
                if (cat == 1 || cat == 2) InterlockedIncrement((volatile LONG*)&g_vehDiag.countRoad);
                else if (cat >= 3 && cat <= 5) InterlockedIncrement((volatile LONG*)&g_vehDiag.countRail);
                else if (cat == 6) InterlockedIncrement((volatile LONG*)&g_vehDiag.countWater);
                else if (cat == 8 || cat == 10) InterlockedIncrement((volatile LONG*)&g_vehDiag.countAir);
                else InterlockedIncrement((volatile LONG*)&g_vehDiag.countSpecial);
            } else {
                InterlockedIncrement64((volatile LONG64*)&g_vehDiag.purchasesBlockedMoneyOrDepot);
            }
            DiagLog_Printf("VEH_REP", "Replay Result: Script='%s' | NetIdx=%u -> LocalIdx=%u | Category=%s | Depot=#%d | Status=%s",
                           m.scriptName, m.typeIndex, localIdx, VehicleCategoryName(cat), m.depot.place, res ? res : "MADE");
        }
        if (!res) {
            PlayPurchaseSoundSafe(world, m.kind, soundType);
        }
        return res;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return "fault";
    }
}

bool Purchase_ApplyCommand(const void* data, size_t size)
{
    if (size != sizeof(PurchaseMsg) && size != 216u && size != 152u) return false;
    PurchaseMsg m = {};
    memcpy(&m, data, (size < sizeof(m)) ? size : sizeof(m));
    m.scriptName[sizeof(m.scriptName) - 1] = '\0';
    m.targetScriptName[sizeof(m.targetScriptName) - 1] = '\0';
    if (!RoutinesOk()) {
        Logf("republicmp  PURCHASE: not made - this PC's game routines differ");
        return false;
    }
    const char* why = Replay(m);
    static const char* const kKinds[] = {
        "?", "vehicle", "vehicle", "?", "?", "licence", "licence", "factory blueprint",
        "?", "?", "?", "auto replacement"
    };
    const char* kindLabel = (m.kind < sizeof(kKinds)/sizeof(kKinds[0])) ? kKinds[m.kind] : "?";
    const char* usedLabel = (m.used == 2) ? " clear" : (m.used ? " used" : "");
    Logf("republicmp  PURCHASE: %s%s (window kind %u), type #%u, depot #%d, %.0f rubles %.0f dollars: %s",
         kindLabel, usedLabel, m.kind, m.typeIndex, m.depot.place, m.rubles, m.dollars,
         why ? why : "made");
    if (why && !Commands_IsApplyingRemote()) {
        NotifyLocalPurchaseRefusedToast(why);
    }
    return why == nullptr;
}

bool Purchase_ApplyAutoReplaceForTest(const PurchaseMsg& m)
{
    if (!g_exeBase) return false;
    PurchaseMsg clean = m;
    clean.scriptName[sizeof(clean.scriptName) - 1] = '\0';
    clean.targetScriptName[sizeof(clean.targetScriptName) - 1] = '\0';
    __try {
        return ReplayAutoReplace(g_exeBase + WORLD_RVA, clean) == nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

int Purchase_CaptureForTest(const CONTEXT* caller, PurchaseMsg* outMsg, const char** outWhy, BYTE** outType)
{
    PurchaseMsg local = {};
    const char* localWhy = "";
    BYTE* localType = nullptr;
    PressOutcome o = Capture(caller, local, &localWhy, &localType);
    if (outMsg) *outMsg = local;
    if (outWhy) *outWhy = localWhy;
    if (outType) *outType = localType;
    return static_cast<int>(o);
}

void Purchase_PlaySoundForTest(BYTE* world, unsigned kind, BYTE* type)
{
    PlayPurchaseSoundSafe(world, kind, type);
}

bool Purchase_ReplayForTest(const PurchaseMsg& m)
{
    if (!g_exeBase) return false;
    PurchaseMsg clean = m;
    clean.scriptName[sizeof(clean.scriptName) - 1] = '\0';
    clean.targetScriptName[sizeof(clean.targetScriptName) - 1] = '\0';
    return Replay(clean) == nullptr;
}

int Purchase_ResolveDepotOwnerForTest(int depotId, float x, float z)
{
    return TwoStates_GetBuildingOwner(depotId, x, z);
}

static bool SafeCallDepotSlotOf(SlotFn slotOf, BYTE* world, BYTE* bld, BYTE* type,
                                bool requireNonNegSlot, int* outSlot)
{
    if (!slotOf || !world || !bld || !type || !outSlot) return false;
    *outSlot = -1;
    bool ok = false;
    DiagLog_BeginSafeSeh();
    __try {
        ok = (slotOf(world, bld, type, 0, outSlot) != 0) && (!requireNonNegSlot || *outSlot >= 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DiagLog_EndSafeSeh();
    return ok;
}

static bool ReadSmokePurchaseTypeMeta(BYTE* type, unsigned* outCheck, int* outVar, float* outAvailThresh)
{
    if (!type || !IsPointerLikeX64((uint64_t)(uintptr_t)type)) return false;
    int var = -1;
    if (!SafeReadPod(type + 0x6674, &var) || var < 0 || var >= VARIANT_COUNT) return false;
    BYTE* tv = nullptr;
    BYTE* te = nullptr;
    if (!SafeReadPod(type + 0x7C58, &tv) || !SafeReadPod(type + 0x7C60, &te) || tv != te) return false;
    float availThresh = 0.0f;
    (void)SafeReadPod(type + 0x8674, &availThresh);
    unsigned h = 2166136261u;
    for (int i = 0; i < 64; ++i) {
        unsigned char ch = 0;
        if (!SafeReadPod(type + VEH_TYPE_SCRIPT_NAME_OFFSET + i, &ch) || ch == 0) break;
        h ^= ch;
        h *= 16777619u;
    }
    *outCheck = h | 1u;
    *outVar = var;
    *outAvailThresh = availThresh;
    return true;
}

static int CollectSmokeRoadTypes(BYTE* world, BYTE** outTypes, int maxTypes, BYTE** outTBeg)
{
    *outTBeg = nullptr;
    BYTE* tBeg = nullptr;
    BYTE* tEnd = nullptr;
    if (!SafeReadPod(world + TYPES_OFFSET, &tBeg) ||
        !SafeReadPod(world + TYPES_OFFSET + 8, &tEnd) ||
        !tBeg || tEnd <= tBeg || !IsPointerLikeX64((uint64_t)(uintptr_t)tBeg)) {
        return 0;
    }
    *outTBeg = tBeg;
    int count = 0;
    for (BYTE* t = tBeg; t + TYPE_STRIDE <= tEnd && count < maxTypes; t += TYPE_STRIDE) {
        unsigned cat = 0;
        if (!SafeReadPod(t + VEH_TYPE_CATEGORY_OFFSET, &cat) || cat != 1u) continue;
        unsigned check = 0;
        int var = -1;
        float availThresh = 0.0f;
        if (!ReadSmokePurchaseTypeMeta(t, &check, &var, &availThresh)) continue;
        if (!Purchase_CheckVehicleDlcAllowed(t) || !Purchase_CheckVehicleModAllowed(t)) continue;
        outTypes[count++] = t;
    }
    return count;
}

static bool IsSmokeBuildingReady(BYTE* b, bool wantCustoms, int stateOwner, bool twoStatesActive,
                                 const float* preferredPos, int* outBldId)
{
    if (!b || !IsPointerLikeX64((uint64_t)(uintptr_t)b)) return false;
    float progress = 0.0f;
    if (!SafeReadPod(b + BLD_PROGRESS_OFFSET, &progress) || progress < 1.0f) return false;
    BYTE* dtype = nullptr;
    if (!SafeReadPod(b + BLD_TYPE_OFFSET, &dtype) || !IsPointerLikeX64((uint64_t)(uintptr_t)dtype)) return false;
    unsigned dkind = 0xFFFFFFFFu;
    if (!SafeReadPod(dtype + 0x368, &dkind)) return false;
    const bool isCustoms = (dkind == 0x14u);
    if (wantCustoms) {
        if (!isCustoms) return false;
        BYTE* slots = nullptr;
        if (!SafeReadPod(b + 0x970, &slots) || !IsPointerLikeX64((uint64_t)(uintptr_t)slots)) return false;
    } else {
        if (isCustoms || dkind == 0x28u || dkind == 0x2Fu) return false;
        BYTE* resSpec = nullptr;
        if (SafeReadPod(dtype + BLD_TYPE_RES_SPEC_PTR_OFF, &resSpec) && resSpec != nullptr) return false;
    }
    int bldId = 0;
    float bx = 0.0f;
    float bz = 0.0f;
    if (!SafeReadPod(b, &bldId) ||
        !SafeReadPod(b + OBJ_POS_OFFSET, &bx) ||
        !SafeReadPod(b + OBJ_POS_OFFSET + 8, &bz)) {
        return false;
    }
    if (preferredPos) {
        const float dx = bx - preferredPos[0];
        const float dz = bz - preferredPos[2];
        if ((dx * dx + dz * dz) > (45.0f * 45.0f)) return false;
    }
    if (!wantCustoms && twoStatesActive) {
        if (TwoStates_GetBuildingOwner(bldId, bx, bz) != stateOwner) return false;
    }
    if (outBldId) *outBldId = bldId;
    return true;
}

static bool FindSmokeCustomsForType(BYTE* world, BYTE** bBeg, size_t bCount, SlotFn slotOf,
                                    BYTE* type, PurchaseBuildingRef* outRef)
{
    for (size_t i = 0; i < bCount; ++i) {
        BYTE* c = nullptr;
        if (!SafeReadPod(bBeg + i, &c)) continue;
        int cId = 0;
        if (!IsSmokeBuildingReady(c, true, 0, false, nullptr, &cId)) continue;
        int cSlot = -1;
        if (SafeCallDepotSlotOf(slotOf, world, c, type, true, &cSlot)) {
            outRef->place = static_cast<int>(i);
            outRef->id = cId;
            return true;
        }
    }
    return false;
}

static bool TrySubmitSmokePurchaseAtPass(BYTE* world, int stateOwner, bool twoStatesActive, bool realistic,
                                         BYTE** bBeg, size_t bCount, BYTE* tBeg, BYTE* const* eligibleTypes,
                                         int typeCount, SlotFn slotOf, double priceRub,
                                         const float* preferredPos, bool allowCustomsFallback,
                                         bool requireRoadDepot0E,
                                         unsigned* outTypeIdx, char* outScript, size_t outScriptCap,
                                         double* outPriceRub, int* readyBlds, int* roadDepots0E,
                                         int* slotOk, int* customsFail)
{
    for (size_t i = 0; i < bCount; ++i) {
        BYTE* depot = nullptr;
        if (!SafeReadPod(bBeg + i, &depot)) continue;
        int depotId = 0;
        if (!IsSmokeBuildingReady(depot, allowCustomsFallback, stateOwner, twoStatesActive, preferredPos, &depotId)) {
            continue;
        }
        BYTE* dt = nullptr;
        unsigned dc = 0xFFFFFFFFu;
        if (!SafeReadPod(depot + BLD_TYPE_OFFSET, &dt) || !dt || !SafeReadPod(dt + 0x368, &dc)) {
            dc = 0xFFFFFFFFu;
        }
        if (requireRoadDepot0E && dc != 0x0Eu) {
            continue;
        }
        ++(*readyBlds);
        if (dc == 0x0Eu) {
            ++(*roadDepots0E);
        }

        for (int ti = 0; ti < typeCount; ++ti) {
            BYTE* type = eligibleTypes[ti];
            int slot = -1;
            if (!SafeCallDepotSlotOf(slotOf, world, depot, type, allowCustomsFallback, &slot)) continue;
            ++(*slotOk);

            PurchaseBuildingRef customsRef = { -1, 0 };
            if (realistic && !FindSmokeCustomsForType(world, bBeg, bCount, slotOf, type, &customsRef)) {
                ++(*customsFail);
                continue;
            }
            if (allowCustomsFallback) {
                customsRef.place = static_cast<int>(i);
                customsRef.id = depotId;
            }

            unsigned typeCheck = 0;
            int variant = 0;
            float availThresh = 0.0f;
            if (!ReadSmokePurchaseTypeMeta(type, &typeCheck, &variant, &availThresh)) continue;
            if (!Commands_Capturing()) return false;

            PurchaseMsg m = {};
            m.kind = 1u;
            m.typeIndex = static_cast<unsigned>((type - tBeg) / TYPE_STRIDE);
            m.typeCheck = typeCheck;
            Ref_ReadVehicleTypeScriptName((U64)type, m.scriptName, sizeof(m.scriptName));
            m.depot.place = static_cast<int>(i);
            m.depot.id = depotId;
            m.customsRub = customsRef;
            m.customsUsd = customsRef;
            m.rubles = priceRub;
            m.dollars = 0.0;
            m.avail = (isfinite(availThresh) && availThresh > -1e6f) ? (availThresh - 10.0f) : -1e7f;
            m.variant = variant;
            m.resIndex = -1;

            Commands_Submit(LS_CMD_PURCHASE, &m, sizeof(m));
            if (outTypeIdx) *outTypeIdx = m.typeIndex;
            if (outScript && outScriptCap > 0) strncpy_s(outScript, outScriptCap, m.scriptName, _TRUNCATE);
            if (outPriceRub) *outPriceRub = priceRub;
            return true;
        }
    }
    return false;
}

bool Purchase_SubmitSmokeVehicleForOwner(int stateOwner, unsigned* outTypeIdx, char* outScript,
                                         size_t outScriptCap, double* outPriceRub,
                                         char* outDiag, size_t outDiagCap,
                                         const float* preferredPos)
{
    auto writeDiag = [&](const char* fmt, int a, int b, int c, int d, int e) {
        if (outDiag && outDiagCap > 0) {
            _snprintf_s(outDiag, outDiagCap, _TRUNCATE, fmt, a, b, c, d, e);
        }
    };
    if (outTypeIdx) *outTypeIdx = 0;
    if (outScript && outScriptCap > 0) outScript[0] = '\0';
    if (outPriceRub) *outPriceRub = 0.0;
    if (outDiag && outDiagCap > 0) outDiag[0] = '\0';
    if (!g_exeBase || !SaveSync_IsWorldLoaded() || !RoutinesOk()) {
        writeDiag("not_ready_loaded=%d_r=%d", SaveSync_IsWorldLoaded() ? 1 : 0, RoutinesOk() ? 1 : 0, 0, 0, 0);
        return false;
    }
    if (stateOwner != 1 && stateOwner != 2) return false;

    (void)Purchase_SanitizeVehicleTypeJointBboxes(g_exeBase);
    BYTE* world = g_exeBase + WORLD_RVA;
    unsigned char allowRubRoad = 0;
    if (!SafeReadPod(world + 0x1375E, &allowRubRoad) || allowRubRoad == 0) {
        writeDiag("allowRub=%d", static_cast<int>(allowRubRoad), 0, 0, 0, 0);
        return false;
    }

    int freeMoney = 0;
    (void)SafeReadPod(world + FREE_OFFSET, &freeMoney);
    double availRub = TwoStates_IsActive() ? TwoStates_GetRubles(stateOwner) : 0.0;
    if (!TwoStates_IsActive()) (void)SafeReadPod(world + RUBLES_OFFSET, &availRub);
    if (!freeMoney && (!isfinite(availRub) || availRub < 100.0)) {
        writeDiag("low_rub=%d", static_cast<int>(availRub), 0, 0, 0, 0);
        return false;
    }
    double priceRub = (!freeMoney && availRub < 5000.0) ? floor(availRub * 0.5) : 5000.0;
    if (priceRub < 100.0) priceRub = 100.0;

    BYTE* eligibleTypes[512] = {};
    BYTE* tBeg = nullptr;
    const int typeCount = CollectSmokeRoadTypes(world, eligibleTypes, 512, &tBeg);
    if (typeCount <= 0 || !tBeg) {
        writeDiag("types=%d", typeCount, 0, 0, 0, 0);
        return false;
    }

    BYTE** bBeg = nullptr;
    BYTE** bEnd = nullptr;
    if (!SafeReadPod(world + BUILDINGS_OFFSET, &bBeg) ||
        !SafeReadPod(world + BUILDINGS_OFFSET + 8, &bEnd) ||
        !bBeg || bEnd <= bBeg || !IsPointerLikeX64((uint64_t)(uintptr_t)bBeg)) {
        writeDiag("no_bvec", 0, 0, 0, 0, 0);
        return false;
    }
    size_t bCount = static_cast<size_t>(bEnd - bBeg);
    if (bCount > 16384u) bCount = 16384u;

    unsigned char realisticByte = 0;
    (void)SafeReadPod(world + REALISTIC_OFFSET, &realisticByte);
    const bool realistic = (realisticByte != 0);
    const bool twoStatesActive = TwoStates_IsActive();
    SlotFn slotOf = (SlotFn)(g_exeBase + 0x4033A0);
    int readyBlds = 0;
    int roadDepots0E = 0;
    int slotOk = 0;
    int customsFail = 0;

    if (preferredPos && TrySubmitSmokePurchaseAtPass(world, stateOwner, twoStatesActive, realistic, bBeg, bCount,
                                                     tBeg, eligibleTypes, typeCount, slotOf, priceRub, preferredPos,
                                                     false, false, outTypeIdx, outScript, outScriptCap, outPriceRub,
                                                     &readyBlds, &roadDepots0E, &slotOk, &customsFail)) {
        return true;
    }
    if (TrySubmitSmokePurchaseAtPass(world, stateOwner, twoStatesActive, realistic, bBeg, bCount,
                                     tBeg, eligibleTypes, typeCount, slotOf, priceRub, nullptr,
                                     false, true, outTypeIdx, outScript, outScriptCap, outPriceRub,
                                     &readyBlds, &roadDepots0E, &slotOk, &customsFail)) {
        return true;
    }
    if (TrySubmitSmokePurchaseAtPass(world, stateOwner, twoStatesActive, realistic, bBeg, bCount,
                                     tBeg, eligibleTypes, typeCount, slotOf, priceRub, nullptr,
                                     false, false, outTypeIdx, outScript, outScriptCap, outPriceRub,
                                     &readyBlds, &roadDepots0E, &slotOk, &customsFail)) {
        return true;
    }
    if (!realistic && !twoStatesActive &&
        TrySubmitSmokePurchaseAtPass(world, stateOwner, false, false, bBeg, bCount,
                                     tBeg, eligibleTypes, typeCount, slotOf, priceRub, nullptr,
                                     true, false, outTypeIdx, outScript, outScriptCap, outPriceRub,
                                     &readyBlds, &roadDepots0E, &slotOk, &customsFail)) {
        return true;
    }
    writeDiag("real=%d,d0E=%d,ready=%d,slot=%d,custFail=%d",
              realistic ? 1 : 0, roadDepots0E, readyBlds, slotOk, customsFail);
    return false;
}

bool Purchase_SubmitSmokeAutoReplace(int stateOwner, bool clear, unsigned* outTypeIdx,
                                     char* outScript, size_t outScriptCap)
{
    if (outTypeIdx) *outTypeIdx = 0;
    if (outScript && outScriptCap > 0) outScript[0] = '\0';
    if (!g_exeBase || !SaveSync_IsWorldLoaded() || !RoutinesOk() || !Commands_Capturing()) return false;
    if (stateOwner != 1 && stateOwner != 2) return false;

    (void)Purchase_SanitizeVehicleTypeJointBboxes(g_exeBase);
    BYTE* world = g_exeBase + WORLD_RVA;
    BYTE* eligibleTypes[64] = {};
    BYTE* tBeg = nullptr;
    const int typeCount = CollectSmokeRoadTypes(world, eligibleTypes, 64, &tBeg);
    if (typeCount < 1 || !tBeg) return false;

    BYTE* targetType = eligibleTypes[0];
    BYTE* newType = (typeCount >= 2) ? eligibleTypes[1] : eligibleTypes[0];
    unsigned targetCheck = 0;
    int targetVar = 0;
    float targetAvail = 0.0f;
    unsigned newCheck = 0;
    int newVar = 0;
    float newAvail = 0.0f;
    if (!ReadSmokePurchaseTypeMeta(targetType, &targetCheck, &targetVar, &targetAvail) ||
        !ReadSmokePurchaseTypeMeta(newType, &newCheck, &newVar, &newAvail)) {
        return false;
    }

    PurchaseMsg m = {};
    m.kind = 0xBu;
    m.used = clear ? 2u : 0u;
    if (clear) {
        m.typeIndex = static_cast<unsigned>((targetType - tBeg) / TYPE_STRIDE);
        m.typeCheck = targetCheck;
        Ref_ReadVehicleTypeScriptName((U64)targetType, m.scriptName, sizeof(m.scriptName));
    } else {
        m.typeIndex = static_cast<unsigned>((newType - tBeg) / TYPE_STRIDE);
        m.typeCheck = newCheck;
        Ref_ReadVehicleTypeScriptName((U64)newType, m.scriptName, sizeof(m.scriptName));
        m.resIndex = static_cast<int>((targetType - tBeg) / TYPE_STRIDE);
        m.targetTypeCheck = targetCheck;
        Ref_ReadVehicleTypeScriptName((U64)targetType, m.targetScriptName, sizeof(m.targetScriptName));
    }

    Commands_Submit(LS_CMD_PURCHASE, &m, sizeof(m));
    if (outTypeIdx) *outTypeIdx = m.typeIndex;
    if (outScript && outScriptCap > 0) strncpy_s(outScript, outScriptCap, m.scriptName, _TRUNCATE);
    return true;
}
